---
title: "SPDK 读写裸盘：CPU 和 SSD 控制器如何共用一块内存？"
date: 2026-12-08T12:38:00+08:00
draft: false
tags: ["SPDK", "NVMe", "DMA", "PCIe"]
categories: ["技术"]
---

CPU 和 SSD 靠队列交接命令，靠完成回调确定何时能复用 DMA 缓冲区。

`spdk_nvme_ns_cmd_write()` 返回 0，能马上把原缓冲区填成下一笔数据吗？不能。0 表示 SPDK 接下了请求，控制器甚至可能还没看见命令。**队列有没有空位，和控制器还用不用这块数据，是两个不同的问题。**

## 1. 两个环和一块数据缓冲区

以 SPDK v25.09 的本地 PCIe NVMe 轮询路径为例：应用直接读写一个 namespace（按逻辑块寻址的存储空间），提交队列、完成队列和数据都放在主机内存中。这里的「共享」指 CPU 和设备能访问同一片内存，不是多个进程共用一把锁。NVMe-oF 和把队列放在控制器内存（CMB）里的情形不在此例。

一个 I/O 队列对（qpair）有两个环。把应用的缓冲区也放进来，正常运行时每处内存的读写方向就清楚了：

| 主机内存 | CPU 做什么 | SSD 控制器做什么 |
| --- | --- | --- |
| 提交队列 SQ | 写 64 B 命令（SQE） | 通过 DMA 取命令 |
| 完成队列 CQ | 轮询并读取 16 B 完成项（CQE） | 通过 DMA 写完成项 |
| 写盘的缓冲区 | 提交前填好源数据 | 通过 DMA 读源数据 |
| 读盘的缓冲区 | 成功完成后读结果 | 通过 DMA 写入结果 |

两个门铃都是主机写给控制器的：**SQ Tail Doorbell 通知有新命令可取，CQ Head Doorbell 把已消费的 CQ 槽归还给控制器。** 门铃传的是新的队列索引，不是条数，也不携带命令、完成项或数据。新通知的范围从上次通告的索引开始，沿环到新索引为止，不含新索引指向的槽。

建队列时，SPDK 把两个环的设备地址和深度告诉控制器，不会把整个软件 qpair 对象交给它。每笔命令再用 PRP（页地址）或 SGL（分段描述符）指明自己的数据在哪。CPU 代码拿的是进程虚拟地址；设备用的是 DMA 地址。启用 IOMMU 时，硬件把设备发出的 I/O 虚拟地址（IOVA）翻译成主机物理地址；即使 IOVA 和进程指针数值相同，它们也不是同一种地址。

应用可以用 `spdk_zmalloc(..., SPDK_MALLOC_DMA)` 获得满足 DMA 要求的内存，并在请求期间保持页面和映射有效。比如已经分配了 4 KiB，但命令只读一个 512 B 的逻辑块，且没有额外元数据，设备只向缓冲区写 512 B。**分配大小不是传输长度，读回的数据也不在那 16 B 的 CQE 里。**

## 2. 提交队列与 SQ 尾门铃

假设要把缓冲区 A 写到盘上。CPU 先填好 A；SPDK 分配命令标识 `CID`，写好起始逻辑块、块数和数据指针，再把命令复制到 `SQ[sq_tail]`。如果刚写的是 0 号槽，新的 `sq_tail` 就是 1，指向下一个待填的位置。

主机写 **SQ Tail Doorbell（提交队列尾门铃）**，把新的 `sq_tail` 通知控制器。上例尾指针从 `0` 走到 `1`，提交的是槽 `0`，不含槽 `1`。普通 PCIe 路径下，SPDK 的 `nvme_pcie_qpair_ring_sq_doorbell()` 先执行写屏障，再通过 MMIO 写设备寄存器（位于 PCIe BAR）：

```c
spdk_wmb();
pqpair->stat->sq_mmio_doorbell_updates++;
g_thread_mmio_ctrlr = pctrlr;
spdk_mmio_write_4(pqpair->sq_tdbl, pqpair->sq_tail);
```

写屏障保证之前写好的 SQE、地址列表和写盘数据先于门铃对控制器可见。

