---
title: "SPDK 读写裸盘：CPU 和 SSD 控制器如何共用一块内存？"
date: 2026-12-08T12:38:00+08:00
draft: false
tags: ["SPDK", "NVMe", "DMA", "PCIe"]
categories: ["技术"]
---

拆解 SPDK 读写中的 I/O 队列、Admin 队列与两个门铃，说清 DMA 缓冲区何时可复用。

`spdk_nvme_ns_cmd_write()` 返回 `0`，能把原缓冲区改成下一笔的数据吗？不能。`0` 只表示 SPDK 接下了请求，控制器可能还没取走命令。**SQ 槽腾空和 DMA 缓冲区可复用，是两件事。**

## 1. 队列与 DMA 缓冲区布局 {#1}

以下以 SPDK v25.09 的本地 PCIe NVMe 轮询路径为例。应用读写的是 namespace，也就是按逻辑块寻址的存储空间。提交队列（SQ）、完成队列（CQ）和数据缓冲区都在主机内存中；这里不讨论 NVMe-oF 或放在控制器内存（CMB）里的队列。

每个队列对（qpair）包含 SQ 和 CQ 两个环。它们和数据缓冲区都在主机内存里，但读写方向不同：

| 主机内存 | CPU 做什么 | SSD 控制器做什么 |
| --- | --- | --- |
| 提交队列 SQ | 写 64 B 命令（SQE） | 通过 DMA 读取命令 |
| 完成队列 CQ | 轮询并读取 16 B 完成项（CQE） | 通过 DMA 写入完成项 |
| 写盘缓冲区 | 提交前填好待写数据 | 通过 DMA 读取数据 |
| 读盘缓冲区 | 成功完成后读取结果 | 通过 DMA 写入数据 |

建队列时，SPDK 交给控制器的是两个环的设备地址和深度，不是软件 qpair 对象。每笔命令再用 PRP（页地址或页地址列表）或 SGL（分段描述符）指出缓冲区在哪。CPU 用进程虚拟地址，设备用 DMA 地址；启用 IOMMU 时，设备发出的 IOVA 由 IOMMU 翻译成主机物理地址，即便直接用进程虚拟地址作为 IOVA、两者数值相同，它们仍分属不同的地址空间。

应用可以用 `spdk_zmalloc(..., SPDK_MALLOC_DMA)` 分配 DMA 内存，但**分配了多少，不等于命令传输多少**。比如分配 4 KiB，命令只读一个 512 B 的逻辑块且不传额外元数据，控制器就只写 512 B。读回的字节在数据缓冲区里，不在那 16 B 的 CQE 里。

## 2. 命令提交与 SQ 尾门铃 {#2-sq}

以写 A 缓冲区为例。应用先填好 A，SPDK 再分配命令标识 `CID`，把逻辑块地址、块数和数据指针写进 SQE，放到 `SQ[sq_tail]`。如果写的是槽 `0`，`sq_tail` 就推进到 `1`，指向下一个待填的槽。

**SQ Tail Doorbell（提交队列尾门铃）告诉控制器：有新命令可以取了。** 门铃写的是新尾索引，不是新增条数。`0 → 1` 发布槽 `0`，不含槽 `1`；回绕时也按环形顺序解释。普通 PCIe 路径下，`nvme_pcie_qpair_ring_sq_doorbell()` 先做写屏障，再通过 MMIO 写 PCIe BAR 中的寄存器：

```c
spdk_wmb();
pqpair->stat->sq_mmio_doorbell_updates++;
g_thread_mmio_ctrlr = pctrlr;
spdk_mmio_write_4(pqpair->sq_tdbl, pqpair->sq_tail);
```

写屏障保证此前的 SQE、地址列表和待写数据先于门铃对控制器可见。控制器沿自己的 SQ 头取到新尾之前，再按 SQE 给的地址 DMA 读 A。若是读盘，提交步骤相同，控制器改为往 A 里 DMA 写。

