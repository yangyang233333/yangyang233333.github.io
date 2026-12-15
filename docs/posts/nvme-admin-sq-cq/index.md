---
title: "NVMe 协议之 Admin SQ/CQ"
date: 2026-12-15
tags: ["NVMe", "SPDK", "PCIe"]
description: "从创建 I/O 队列到读取 512 B 数据，看 SPDK 怎样用 Admin SQ 提交管理命令、从 Admin CQ 收取完成项。"
---

以 SPDK 为例，看看 NVMe 管理队列怎么初始化，又怎样用它创建 I/O 队列、接收设备通知。

抓到一条 NVMe 命令，操作码是 `0x02`。能断定它在读盘吗？

还得看它来自哪条提交队列。在 Admin SQ 里，`0x02` 是 `Get Log Page`，可以用来查 SSD 的健康日志。在使用 NVM 命令集的 I/O SQ 里，`0x02` 才是 `Read`。

## 1. 管理队列与 I/O 队列

这里讨论 SPDK v25.09 驱动本地 PCIe SSD、队列放在主机内存里的情况。主机把命令写进提交队列（Submission Queue，SQ），控制器执行后，把完成项写进对应的完成队列（Completion Queue，CQ）。

每个控制器只有一对管理队列，Admin SQ 和 Admin CQ 的队列编号（QID）都是 `0`。SPDK 用 `ctrlr->adminq` 表示这一对队列。普通读写用的是另外创建的 I/O 队列，编号从 `1` 开始。

| 操作 | 提交命令 | 收取完成项 |
| --- | --- | --- |
| 用 Identify 查询逻辑块大小 | Admin SQ | Admin CQ |
| 创建 I/O CQ 1 | Admin SQ | Admin CQ |
| 创建 I/O SQ 1，关联 CQ 1 | Admin SQ | Admin CQ |
| 通过 SQ 1 读一个逻辑块 | I/O SQ 1 | I/O CQ 1 |

两类队列都是环形队列。主机往 SQ 写入 64 B 的命令，再把新的队尾位置写进门铃寄存器，通知控制器来取。控制器执行完命令，通过 DMA 直接往主机内存里的 CQ 写入 16 B 的完成项（CQE）。

环形队列会反复使用同一个槽位。SPDK 怎么知道眼前这条 CQE 是新的，还是上一圈留下的？

每条 CQE 里有一位叫 Phase Tag。初始化时，SPDK 把所有槽位的这一位清零。第一圈，控制器每写一条 CQE 就把它的 Phase Tag 置为 `1`，SPDK 在队头看到 `1` 就知道有新结果。第二圈反过来，控制器写 `0`，SPDK 等 `0`。每处理完一批 CQE，SPDK 就通过 CQ 头门铃告诉控制器哪些槽位可以重用。

## 2. 第一对队列的建立

创建 I/O 队列要发管理命令。那主机还没有 Admin SQ 时，怎么发出第一条命令？

在控制器启用前，SPDK 先为 Admin SQ 和 Admin CQ 分配内存，再通过 PCIe 直接写控制器的三个寄存器：

- `ASQ`：Admin SQ 的 DMA 起始地址，控制器从这里取管理命令。
- `ACQ`：Admin CQ 的 DMA 起始地址，控制器往这里写完成项。
- `AQA`：两个队列各有多少个槽位。两个字段都从零开始编码，256 个槽位就填 255。

接着，SPDK 把 `CC.EN` 设为 `1`，启用控制器。等控制器把 `CSTS.RDY` 置为 `1`，主机就可以用 Admin SQ 提交 `Identify` 等管理命令了。

## 3. 从建队列到读 512 B

假设一个工作线程调用 `spdk_nvme_ctrlr_alloc_io_qpair()`，分到的队列编号是 `1`。SPDK 已经为这对队列分配好内存，但控制器还不知道去哪里取命令、往哪里写完成项。

![SPDK 通过 Admin SQ 先创建 CQ 1，再创建 SQ 1，两条命令都在 Admin CQ 完成。随后的读命令走 I/O SQ 1，在 I/O CQ 1 完成。](queue-sequence.png)

**先建 CQ。** SPDK 往 Admin SQ 提交 `Create I/O Completion Queue`，在命令里填入队列编号、大小和 CQ 的 DMA 地址。控制器把创建结果写回 **Admin CQ**。此时新建的 I/O CQ 1 里还没有完成项。

**再建 SQ。** SPDK 在上一条命令的完成回调里确认创建成功，才提交 `Create I/O Submission Queue`。除了 SQ 自己的编号、地址和大小，这条命令还要填 `CQID = 1`。控制器要求这个编号指向一条已经存在的 I/O CQ，所以要先建 CQ。

**`CQID` 指定的是将来 I/O 命令的完成队列。** 创建 SQ 的命令本身走 Admin SQ，结果仍写回 Admin CQ。

假设要读的存储空间（Namespace）按 512 B 划分逻辑块。队列建好后，线程通过 I/O SQ 1 提交一条 `Read`，读一个块。成功时，控制器把 512 B 数据写入读缓冲区，再把 16 B 的完成项写进 I/O CQ 1。整个读请求不经过管理队列。

## 4. 运行期间的 Admin CQ 轮询

读写已经跑起来了，为什么还要轮询 Admin CQ？以温度告警为例，SPDK 可以预先在 Admin SQ 上提交异步事件请求（Asynchronous Event Request，AER）。没有事件时，这条命令可以一直挂着。

如果启用了相应通知，SSD 温度越过设定阈值时，控制器就可以完成一条 AER，把事件信息写入 Admin CQ。SPDK 处理这条完成项后，正常情况下会再提交一条 AER，继续等下一个事件。

直接使用 SPDK NVMe 驱动的轮询模式时，要分清两个接口：

- `spdk_nvme_qpair_process_completions(qpair, 0)`：工作线程轮询自己已经连好的 I/O 队列，处理读写完成项。
- `spdk_nvme_ctrlr_process_admin_completions(ctrlr)`：处理同一控制器上各线程共享的 Admin CQ。SPDK 在这里持有控制器锁，轮询 `ctrlr->adminq`，再分发异步事件。

如果读写回调一直正常，查询 SMART 日志的回调却迟迟不来，先检查有没有线程在定期处理 Admin CQ。把 I/O CQ 轮询得再勤，也收不到那条 `Get Log Page` 的完成项。

## 参考资料

- [NVM Express Base Specification 2.3：管理队列寄存器、异步事件与 I/O 队列创建（§3.1.4、§3.3.1、§5.2.2、§5.3）](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-Revision-2.3-2025.08.01-Ratified.pdf)
- [NVM Command Set Specification 1.2：Read 命令（§3.3.4）](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-Revision-1.2-2025.08.01-Ratified.pdf)
- [SPDK v25.09：Admin 与 NVM 命令的操作码](https://github.com/spdk/spdk/blob/v25.09/include/spdk/nvme_spec.h#L1678-L1727)
- [SPDK v25.09：Admin 队列的寄存器配置](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie.c#L1005-L1032)
- [SPDK v25.09：Phase Tag 的初始值和第一圈的预期值](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L39-L59)
- [SPDK v25.09：I/O 队列创建命令与完成回调](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_pcie_common.c#L362-L593)
- [SPDK v25.09：异步事件请求的处理与重新提交](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr.c#L3379-L3445)
- [SPDK v25.09：Admin CQ 轮询与事件分发](https://github.com/spdk/spdk/blob/v25.09/lib/nvme/nvme_ctrlr.c#L4581-L4625)
