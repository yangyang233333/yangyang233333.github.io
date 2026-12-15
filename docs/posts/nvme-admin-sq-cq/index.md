---
title: "NVMe 协议之 Admin SQ/CQ"
date: 2026-12-15
tags: ["NVMe", "SPDK", "PCIe"]
description: "详解 NVMe 管理队列的初始化、命令提交与完成机制，再看 SPDK 如何创建 I/O 队列、读取 SMART 日志并处理异步事件。"
---

从一条健康日志查询说起，看看 NVMe 管理队列如何建立、提交命令和返回结果。

## 1. NVMe 的 Admin SQ/CQ

### 1.1 管理队列与 I/O 队列 {#1-io}

抓到一条 NVMe 命令，操作码是 `0x02`，控制器往主机内存写了 512 B。能断定它读了一个 512 B 的逻辑块吗？

还得看命令来自哪条队列。在使用 NVM 命令集的 I/O 提交队列里，`0x02` 是 `Read`。在管理提交队列里，`0x02` 是 `Get Log Page`，读出来的 512 B 可能恰好是一整页 SMART 健康日志。

以本地 PCIe NVMe SSD 为例，每个控制器只有一对管理队列，两条队列的编号（QID）都是 `0`：

- **Admin SQ**（Submission Queue，提交队列）：主机写入管理命令，控制器从中取走命令。每个提交项（SQE）占 64 B。
- **Admin CQ**（Completion Queue，完成队列）：控制器写入命令的执行结果，主机从中取走完成项。每个完成项（CQE）占 16 B。

管理队列按控制器设置。即使控制器提供了多个命名空间（Namespace），主机查询其中任何一个的逻辑块大小，用的都是这对管理队列。真正读写这些逻辑块时，命令走编号从 `1` 开始的 I/O 队列。

| 管理命令 | 用途 |
| --- | --- |
| Identify | 查询控制器能力、命名空间容量和逻辑块格式 |
| Get / Set Features | 读取或设置设备参数，例如协商 I/O 队列数量 |
| Create / Delete I/O CQ、SQ | 建立或删除 I/O 队列 |
| Get Log Page | 读取健康信息、错误记录等日志 |
| Asynchronous Event Request | 等待控制器报告健康告警等异步事件 |

### 1.2 管理队列的初始化 {#2}

创建 I/O 队列要往 Admin SQ 发命令。那第一对管理队列怎么建？

在控制器尚未启用时，主机先在内存中分配两个环形队列，再通过 PCIe 写控制器的三个寄存器。这一步不用发 NVMe 命令。

- `ASQ` 和 `ACQ` 分别保存 Admin SQ 和 Admin CQ 的起始地址。这里填的是控制器做 DMA 时用的地址，不能直接填进程里的虚拟指针。
- `AQA` 里的 `ASQS` 和 `ACQS` 分别指定两个队列的槽位数，字段值都等于槽位数减一。两个队列各有 256 个槽位时，两个字段都填 `255`。

每条管理队列可以有 2 到 4096 个槽位。以 256 个槽位为例，Admin SQ 占 `256 × 64 B = 16 KiB`，Admin CQ 占 `256 × 16 B = 4 KiB`。环形队列要留一个空槽区分队满和队空，所以 256 个槽位最多同时放 255 个尚未被对端取走的条目。

完成配置后，主机把 `CC.EN` 设为 `1`，启用控制器。等控制器把 `CSTS.RDY` 置为 `1`，主机就能提交第一条管理命令了。

### 1.3 一次 SMART 日志查询

假设主机要读完整的 SMART 健康日志。这里涉及三块不同的内存：Admin SQ 里的命令、接收日志的 DMA 缓冲区、Admin CQ 里的完成项。协议规定控制器往哪里写日志，至于驱动是否直接用应用提供的缓冲区，取决于具体实现。

**提交命令。** 主机准备一个 512 B 的接收缓冲区，在 Admin SQ 的队尾填一条 `Get Log Page` 命令。下面是这条命令里的几个关键字段：

| 字段 | 本例取值 | 含义 |
| --- | --- | --- |
| OPC | `0x02` | 操作是读取日志页 |
| LID | `0x02` | 选择 SMART 健康日志页 |
| CID | `7` | 主机分配的命令编号，用于匹配完成项 |
| NUMD | `127` | 512 B 等于 128 个 4 B 的双字，计数从零开始 |
| PRP1 | 缓冲区的 DMA 地址 | 本例中整个缓冲区都在同一内存页内 |

前两个 `0x02` 碰巧相同。要改成查错误日志，只需换日志页编号并按需调整长度等参数，操作码仍是 `0x02`。

**通知控制器。** 主机确保命令内容对控制器可见，再把新的队尾下标写入 Admin SQ 尾门铃 `SQ0TDBL`。门铃里没有命令本身。控制器根据队尾位置，从 Admin SQ 取走新命令。