启用 `delay_cmd_submit` 时，SPDK 可以先攒命令，等轮询时再一起通知控制器。缓冲区从提交成功起就要留着，不是从敲门铃那一刻才开始。

## 3. 完成队列与轮询回收 {#3}

控制器完成数据传输后，把结果状态写进 CQ 的下一个空槽。主机怎么知道那里是刚写的 CQE，而不是上一圈留下的内容？

![一次 NVMe 读：CPU 敲 SQ 尾门铃后，SSD 依次读命令、写数据、写完成项；CPU 检查完成再归还 CQ 空间](/images/spdk-nvme/ownership.png)

图中时间从上往下，箭头表示哪一方发起访问。例如「DMA 读 SQ 命令」由 SSD 发起，命令字节则从主机内存流向 SSD。

### 3.1 Phase Tag 翻转机制 {#phase-tag-benefits}

**控制器写 CQE 的 Phase Tag（P）；SPDK 为当前读位置保存一个「期望 P」。** NVMe 规定控制器首次向槽写入完成项时使用 P=`1`。SPDK 重置 qpair 时就把各槽的 P 清为 `0`，把软件期望值设为 `1`，这样未写过的槽不会匹配。控制器写指针每回绕一次就换一个 P；主机按自己的读指针翻转，两边不必同时回绕。

假设 CQ 有 4 个槽。主机消费完槽 `3`，下一次要检查槽 `0`，这时把期望 P 翻成 `0`。如果槽 `0` 还是第一圈留下的 `1`，就不读；如果控制器已经写了本圈新的 `0`，就消费。SPDK 在 `nvme_pcie_qpair_process_completions()` 中这样推进：

```c
if (spdk_unlikely(++pqpair->cq_head == pqpair->num_entries)) {
    pqpair->cq_head = 0;
    pqpair->flags.phase = !pqpair->flags.phase;
}
```

翻的是软件字段 `pqpair->flags.phase`，不是 `cpl->status.p`。**整圈可以分多次轮询，只有 `cq_head` 从末槽回到槽 `0` 才翻转。**

如果用固定有效位，控制器每次置 `1`，主机消费后还得清成 `0`，否则下次会认成新条目。把标记放在主机内存的 CQE 里，轮询就不必读设备寄存器；用相位翻转替代固定有效位，则进一步省掉主机清槽的写操作，正常运行时控制器写 CQE、主机只读 CQE。一个 bit 足够的前提是控制器不能覆盖主机尚未归还的槽：主机眼前只需分辨上一圈的旧值和这一圈的新值。

### 3.2 CQ 忙轮询 {#cq-busy-polling}

**反复检查的是主机内存中 `CQ[cq_head]` 的 P 位**，不是读门铃寄存器，也不是看数据缓冲区变没变。SPDK v25.09 的核心判断是：

```c
cpl = &pqpair->cpl[pqpair->cq_head];

if (!next_is_valid && cpl->status.p != pqpair->flags.phase) {
    break;
}
```

同一次 `while (1)` 扫描里，处理上一条完成项时会顺带偷看下一个槽的 P 位（跨过环尾时用翻转后的期望 P）来预取该命令的软件跟踪项（tracker）；如果已经确认有效，`next_is_valid` 为真，本轮就不用再比。否则就按上面的判断检查：P 不匹配则结束本次扫描，不跳过这个槽，下次还是从这里查。P 匹配只说明**有一条新完成项**，不等于 I/O 成功。

控制器若把一个 CQE 分几次写，包含新 P 的那次写必须放在最后。驱动按 CPU 架构安排读顺序，例如 v25.09 的 AArch64 路径使用 `dmb oshld`；随后用 `CID` 找请求并走完成路径。应用在回调里检查状态，读成功才使用数据。

单次 `spdk_nvme_qpair_process_completions()` 找不到新的 CQE 就返回，不会原地等控制器。**忙等在调用方的外层。** `hello_world` 的原例是一直重试，直到读完成回调设置 `sequence.is_completed`：

