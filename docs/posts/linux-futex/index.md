---
title: "Linux futex 原理：一次锁竞争，为什么调用两次 WAKE？"
date: 2026-12-28
tags: ["Linux 内核", "futex", "并发编程", "源码阅读"]
description: "从一次 pthread 互斥锁竞争追到 Linux 等待队列，用四组 strace 实验解释两次 WAKE、提前唤醒和 ABA。"
---

从一次互斥锁竞争看 Linux futex 如何让线程按需睡眠，又如何避免错过唤醒。

## 1. 一次等待，两次唤醒调用

线程 A 持有一把 `pthread_mutex_t`，线程 B 来加锁。B 进入等待队列后，A 解锁，B 拿到锁，随即也解锁。只有一个线程等过这把锁，`strace` 却记录了两次 `WAKE`。

下面只保留锁字所在地址的调用，用 `addr` 代替地址，A、B 代替线程号。B 的第一条调用到第三行才返回。

```text
B  futex(addr, FUTEX_WAIT_PRIVATE, 2, NULL <unfinished ...>
A  futex(addr, FUTEX_WAKE_PRIVATE, 1) = 1
B  <... futex resumed>)              = 0
B  futex(addr, FUTEX_WAKE_PRIVATE, 1) = 0
```

第一次 `WAKE` 唤醒了 B。**第二次调用恰恰是刚才等锁的 B 发出的。** 返回 `0` 表示这次没有唤醒任何线程，调用本身没出错。

futex 是 Fast Userspace Mutex 的缩写。glibc 用用户空间里一个按 4 字节对齐的 32 位整数记录锁状态，称为**锁字**。谁能进临界区，由 glibc 对锁字的原子操作决定。需要阻塞或唤醒线程时，才用到 Linux 的两种 futex 操作：

| 操作 | 内核做什么 | 本例中的参数 |
| --- | --- | --- |
| `FUTEX_WAIT` | 比较当前值与期望值，相等才进入等待，不等就返回 `EAGAIN` | `2` 是期望值，`NULL` 表示不设超时 |
| `FUTEX_WAKE` | 在同一 futex 上最多唤醒指定数量的等待者，返回实际唤醒数 | `1` 是人数上限 |

`_PRIVATE` 表示只在同一进程的线程间使用。普通 `WAKE` 不会改写锁字，也不替线程分配锁。要解释最后一行，得先看 B 拿到锁时往里面写了什么。

## 2. glibc 的三种锁状态

以 glibc 2.35 多线程进程中的普通私有互斥锁为例。`0`、`1`、`2` 是这条实现路径的约定，Linux 并不要求所有 futex 都按这个规则编码。这里不讨论健壮锁和优先级继承锁。

### 2.1 无竞争的快路径

`pthread_mutex_lock` 通过 `__lll_lock` 做一次原子比较交换（CAS）：如果锁字为 `0`（空闲），就改成 `1`（已持有）。即使两个线程同时尝试，也只有一个能成功。

解锁时，`sysdeps/nptl/lowlevellock.h` 的 `__lll_unlock` 宏先写回 `0`，再看交换前的旧值：

```c
int __oldval = atomic_exchange_rel (__futex, 0);			\
if (__glibc_unlikely (__oldval > 1))				\
```

旧值为 `1`，解锁就到此为止。只要没有其他线程把锁字改成 `2`，加锁和解锁都不需要调用 `futex`。

### 2.2 竞争后的慢路径

A 持锁时，B 的 CAS 失败。B 进入 `nptl/lowlevellock.c` 的 `__lll_lock_wait`。假设此时锁字还是 `1`，决定 B 能否拿到锁的是这个循环条件：

```c
while (atomic_exchange_acquire (futex, 2) != 0)
```

这次交换**写入 `2`，返回旧值**。B 第一次换出 `1`，说明 A 还持有锁。写进去的 `2` 提醒 A，解锁时可能有人在等。B 随后在循环里调用：

```c
futex_wait ((unsigned int *) futex, 2, private); /* Wait if *futex == 2.  */
```

如果进入慢路径时就读到了 `2`，glibc 会跳过第一次交换，直接等。无论从哪条路径进入等待，返回后都要重新执行循环条件里的交换。

![线程 B 等待值 2，A 解锁唤醒 B；B 把 0 换成 2 得锁，解锁时再次调用 WAKE，返回 0](wait-wake.png)

图中 A 把 `2` 换成 `0`，唤醒 B。B 再次交换，这次换出 `0`，才算拿到锁。**此时锁字是 `2`，不是 `1`。** 所以 B 解锁时也会调用 `WAKE`。这里只有两个线程，队列已经空了，返回值自然是 `0`。