控制器看到尾指针前进，就从自己的 SQ 头取命令，直到新尾指针之前，再按命令里的地址对 A 发起 DMA 读。如果换成读盘，提交步骤不变，只是控制器改为向 A 发起 DMA 写。启用 `delay_cmd_submit` 时，SPDK 还可以攒几条命令，等轮询时再敲一次门铃；应用从提交成功起就得保留缓冲区，不能等门铃响了才算数。

## 3. 完成队列与相位位

一次读盘怎么知道数据到齐了？控制器先完成这条命令的数据传输，再往 CQ 的下一个空槽写完成项。应用调用 `spdk_nvme_qpair_process_completions()`，驱动查看主机内存里的 `CQ[cq_head]`。

![一次 NVMe 读：CPU 敲 SQ 尾门铃后，SSD 依次读命令、写数据、写完成项；CPU 检查完成再归还 CQ 空间](/images/spdk-nvme/ownership.png)

图中时间从上往下，箭头从发起访问的一方指向目标。例如「DMA 读 SQ 命令」由 SSD 发起，取回的命令则从主机内存流向 SSD。

槽里可能还留着上一圈的内容。区别新旧的是 **Phase Tag（P）**：初始化时各槽的 P 都是 0，SPDK 第一圈等 1。假设 CQ 有 4 个槽，CPU 消费完 3 号槽回到 0 号时，期望值翻成 0。如果 0 号槽还留着旧的 `1`，主机就不会把它当成新完成项。如果控制器已经重写了这个槽，新 `0` 就能直接匹配。控制器只更新它写入的槽，CPU 不用清槽。

SPDK v25.09 的 `nvme_pcie_qpair_process_completions()` 确认当前槽有新完成项后，才运行下面的代码推进读指针：

```c
if (spdk_unlikely(++pqpair->cq_head == pqpair->num_entries)) {
    pqpair->cq_head = 0;
    pqpair->flags.phase = !pqpair->flags.phase;
}
```

`++cq_head` 达到队列深度时，读指针回到 0。取反的是 **SPDK 自己保存的期望 P**（`pqpair->flags.phase`），不是完成项里的 `cpl->status.p`。这一圈可以分多次轮询消费，只有读指针回绕才翻转。

如果控制器分几次写一个 CQE，NVMe 要求包含新 P 的那次写在最后。SPDK 按架构保证看见匹配的 P 后，再使用本条完成信息；例如 v25.09 的 AArch64 路径在这里有 `dmb oshld`。**P 匹配只说明这是一条新完成项，不代表读写成功。** 驱动用 `CID` 找到请求，应用在完成回调里检查状态，成功才使用读回的数据。

SPDK 消费一批 CQE、推进 `cq_head` 后，把新头指针写到 **CQ Head Doorbell（完成队列头门铃）**。例如头指针从 `0` 走到 `2`，主机把槽 `0` 和 `1` 归还给控制器写后续完成项。槽 `2` 是下一个待检查的槽，不在这次归还范围内。`nvme_pcie_qpair_ring_cq_doorbell()` 的普通 MMIO 路径写的是：

```c
spdk_mmio_write_4(pqpair->cq_hdbl, pqpair->cq_head);
```

这次写入只归还槽位，不触发数据传输，也不是控制器通知主机 I/O 完成。如果应用一直不轮询，这个模式下就不会收到回调；CQ 若没有空槽，控制器也不能覆盖未消费的完成项。

### 1. 相位翻转的作用 {#phase-tag-benefits}

**主机读完不用清槽。** 假设用一个固定的有效位，控制器写完就置 `1`，主机读完就得清成 `0`。否则下一圈回到同一个槽，旧的 `1` 还会被当成新完成项。用相位位时，第二圈只认 `0`，上一圈的 `1` 留着就行。正常运行时，控制器写 CQE，主机读 CQE，不用双方轮流写同一个槽。

**轮询不必读设备寄存器。** 标记就在主机内存里的 CQE 中，固定有效位也能这样检查；翻转额外省的是清零。

**一个 bit 够用，前提是控制器不能覆盖主机还没归还的槽。** 双方都按环的顺序推进，所以主机只需要分辨眼前这个槽里是上一圈留下的，还是本圈刚写的，两者的 P 恰好相反。若允许覆盖未读的槽，覆盖一次就会丢完成项，而隔两圈连 P 都会重复。