```c
while (!sequence.is_completed) {
    spdk_nvme_qpair_process_completions(ns_entry->qpair, 0);
}
```

### 3.3 CQ 头门铃更新时机 {#cq-doorbell-batch}

**CQ Head Doorbell（完成队列头门铃）告诉控制器：到新头之前的 CQ 槽都已消费，可以复用。** 比如 `cq_head` 从 `0` 推到 `2`，归还的是槽 `0` 和 `1`，不含下一次要检查的槽 `2`。门铃不通知主机 I/O 完成，也不会搬运数据。普通路径把新头索引写进设备寄存器：

```c
spdk_mmio_write_4(pqpair->cq_hdbl, pqpair->cq_head);
```

那么要处理几个 CQE 才写？**有 1 个就够。** 一次轮询扫到第一个没有新 CQE 的槽，或碰到 `++num_completions == max_completions`，就停止。循环结束后只要处理了至少一条，就调用一次门铃函数；处理 `0` 条就不写 CQ 头门铃。下面是 v25.09 退出扫描后的分支，省略 `else`：

```c
if (num_completions > 0) {
    pqpair->stat->completions += num_completions;
    nvme_pcie_qpair_ring_cq_doorbell(qpair);
}
```

**上限不是门槛。** 构造 PCIe qpair 时，SPDK 用 CQ 深度除以 `4`（整数除法），再把结果限制到 `[1, 128]`：

```c
pqpair->max_completions_cap = pqpair->num_entries / 4;
pqpair->max_completions_cap = spdk_max(pqpair->max_completions_cap, NVME_MIN_COMPLETIONS);
pqpair->max_completions_cap = spdk_min(pqpair->max_completions_cap, NVME_MAX_COMPLETIONS);
```

调用方传 `max_completions = 0` 时使用内部上限；传非零则取两者较小值。比如深度 `256`、传 `0` 时，一次最多处理 `64` 条。当前可连续消费 `3` 条就消费 `3` 条之后写一次；有 `100` 条就处理 `64` 条之后写一次，剩下 `36` 条留待下次。应用若一直不 poll，既不会收到回调，也不会归还 CQ 槽；控制器不能覆盖还没归还的条目。

上面的「写一次」说的是普通 MMIO 路径。启用 shadow doorbell 时，函数先写主机内存里的影子门铃，再根据控制器设置的 `EventIdx` 决定是否还要发一次 MMIO 写。

## 4. 队列槽位与缓冲区回收 {#4}

同一条 CQE 里的两个字段，很容易被混成一件事：

```c
tr = &pqpair->tr[cpl->cid];
pqpair->sq_head = cpl->sqhd;
```

`CID` 说明**哪条命令完成**，从当前 qpair 的 tracker 表找到请求。`SQHD` 则是控制器生成这条 CQE 时的 SQ 头位置，说明**哪些 SQE 已被取走**，不是最后一个已完成命令的编号。

假设槽 `0` 和槽 `1` 放了两笔互不依赖的写 A、B，控制器取走两条命令，但 B 先完成。主机收到 `CID=B, SQHD=2`，这时有三种不同的回收条件：

- **SQ 槽：**控制器已取走槽 `0` 和槽 `1` 的 SQE；主机下次绕回来就可覆盖，不必等 A 完成。
- **数据缓冲区：**B 的最终回调到达后可以复用 B，A 还不能动。此时覆盖 A，控制器可能把新内容写进原本留给 A 的逻辑块。A 的 PRP 列表若也需要被设备访问，同样不能提前回收。
- **CQ 槽：**装着 B 的 CQE 的槽，要等主机用 CQ 头门铃报告已消费，控制器才可重新使用。

认准**原请求的最终回调**。从提交成功到最终回调前，不要改写、释放缓冲区、撤销其 DMA 映射，或提前读取读盘结果。SPDK 如果把一笔请求拆成多条硬件命令，`nvme_cb_complete_child()` 会等所有子请求完成才通知父请求。最终读失败也能回收缓冲区，但不能把里面的字节当成有效数据。