为什么不让 B 拿到锁后把状态写成 `1`？假设还有 C 在睡。A 只唤醒了 B，如果 B 把锁字置为 `1`，解锁时就会跳过唤醒，C 可能一直睡下去。保留 `2` 省去了精确统计等待人数的麻烦，代价是最后一个解锁的线程可能多做一次系统调用。

### 2.3 唤醒与锁的所有权

还有一种时序：A 已经把锁字改成 `0`，B 尚未重新运行，新来的线程 D 先用 CAS 把 `0` 改成了 `1`。即使 B 的 `WAIT` 返回 `0`，它接下来的交换仍会换出 `1`，只能再等。普通 `WAKE` 不保证按到达顺序交接锁，`WAIT` 也可能虚假唤醒。

临界区数据的可见性同样取决于锁操作。假如 A 在解锁前写了数据，B 成功取得 A 释放的锁后才能据此读取数据。起同步作用的是 A 解锁时的 **release** 和 B 成功加锁时的 **acquire**，不能拿 `WAKE` 和 `WAIT` 的返回来代替。

## 3. 内核里的比较与入队

把 A 的解锁再提前一点。B 已经写了 `2`，但还没来得及调用 `WAIT`，A 就把锁字改成 `0`，调用 `WAKE`，发现队列为空。如果 B 只凭刚才看到的旧值直接睡下去，这次唤醒就丢了。

对同一 futex 上的 `WAKE` 来说，**`WAIT` 的比较和进入等待是一个不可分割的操作**。这不要求 CPU 用一条指令完成比较和线程切换。关键在于 `WAKE` 什么时候能看见 B 的等待项。下面以 Linux v5.15 的 `kernel/futex.c` 为例。

### 3.1 等待队列的定位

内核不需要给每把新建的互斥锁预留一个队列。`get_futex_key` 先确定双方操作的是不是同一个锁字：

- 进程私有的 futex 用地址空间和虚拟地址标识。两个进程中的地址数值相同，也不会因此互相唤醒。
- 对同一文件的共享映射，内核可以用 inode 的序列号、文件页索引和页内偏移定位。不同进程把同一位置映射到不同虚拟地址也能配对，此时不能用 `_PRIVATE`。

`hash_futex` 把这个键映射到一个哈希桶。不同的键可能落进同一桶，所以唤醒时还要用 `match_futex` 核对完整的键。

### 3.2 比较与入队之间的空隙

`futex_wait_setup` 先用 `queue_lock` 拿到桶锁，再用 `get_futex_value_locked` 重读用户态的锁字。若 A 已经解锁，而且锁字仍是 `0`，就会命中这个分支：

```c
if (uval != val) {
	queue_unlock(*hb);
	ret = -EWOULDBLOCK;
}
```

Linux 上 `EWOULDBLOCK` 和 `EAGAIN` 的值相同。这个分支里 B 没有入队，回到 glibc 后直接重试。

反过来，如果内核读到的还是 `2`，`futex_wait_setup` 成功返回时**仍持有桶锁**。`futex_wait_queue_me` 把当前线程设为可中断睡眠状态，再调用 `queue_me`。后者最后两行的顺序很关键：

```c
__queue_me(q, hb);
spin_unlock(&hb->lock);
```

桶锁不限制 A 在用户态把锁字改成 `0`，它限制的是 A 进内核后扫描队列的时机。哪怕 A 恰好在 B 比较完、尚未入队时解锁，等 A 拿到桶锁扫描时，B 的等待项已经挂好了。

`futex_wake` 在桶锁内选中并摘下等待项，放开桶锁后调用 `wake_up_q`。如果 B 还没来得及让出 CPU 就发现自己已被摘下，它甚至可以跳过这次调度。因此，看到 `WAIT` 返回 `0` 也不能断定线程一定切换出去过。

### 3.3 空队列的快速判断

还有个细节。`futex_wake` 在拿桶锁之前，就可能直接返回：

```c
if (!hb_waiters_pending(hb))
	return ret;
```

如果计数只包含已经入队的线程，A 岂不是还能在 B 比较完、入队前看到 `0`？多处理器上，内核把计数增加的时机提到了**等待方拿桶锁之前**，并在两边配了内存屏障：

| B：等待方 | A：唤醒方 |
| --- | --- |
| 增加桶的等待计数 | 在用户态把锁字改成 `0` |
| `smp_mb__after_atomic()` | `smp_mb()` |
| 拿桶锁，读锁字 | 读桶的等待计数 |

每列从上往下读，两列可以交错执行。假设桶里原先无人等待，只有 A 和 B 参与，锁字从 `2` 改成 `0` 后不再变化。两处屏障各自保证本列的写排在读之前。