**写回结果。** 命令成功时，控制器先通过 DMA 把 512 B 日志写到 `PRP1` 指向的缓冲区，再往 Admin CQ 写一条 16 B 的 CQE。**日志内容在缓冲区里，CQE 告诉主机哪条命令完成了、是否成功。**

### 1.4 完成项与队列回绕

主机处理 Admin CQ 时，要回答三个不同的问题。

**这是新完成项吗？** 每条 CQE 有一位 Phase Tag。主机初始化时把所有槽位的这一位清零。第一圈，控制器每写一条新 CQE，就把该槽位的 Phase Tag 置为 `1`。主机在队头看到 `1`，才读取这条完成项。队头绕回起点后，主机改为等 `0`。控制器重用哪个槽位，就翻转哪个槽位的 Phase Tag。

**哪条命令完成了？** CQE 里的 `SQID = 0` 指向 Admin SQ，`CID = 7` 对应刚才的日志查询。CID 在同一条 SQ 上尚未完成的命令中必须唯一。主机找到对应的请求后，还要检查完成状态，确认成功才能使用日志内容。

**哪些槽位能重用？** `SQHD` 记录的是控制器生成这条 CQE 时的 SQ 头指针。主机据此回收控制器已经取走命令的那些 SQ 槽位。至于 CQ，主机处理完一批完成项后，把新的队头下标写入 `CQ0HDBL`，控制器才知道这些 CQ 槽位可以重用。

为什么不能用 `SQHD` 判断命令是否完成？假设主机先提交 `CID = 6` 的异步事件请求（AER），再提交 `CID = 7` 的日志查询。控制器可以取走两条命令，先完成日志查询。此时 AER 占过的 SQ 槽位已经可以回收，但请求仍在等事件，`CID = 6` 还不能复用。

如果主机启用了温度告警通知，温度越过阈值时，控制器可以完成这条 AER，在 CQE 里报告事件类型和相关日志页编号。主机想知道具体温度，还要再发一条 `Get Log Page`，读取 SMART 健康日志。

### 1.5 I/O 队列的创建顺序

主机用 `Set Features` 的 `Number of Queues` 功能协商可用的 I/O SQ 和 CQ 数量。拿到数量后，还要为每条队列分配内存，再发管理命令告诉控制器队列在哪里。

假设要创建 I/O SQ 1，把它关联到 I/O CQ 1。主机先提交 `Create I/O Completion Queue`，指定 CQ 1 的地址和大小。等创建成功，再提交 `Create I/O Submission Queue`，除了指定 SQ 1 的地址和大小，还要填 `CQID = 1`。这个字段必须指向一条已经存在的 I/O CQ，所以 CQ 要先建。

**两条创建命令的完成项都写回 Admin CQ。** `CQID = 1` 指定的是今后从 I/O SQ 1 取走的命令在哪里完成。协议允许多个 I/O SQ 关联同一条 I/O CQ，并不要求 SQ 和 CQ 的编号相同。

## 2. SPDK 如何使用 Admin SQ/CQ

以下以 SPDK v25.09 的 PCIe 驱动为例，应用直接使用 NVMe 驱动接口，以轮询方式收取完成项。

### 2.1 控制器与 adminq

SPDK 用一个 `spdk_nvme_qpair` 表示一对提交队列和完成队列。初始化控制器时，`nvme_pcie_ctrlr_construct_admin_qpair()` 把管理队列对保存在 `ctrlr->adminq`，传给 `nvme_qpair_init()` 的队列编号是 `0`。

`nvme_pcie_ctrlr_enable()` 把 `cmd_bus_addr` 写入 `ASQ`，把 `cpl_bus_addr` 写入 `ACQ`，再用 `num_entries - 1` 填写 `AQA` 的两个大小字段。控制器就绪后，SPDK 就通过这对队列发出 `Identify`、协商 I/O 队列数量等管理命令。

### 2.2 从建队列到读 512 B {#3-512-b}

工作线程调用 `spdk_nvme_ctrlr_alloc_io_qpair()`。假设分到的队列编号是 `1`，SPDK 的 PCIe 驱动会把 I/O SQ 1 和 I/O CQ 1 配成一对。

![SPDK 通过 Admin SQ 先创建 CQ 1，再创建 SQ 1，两条命令都在 Admin CQ 完成。随后的读命令走 I/O SQ 1，在 I/O CQ 1 完成。](queue-sequence.png)

在 `nvme_pcie_ctrlr_cmd_create_io_cq()` 里，SPDK 从 `ctrlr->adminq` 分配请求，把新 I/O CQ 的 `cpl_bus_addr` 填进命令的 `PRP1`。前者决定这条管理命令走哪条队列，后者告诉控制器要把哪块内存当作新 CQ。