## 5. 一致性、线程交接与绑核 {#5}

### 5.1 缓存一致性与线程交接 {#51}

在常见支持一致性 DMA 的 x86 服务器上，应用不必逐条刷写盘数据的 cache line，也不必在读盘完成后手动失效缓存。缓存一致性处理的是 CPU 和设备能否看到彼此的写入；屏障处理的是访问顺序；回调确定的是何时能拿回缓冲区。**一致性不让整块 DMA 变成原子操作。** 提前读 4 KiB 的目标缓冲区，仍可能拿到一部分新数据、一部分旧数据。非一致性平台需要相应的缓存维护，`volatile` 也不能替代这些约定。

对无锁的 I/O qpair，提交和轮询同一时刻只能由单个线程负责。比如线程甲独占一个 I/O qpair，读成功后在回调里通过有同步语义的消息队列把缓冲区交给线程乙；等乙解析完才能还池。回调结束的是**设备对这块内存的使用**，不是其他 CPU 线程对它的使用。

写请求还要区分复用和持久化。写成功回调后，源缓冲区可以复用；设备如果开了易失写缓存，这不等于现在掉电数据也不丢。需要持久化保证时，看写命令的 FUA（Force Unit Access）或后续 Flush 的语义。

### 5.2 轮询线程绑核与超线程 {#52}

单线程独占 I/O qpair 后，部署时常遇到两个问题：poll 线程该绑到哪颗核，以及要不要关闭超线程（SMT）？**SPDK 并不要求关闭 SMT。** 性能上，先让 poll 线程、NVMe 设备和 DMA 内存尽量在同一个 NUMA 节点。测低延迟时，先让每个 poll 线程占用一个不同的物理核，并把普通任务和中断移开。绑到一个逻辑 CPU 不等于独占物理核：如果同核的另一个逻辑 CPU 在跑重负载，仍会争用执行资源和缓存。

SPDK 26.01 的官方 NVMe bdev 压测打开了 SMT；AMD EPYC 9005 调优指南则建议延迟敏感的 poll 部署关闭 SMT。这并不矛盾。先保留 SMT，但把 poll 核的同核逻辑 CPU 留空；需要更强的隔离时，再用相同的核数、qpair、队列深度和负载对比关闭 SMT 的结果，分别看 IOPS 和 P99.9/P99.99。不要把相同物理核上的两个 poll 线程当成两个独立物理核来算。

## 6. Admin SQ/CQ 与控制面 {#admin-queue}

前面五节讲的都是已经建好的 I/O 队列。控制器刚上电时还没有任何 I/O 队列，主机怎么发第一条命令、怎么把这些 I/O 环登记给控制器？靠的是 **Admin SQ/CQ**（Queue ID 固定为 `0`，简称 ASQ/ACQ）。它是控制器的管理通道，负责初始化、配置参数和创建 I/O 队列。

### 6.1 控制器引导与主要职责 {#admin-queue-role}

每个 NVMe 控制器只有一对 Admin SQ/CQ，始终 1:1 绑定。I/O 队列本身要靠 Admin 命令来建，所以 Admin SQ/CQ 不能通过命令创建，只能先通过 PCIe 控制器寄存器登记。

在使能控制器（`CC.EN = 1`）之前，SPDK 先为 `ctrlr->adminq`（QID `0`）分配主机 DMA 内存，把 ACQ 各槽的 Phase Tag 清为 `0`；随后 `nvme_pcie_ctrlr_enable()` 把两个环的基地址写进 `ASQ`、`ACQ` 寄存器，把队列深度（0-based）写进 `AQA` 寄存器：