反过来推一次。假如 B 读到的还是 `2`，那么 B 增加计数在前，B 读锁字在后，接着才轮到 A 把锁字改成 `0`。A 又必须先改锁字，再查计数。这样一来，A 查计数时，B 已经增加了计数，而且比较成功，不会撤销这次增加。**B 读到旧锁值和 A 读到旧计数这两件事不能同时发生。**

这里的计数属于整个哈希桶，连准备入队的线程也算在内。它只决定内核能否跳过扫描。前面锁字里的 `2` 则决定 glibc 是否发起唤醒调用，两者都不能告诉你这把锁上睡了几个人。

## 4. 四组 strace 实验

文末的 `probe.c` 可以复现这几种情况。实测环境为 Linux `5.15.0-164-generic`、x86-64、glibc 2.35。前两组用真正的 `pthread_mutex_t`。后两组用一个独立的 32 位整数，在单线程里按指定顺序直接调用 `futex`，避免调度时机影响对照结果。

```bash
cc -O2 -Wall -Wextra -std=c11 -pthread probe.c -o probe
for mode in fast contended late aba; do
    strace -f -qq -e trace=futex ./probe "$mode"
done
```

| 模式 | 操作 | 实测结果 |
| --- | --- | --- |
| `fast` | 只有 B 加锁、解锁，循环 10 万次 | 锁字地址上没有 futex 调用 |
| `contended` | A 持锁，B 尝试加锁，A 再解锁 | B 等一次，A、B 的 `WAKE` 依次返回 `1` 和 `0` |
| `late` | 先把 `2` 改成 `0` 并 `WAKE`，再用期望值 `2` 等待 | `WAKE` 返回 `0`，`WAIT` 立即报 `EAGAIN` |
| `aba` | 在 `late` 的 `WAKE` 和 `WAIT` 之间把 `0` 改回 `2` | `WAKE` 返回 `0`，`WAIT` 等到 20 ms 超时，报 `ETIMEDOUT` |

`contended` 让 A 多持锁 100 ms，给 B 留出入队时间。调度顺序没有保证，以实际跟踪为准。前两组会打印 `mutex word`，只需对照这个地址。主线程的 `pthread_join` 也可能发出 `FUTEX_WAIT_BITSET`，它等的是另一个地址上的线程 ID。

最后两组只差一次写入。`2 → 0 → 2` 就是 ABA：值变过，又变回来了。`WAIT` 只比较眼前这个值，`WAKE` 也不会为未来的等待者存下一次通知。对互斥锁来说，锁又被占用，继续等是合理的。要是业务要求每次事件都被消费，就得把尚未消费的事件记在计数器或队列里，不能靠统计 `WAKE` 次数来还原。

## 参考资料

- [实验程序 probe.c：普通互斥锁与提前唤醒对照](https://yangyang233333.github.io/posts/linux-futex/probe.c)
- Linux 手册：[futex(2)](https://man7.org/linux/man-pages/man2/futex.2.html)、[FUTEX_WAIT](https://man7.org/linux/man-pages/man2/FUTEX_WAIT.2const.html)、[FUTEX_WAKE](https://man7.org/linux/man-pages/man2/FUTEX_WAKE.2const.html)。
- glibc 2.35（LGPL-2.1-or-later）：[普通锁入口](https://github.com/bminor/glibc/blob/glibc-2.35/nptl/pthread_mutex_lock.c#L32-L94)、[解锁入口](https://github.com/bminor/glibc/blob/glibc-2.35/nptl/pthread_mutex_unlock.c#L30-L72)、[锁字与快路径](https://github.com/bminor/glibc/blob/glibc-2.35/sysdeps/nptl/lowlevellock.h#L27-L108)、[解锁判断](https://github.com/bminor/glibc/blob/glibc-2.35/sysdeps/nptl/lowlevellock.h#L136-L160)、[等待循环与唤醒人数](https://github.com/bminor/glibc/blob/glibc-2.35/nptl/lowlevellock.c#L24-L66)。
- glibc 2.35：[futex 等待的内存序与返回值](https://github.com/bminor/glibc/blob/glibc-2.35/sysdeps/nptl/futex-internal.h#L112-L152)、[pthread_join 等待的地址](https://github.com/bminor/glibc/blob/glibc-2.35/nptl/pthread_join_common.c#L94-L112)。
- Linux v5.15 `kernel/futex.c`（GPL-2.0-or-later）：[私有键与共享键](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L542-L717)、[哈希与键匹配](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L410-L439)、[等待与比较](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L2821-L2959)、[桶锁与入队](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L2444-L2511)、[摘除等待项](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L1521-L1548)、[唤醒路径](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L1651-L1694)。
- Linux v5.15：[等待计数与锁字的排序证明](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L52-L138)、[等待者计数与两处内存屏障](https://github.com/torvalds/linux/blob/v5.15/kernel/futex.c#L375-L408)。