### 2. CQ 忙轮询 {#cq-busy-polling}

在本地 PCIe NVMe 的轮询模式下，**SPDK 反复检查的是主机内存里 `CQ[cq_head]` 的 P 位**。控制器用 DMA 写入新的 CQE，驱动用下面的判断区分新旧。不读门铃，也不靠查看数据缓冲区来判断 I/O 完成。

```c
cpl = &pqpair->cpl[pqpair->cq_head];

if (!next_is_valid && cpl->status.p != pqpair->flags.phase) {
    break;
}
```

`next_is_valid` 表示同一次调用中，前一轮循环已提前确认当前槽有新完成项，本轮不用再比 P。否则就比较 P：匹配则消费并推进 `cq_head`；不匹配则结束本次扫描。驱动不会跳过这个槽，下次调用还是从这里检查。

**忙等发生在调用方。** 单次 `spdk_nvme_qpair_process_completions()` 没看到新完成项就返回，不会等控制器把它写出来。`hello_world` 的外层循环不睡眠，也不等中断，而是反复调用这个函数：

```c
while (!sequence.is_completed) {
    spdk_nvme_qpair_process_completions(ns_entry->qpair, 0);
}
```

### 3. CQ 门铃的更新时机 {#cq-doorbell-batch}

**一次轮询只要消费了至少一个 CQE，就在扫描结束后调用一次 CQ 头门铃函数，不用凑满。** 扫描遇到没有新完成项的槽，或达到本次处理上限（`++num_completions == max_completions`），就退出。下面是退出后的门铃分支（省略 `else`）：

```c
if (num_completions > 0) {
    pqpair->stat->completions += num_completions;
    nvme_pcie_qpair_ring_cq_doorbell(qpair);
}
```

**上限不是敲门铃的门槛。** SPDK v25.09 构造 PCIe qpair 时，用 CQ 槽数除以 4（整数除法），再把结果限制在 `1` 到 `128`：

```c
pqpair->max_completions_cap = pqpair->num_entries / 4;
pqpair->max_completions_cap = spdk_max(pqpair->max_completions_cap, NVME_MIN_COMPLETIONS);
pqpair->max_completions_cap = spdk_min(pqpair->max_completions_cap, NVME_MAX_COMPLETIONS);
```

调用方传 `max_completions = 0`，这条路径就用内部上限；传非零值，则取两者中较小的一个。例如 CQ 有 256 个槽，传 `0` 时每轮最多处理 64 条。如果本次只有 3 条可读，就消费 3 条后更新一次门铃；有 100 条连续可读，就先消费 64 条，剩下 36 条留给后续轮询。消费数为 0 时，不更新 CQ 头门铃。

普通路径每次调用门铃函数会发一次 MMIO 写。启用 shadow doorbell 时，SPDK 先更新内存里的影子门铃，再用控制器设置的 `EventIdx` 判断这次推进是否需要额外敲一次 MMIO 门铃。

## 4. 队列槽位与缓冲区的回收

最容易混淆的两个字段，在 `nvme_pcie_qpair_process_completions()` 里恰好挨在一起：

```c
tr = &pqpair->tr[cpl->cid];
pqpair->sq_head = cpl->sqhd;
```

第一行用 `CID` 在当前 qpair 找到**哪条命令完成**；第二行用 `SQHD` 记录**控制器已经取走哪些 SQE**。`SQHD` 是控制器生成这条 CQE 时的 SQ 头位置，不是最后一笔已完成的 I/O 编号。

假设同一 SQ 的 0、1 号槽依次提交了两笔互不依赖的写 A、B，各有自己的缓冲区。控制器取走两条命令，但 B 先完成。此时一条 `CID=B, SQHD=2` 的完成项完全合法。它给出三个不同的回收条件：