```c
if (nvme_pcie_ctrlr_set_asq(pctrlr, padminq->cmd_bus_addr)) {
    NVME_CTRLR_ERRLOG(ctrlr, "set_asq() failed\n");
    return -EIO;
}

if (nvme_pcie_ctrlr_set_acq(pctrlr, padminq->cpl_bus_addr)) {
    NVME_CTRLR_ERRLOG(ctrlr, "set_acq() failed\n");
    return -EIO;
}

aqa.raw = 0;
/* acqs and asqs are 0-based. */
aqa.bits.acqs = nvme_pcie_qpair(ctrlr->adminq)->num_entries - 1;
aqa.bits.asqs = nvme_pcie_qpair(ctrlr->adminq)->num_entries - 1;

if (nvme_pcie_ctrlr_set_aqa(pctrlr, &aqa)) {
    NVME_CTRLR_ERRLOG(ctrlr, "set_aqa() failed\n");
    return -EIO;
}
```

NVMe 规范允许 ASQ/ACQ 深度在 `2` 到 `4,096` 之间，SPDK v25.09 本地 PCIe 路径至少分配 `256` 个槽。寄存器写好后，`nvme_ctrlr_enable()` 再置 `CC.EN = 1`，等 `CSTS.RDY = 1`，控制器就绪，Admin 通道正式可用。

本地 PCIe 场景下，Admin SQ/CQ 只承接控制面命令：

- **探测与配置：**`Identify`（读取控制器和 namespace 能力）、`Get/Set Features`（如申请 I/O 队列数量）、`Get Log Page`（SMART/健康信息、错误日志）。
- **管理 I/O 队列：**先发 `Create I/O Completion Queue`，成功后再发 `Create I/O Submission Queue`，把每个 I/O 环的 DMA 地址、深度和队列 ID 告诉控制器；删除时顺序相反，先删 SQ 再删 CQ。
- **事件与运维：**`Asynchronous Event Request`（异步事件通知）、`Keep Alive`、`Abort`、固件更新和格式化等。

带数据载荷的 Admin 命令（比如 `Identify` 写回控制器数据、`Get Log Page` 写回日志页）同样通过 PRP/SGL 指定主机缓冲区，也遵守第 4 节的完成边界：Admin CQE 返回前，不要提前读出缓冲区内容。

### 6.2 与 I/O 队列的异同 {#admin-vs-io-queue}

Admin SQ/CQ 和 I/O SQ/CQ 共用同一套底层传输机制：都是 64 B SQE、16 B CQE、Phase Tag 翻转，以及 PCIe BAR 里的两个门铃（Admin 队列占最前面的 `SQ0TDBL` 和 `CQ0HDBL`）。区别在协议职责和 SPDK 的并发模型：

| 维度 | Admin SQ/CQ | I/O SQ/CQ |
| --- | --- | --- |
| 队列 ID 与数量 | QID 固定为 `0`，每控制器一对（1:1） | QID 从 `1` 起，按需建多对 |
| 创建方式 | `CC.EN = 1` 前写 `ASQ`/`ACQ`/`AQA` 寄存器 | 经 Admin 队列发 `Create I/O CQ/SQ` 命令 |
| 承载命令 | 控制面命令（Admin 命令集） | 数据面读写（NVM 等 I/O 命令集） |
| SPDK 并发模型 | 控制器级共享，`nvme_ctrlr_lock` 加锁 | 无锁，同一时刻仅单线程操作 |
| 轮询入口 | `spdk_nvme_ctrlr_process_admin_completions()` | `spdk_nvme_qpair_process_completions()` |

普通读写不会走 Admin 队列，既有协议限制，也有并发原因。协议上，NVMe 规范规定 Admin SQ 只接受 Admin 命令集（以及 NVMe-oF 的 Fabrics 命令集），不能提交普通 NVM 读写命令。实现上，整个控制器只有一对 `ctrlr->adminq`，多个线程可能各自查日志或建删 I/O 队列，因此 SPDK 在公开 Admin 提交接口（如 `spdk_nvme_ctrlr_cmd_admin_raw()`）、`spdk_nvme_ctrlr_process_admin_completions()` 以及 `nvme_pcie_qpair_process_completions()` 的 admin 分支里，都会用 `nvme_ctrlr_lock(ctrlr)` 加锁保护；把数据面拆到多对无锁的 I/O qpair 上，才能避免全局锁争用。