创建 CQ 的回调 `nvme_completion_create_cq_cb()` 检查完成状态。成功后，它才调用 `nvme_pcie_ctrlr_cmd_create_io_sq()`，把新 SQ 的 `cmd_bus_addr` 填进 `PRP1`，把新 CQ 的编号填进 `CQID`。

等这对队列连好，假设命名空间的逻辑块大小是 512 B，线程调用 `spdk_nvme_ns_cmd_read()` 读一个块。此时 `0x02` 出现在 I/O SQ 1，读到的 512 B 是用户数据，完成项写到 I/O CQ 1。整个读请求不经过 `ctrlr->adminq`。

### 2.3 SMART 日志的提交与回调

同样是读 512 B，应用要查 SMART 日志时，调用的是 `spdk_nvme_ctrlr_cmd_get_log_page()`。参数里有控制器、日志页编号、接收缓冲区和回调，不需要传 I/O 队列对。

**提交时。** 这个接口转到 `spdk_nvme_ctrlr_cmd_get_log_page_ext()`，填好操作码、日志页编号和长度。`nvme_ctrlr_submit_admin_request()` 最终调用 `nvme_qpair_submit_request(ctrlr->adminq, req)`。PCIe 驱动给请求分配一条跟踪记录（tracker），把它的编号写进命令的 `CID`。

**完成时。** `nvme_pcie_qpair_process_completions()` 检查 Phase Tag，用 `cpl->cid` 查找保存了回调的跟踪记录，用 `cpl->sqhd` 更新 SQ 头指针。

日志数据还要经过一次拷贝。这个版本的日志接口通过 `nvme_allocate_request_user_copy()` 单独分配一块 DMA 缓冲区，控制器把日志写到这里。`nvme_user_copy_cmd_complete()` 再把日志拷到应用传入的缓冲区，最后调用应用的回调。

提交接口返回 `0` 只表示请求已提交。**应用要把缓冲区保留到回调，确认命令成功后再读。**

### 2.4 Admin CQ 的轮询与异步事件 {#4-admin-cq}

正常读写期间，SPDK 提供两个不同的轮询入口：

- `spdk_nvme_qpair_process_completions(qpair, 0)`：工作线程轮询自己已经连好的 I/O 队列，处理读写完成项。
- `spdk_nvme_ctrlr_process_admin_completions(ctrlr)`：SPDK 拿到控制器锁后，调用同一个轮询函数，传入的队列对是 `ctrlr->adminq`。这次调用只处理已经就绪的完成项，不会等到所有命令都完成才返回。

不同线程可以共用同一控制器的管理队列。即使线程 A 提交了日志查询，线程 B 也可能在轮询 Admin CQ 时执行它的回调。应用如果要求在原线程处理结果，就需要把结果送回线程 A。

温度告警也从这个入口进来。收到 AER 的完成项时，`nvme_ctrlr_async_event_cb()` 把事件放进待处理列表。正常运行时，SPDK 会重新提交一条 AER，继续接收后续通知。

如果读写回调一直正常，查询 SMART 日志的回调却迟迟不来，先检查有没有线程在定期处理 Admin CQ。把 I/O CQ 轮询得再勤，也收不到那条 `Get Log Page` 的完成项。

## 参考资料 {#_1}

- [NVM Express Base Specification 2.3：队列模型、命令与完成项格式、管理命令（§3.1.4、§3.3、§4.1、§4.2、§5）](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-Revision-2.3-2025.08.01-Ratified.pdf)
- [NVMe over PCIe Transport 1.2：门铃寄存器与命令处理（§3.1.2、§3.4.1）](https://nvmexpress.org/wp-content/uploads/NVM-Express-PCI-Express-Transport-Specification-Revision-1.2-2025.03.11-Ratified.pdf)
- [NVM Command Set Specification 1.2：Read 命令（§3.3.4）](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-Revision-1.2-2025.08.01-Ratified.pdf)
- [SPDK v25.09：Admin 与 NVM 命令的操作码](https://github.com/spdk/spdk/blob/v25.09/include/spdk/nvme_spec.h#L1678-L1727)
- [SPDK v25.09：Admin 队列的寄存器配置](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie.c#L1005-L1032)
- [SPDK v25.09：管理队列对的构造](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L261-L295)
- [SPDK v25.09：Phase Tag 的初始值和第一圈的预期值](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L39-L59)
- [SPDK v25.09：I/O 队列创建命令与完成回调](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L362-L593)
- [SPDK v25.09：Get Log Page 命令的构造和提交](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr_cmd.c#L518-L585)
- [SPDK v25.09：日志缓冲区的分配、拷贝与回调](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme.c#L325-L390)
- [SPDK v25.09：完成项检查、请求匹配和 SQ 头指针更新](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L865-L980)
- [SPDK v25.09：异步事件请求的处理与重新提交](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr.c#L3379-L3445)
- [SPDK v25.09：Admin CQ 轮询与事件分发](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr.c#L4581-L4625)