- **SQ 槽位：**头指针已经越过 0、1 号槽，主机知道这两个命令描述符已被取走。下次 SQ 尾指针绕回来，可以覆盖它们，不必等 A 完成。
- **数据缓冲区：**B 的最终回调表示设备不再用 B，A 却仍在途。此时若用下一笔数据覆盖 A，控制器可能把它写入原本留给 A 的逻辑块。A 如有单独的 PRP 列表，也不能因为 SQ 槽位空了就提前回收。
- **CQ 槽位：**装着 B 完成项的槽，要到主机用 CQ 头门铃报告已消费后，控制器才能复用。

对应用来说，**原请求的最终回调**才表示设备已用完缓冲区。从提交成功到该回调，不要改写、释放或撤销这段内存的 DMA 映射，也不要提前读出读盘结果。若 SPDK 把请求拆成多条硬件命令，`nvme_cb_complete_child()` 会等所有子请求完成才通知父请求。最终读失败时可以回收缓冲区，但不能把其中的字节当作有效结果。

## 5. 缓存一致性与线程交接

在常见支持一致性 DMA 的 x86 服务器上，写盘前应用不必逐条刷 CPU cache line，读盘后也不必手动失效缓存。平台负责让 CPU 和设备看到彼此的写入；写屏障负责先后顺序；请求回调才告诉应用何时拿回这段内存。缓存一致性不会让整块 4 KiB 的 DMA 变成一次原子操作。读盘未完成就去读目标缓冲区，仍有可能看到一部分新数据、一部分旧数据。非一致性平台还需要平台相应的缓存维护，不能照搬 x86 的做法；`volatile` 也不能代替这些约定。

同一 I/O qpair 在同一时刻只由一个线程操作，包括提交和轮询。这解决的是 CPU 线程之间对队列的竞争，不会替业务线程保护缓冲区。例如让线程甲独占 qpair，负责提交和轮询。读成功后，甲在回调中通过有同步语义的消息队列把缓冲区交给线程乙解析；乙用完才还池。**回调结束了设备对缓冲区的使用，没有结束下游消费者的使用。**

写盘还要区分另一条边界：普通写成功回调后，主机可以复用源缓冲区。如果设备启用了易失写缓存，这并不单独保证掉电不丢数据；需要持久化保证时，要看写命令的 FUA（Force Unit Access）或后续 Flush 的语义。

## 参考资料

- [NVM Express Base Specification 2.3：§3.3.1 队列操作、§4.2 完成项格式及 Phase Tag](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-Revision-2.3-2025.08.01-Ratified.pdf)
- [NVMe over PCIe Transport 1.2：§3.4.1 命令处理、§3.4.2 资源回收](https://nvmexpress.org/wp-content/uploads/NVM-Express-PCI-Express-Transport-Specification-Revision-1.2-2025.03.11-Ratified.pdf)
- [SPDK v25.09：SQ 提交、CQ 轮询和 tracker](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L659-L701)；[期望 P 的比较与翻转](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L922-L955)；[完成路径（含批量归还 CQ 槽位）](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L919-L987)
- [SPDK v25.09：SQ 尾门铃与写屏障](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L248-L275)；[CQ 头门铃](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L277-L297)
- [SPDK v25.09：CQ 批量上限的计算](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L149-L157)；[上下限常量](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L9-L14)；[本次轮询上限与门铃条件](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L910-L982)；[影子门铃与 EventIdx](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L217-L245)
- [SPDK v25.09：完成队列的非阻塞轮询接口](https://github.com/spdk/spdk/blob/v25.09/include/spdk/nvme.h#L2154-L2180)；[hello_world 的外层忙轮询](https://github.com/spdk/spdk/blob/v25.09/examples/nvme/hello_world/hello_world.c#L274-L282)
- [SPDK v25.09：子请求完成回调](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_internal.h#L1660-L1676)；[hello_world 的读写回调与缓冲区回收](https://github.com/spdk/spdk/blob/v25.09/examples/nvme/hello_world/hello_world.c#L68-L138)
- [SPDK：用户态 DMA 和地址映射](https://spdk.io/doc/memory.html)；[NVMe 驱动的队列与线程模型](https://spdk.io/doc/nvme.html)
- [Linux 内核：DMA 地址、缓存一致性与内存屏障](https://docs.kernel.org/core-api/dma-api-howto.html)；[NVM Command Set 1.2：Write、FUA 与 Flush](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-Revision-1.2-2025.08.01-Ratified.pdf)