还有一个容易忽略的联动：应用异步创建 PCIe I/O qpair 时，在 `Create I/O CQ/SQ` 尚未完成前，轮询这个新建的 I/O qpair 会在内部代为调用 `spdk_nvme_qpair_process_completions(ctrlr->adminq, 0)` 推进建队完成；建队完成进入就绪连接状态（`CONNECTED`）后，日常数据面轮询就不再碰 `adminq` 和控制器锁。

## 参考资料 {#_1}

- [NVM Express Base Specification 2.3：§3.1.4 AQA/ASQ/ACQ 寄存器、§3.3.1 队列操作、§4.2 完成项格式及 Phase Tag、§5.2–5.3 Admin 命令](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-Revision-2.3-2025.08.01-Ratified.pdf)
- [NVMe over PCIe Transport 1.2：§3.1.2 SQ0TDBL/CQ0HDBL 与门铃寄存器、§3.4.1 命令处理、§3.4.2 资源回收](https://nvmexpress.org/wp-content/uploads/NVM-Express-PCI-Express-Transport-Specification-Revision-1.2-2025.03.11-Ratified.pdf)
- [SPDK v25.09：Admin 队列寄存器配置 `nvme_pcie_ctrlr_enable()`](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie.c#L1005-L1032)；[Admin qpair 构造与 I/O 队列创建命令](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L261-L420)；[连接态轮询 adminq 与加锁分支](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L890-L908)；[Admin 完成轮询](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr.c#L4581-L4625)；[公开 Admin 提交接口加锁](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr_cmd.c#L125-L146)
- [SPDK v25.09：SQ 提交路径](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L659-L701)；[SQ 尾门铃与写屏障](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L248-L275)；[CQ 头门铃](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L277-L298)
- [SPDK v25.09：CQ 相位初始化](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L39-L57)；[P 比较、回绕翻转、完成处理和批量归还](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L910-L982)；[非阻塞接口](https://github.com/spdk/spdk/blob/v25.09/include/spdk/nvme.h#L2154-L2180)；[hello_world 的外层忙循环](https://github.com/spdk/spdk/blob/v25.09/examples/nvme/hello_world/hello_world.c#L274-L282)
- [SPDK v25.09：批量上限计算](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L149-L157)；[上下限常量](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L9-L14)；[影子门铃与 EventIdx](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_internal.h#L217-L245)
- [SPDK v25.09：子请求完成回调](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_internal.h#L1660-L1676)；[hello_world 的读写回调与缓冲区回收](https://github.com/spdk/spdk/blob/v25.09/examples/nvme/hello_world/hello_world.c#L68-L138)
- [SPDK：用户态 DMA 和地址映射](https://spdk.io/doc/memory.html)；[NVMe 驱动的队列与线程模型](https://spdk.io/doc/nvme.html)
- [Linux 内核：DMA 地址、缓存一致性与内存屏障](https://docs.kernel.org/core-api/dma-api-howto.html)；[NVM Command Set 1.2：Write、FUA 与 Flush](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-Revision-1.2-2025.08.01-Ratified.pdf)
- [SPDK：NUMA 与 CPU 亲和性](https://spdk.io/doc/numa_guidelines.html)；[SPDK 26.01 NVMe Bdev Performance Report：表 2 的 SMT 配置](https://review.spdk.io/download/performance-reports/SPDK_nvme_bdev_perf_report_amd_2601.pdf)；[AMD EPYC 9005 SPDK 调优指南：§8.5 SMT 与轮询](https://docs.amd.com/api/khub/documents/3aJzjC1DYNg6C~AA98tr5g/content)；[Linux 内核：CPU、IRQ 与 SMT 隔离](https://docs.kernel.org/admin-guide/cpu-isolation.html)
