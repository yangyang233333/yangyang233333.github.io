---
title: "NVIDIA/libnvme 源码阅读：一次 4 KiB 读写如何到达 SSD"
date: 2026-12-17T09:42:00+08:00
tags: ["NVMe", "Linux", "DMA", "PCIe", "源码阅读"]
description: "从一次 4 KiB 读写追到 Linux NVMe 驱动，分析 libnvme 的参数单位、命令封装、DMA 方向和完成语义。"
---

跟踪一次 4 KiB 读写，看 libnvme 怎样组装命令，Linux 怎样提交并等到完成。

假设 SSD 的逻辑块大小是 512 B，要从第 2048 号逻辑块开始读 8 块。照着 `tree.h` 的注释写出 `nvme_ns_read(ns, buf, 2048, 8)`，结果是 `-1`，`errno` 为 `EINVAL`。libnvme 根本没把这条读命令发给内核。

换成 `nvme_ns_read(ns, buf, 1048576, 4096)`，成功时返回的又是 `0`。这次到底读了多少？

## 1. 两套读写接口

分析的版本是 NVIDIA/libnvme 的 `develop` 分支，提交 `185ece4`。内核部分以 Linux v6.12 和本地 PCIe SSD 为例，读写的是整个 namespace 对应的块设备，不经过文件系统。这里的 namespace 是 SSD 提供给主机的一段按逻辑块寻址的存储空间。数据放在普通主机内存里，不带额外的元数据。

### 1.1 字节偏移与逻辑块数

这个版本的 `tree.h` 把 `offset` 写成 LBA 偏移，把 `count` 和成功返回值写成扇区数。**实现却把两个入参都当作字节数，返回的是命令状态。**

`nvme_ns_read()` 和 `nvme_ns_write()` 都从 namespace 对象里取出设备文件描述符和命名空间编号（NSID），把 `buf` 和 `count` 分别填入 `data` 和 `data_len`，再调用 `nvme_bytes_to_lba()`。

块大小从哪里来？初始化 namespace 时，`nvme_ns_init()` 发出 Identify Namespace 命令，找到当前使用的 LBA 格式，取出数据大小的指数 `lba_shift`。本例中它是 9，一个逻辑块占 `2^9 = 512` 字节。

`nvme_bytes_to_lba()` 要求 `count` 非零，且 `offset` 和 `count` 都是逻辑块大小的整数倍。开头的 `8` 被当作 8 字节，过不了对齐检查。正确的参数换算如下：

- 起始逻辑块地址 `SLBA = 1048576 / 512 = 2048`。
- 命令里的块数从零计，`NLB = 4096 / 512 - 1 = 7`，表示传输 8 个块。

如果直接调用下一层的 `nvme_read()` 或 `nvme_write()`，就要自己填 `struct nvme_io_args`。同一次读写应填 `slba = 2048`、`nlb = 7`、`data_len = 4096`。前两个字段描述设备上的范围，最后一个描述主机缓冲区参与传输的字节数。即使分配了 1 MiB 的缓冲区，这里的 `data_len` 仍是 4096。

### 1.2 系统调用前的命令

`nvme_read()` 和 `nvme_write()` 是两个内联函数，都调用 `nvme_io()`，区别是读传入操作码 `0x02`，写传入 `0x01`。`nvme_io()` 把 64 位的 `slba` 拆到命令的第 10、11 个双字（CDW10、CDW11），低位在前。CDW12 的低 16 位放 `nlb`，高 16 位放 `control`。

把这份源码编成静态库，在测试程序里构造 NSID 为 1 的 namespace，用链接选项 `-Wl,--wrap=ioctl` 截获命令，让拦截函数模拟内核返回。固定偏移为 1 MiB，长度为 4 KiB，得到下面三组字段。表中 CDW 都是十六进制，CDW11 都为 0。

| 操作 | 逻辑块大小 | 操作码 | CDW10 | CDW12 | data_len |
| --- | --- | --- | --- | --- | --- |
| 读 | 512 B | 0x02 | 0x800 | 0x7 | 4096 |
| 写 | 512 B | 0x01 | 0x800 | 0x7 | 4096 |
| 读 | 4 KiB | 0x02 | 0x100 | 0x0 | 4096 |

第三行只有一个逻辑块，所以 `NLB` 恰好为 0。对照组传入 `(2048, 8)`，拦截函数一次也没被调用。**实验只验证用户态组装的命令和返回值，没有向 SSD 发读写请求。** 内核部分按源码分析。

## 2. 从 ioctl 到块层

`nvme_io()` 构造的是给 Linux 看的 `struct nvme_passthru_cmd`，其中 `addr` 仍是进程的虚拟地址。`nvme_submit_io_passthru()` 选定 `NVME_IOCTL_IO_CMD`，再由 `nvme_submit_passthru()` 调用 `ioctl()`。到这里，libnvme 既没有操作硬件队列，也没有把缓冲区地址交给 SSD。

下图以队列位于主机内存的情形为例。Linux 驱动把命令写进提交队列（SQ），控制器把完成项（CQE）写回完成队列（CQ）。两者都与传输 4 KiB 数据的缓冲区分开。

![libnvme 经 ioctl 提交命令，Linux 写入提交队列，SSD 按读写方向传输数据并写回完成项，内核返回状态](io-sequence.png)

### 2.1 命令透传与权限检查

在单路径 namespace 块设备上，内核的 `nvme_ioctl()` 把请求交给 `nvme_ns_ioctl()`。按 ioctl 编号分派后，走的是 `nvme_user_cmd()`，不是名字很像的 `nvme_submit_io()`。后者对应另一套接口 `NVME_IOCTL_SUBMIT_IO`，会根据块数计算数据长度。这里的透传接口直接采用调用方传入的 `data_len`，所以手填 `nlb` 时要自己核对长度。

`nvme_user_cmd()` 先拷贝命令结构，检查 NSID、标志位和权限，再把命令交给 `nvme_submit_user_cmd()`。这次 `copy_from_user()` 拷贝的是描述命令的字段，并没有顺手拷走那 4 KiB 数据。

读能成功、写却返回 `-1` 且 `errno` 为 `EACCES` 时，先看文件描述符。这个版本的 `nvme_ns_get_fd()` 在需要时调用 `nvme_open()`，底层 `__nvme_open()` 用的是 `O_RDONLY`。

在 Linux v6.12 中，只读描述符上的写命令过不了 `nvme_cmd_allowed()` 的非特权检查。如果调用者没有 `CAP_SYS_ADMIN`，内核在分配请求之前就会拒绝这条命令。即便使用可写描述符，非特权透传仍要通过命令支持情况和副作用检查。

### 2.2 请求与用户页

`nvme_alloc_user_request()` 从 Linux 多队列块层（blk-mq）分配一个 `request`。`nvme_req_op()` 根据操作码区分方向：Read 对应 `REQ_OP_DRV_IN`，Write 对应 `REQ_OP_DRV_OUT`。`nvme_init_request()` 把已经组装好的 NVMe 命令复制到请求里。

透传和普通块读写的区别，可以在驱动稍后调用的 `nvme_setup_cmd()` 里看到。普通块读写要调用 `nvme_setup_rw()`，根据块请求生成命令。透传请求已经带着命令，驱动保留它的逻辑块范围，补上命令标识符（CID）。**透传省去了重新生成读写命令的步骤，提交和完成仍然经过 blk-mq。**

数据缓冲区由 `nvme_map_user_request()` 交给块层。`blk_rq_map_user_iov()` 根据队列的 DMA 对齐要求等条件选择路径：

- 能直接映射时，`bio_map_user_iov()` 取得用户缓冲区对应的内存页，用 `bio` 描述这批页，并把它挂到请求上。
- 需要中转时，`bio_copy_user_iov()` 准备临时页。写请求先把用户数据拷进去；读请求在完成后再把数据拷回用户缓冲区。

开头检查的是 SSD 上的偏移和长度。即使两者都对齐，缓冲区的起始地址也可能不满足 DMA 对齐要求，不能光凭 `ioctl` 透传就断定数据零拷贝。

## 3. PCIe 提交与数据传输

`nvme_execute_rq()` 调用 `blk_execute_rq()`，后者给请求装上完成回调 `blk_end_sync_rq()`，插入队列，运行硬件队列，再等待请求完成。以单请求分派为例，PCIe 驱动的入口是 `nvme_queue_rq()`。

### 3.1 从虚拟地址到 PRP

`nvme_prep_rq()` 调用 `nvme_map_data()`，把请求里的内存段映射成设备可用的 DMA 地址。假设这 4 KiB 数据落在一个物理段里，按 4 KiB 控制器页对齐，驱动走 `nvme_setup_prp_simple()`，把 `dma_map_bvec()` 返回的地址填入 `PRP1`，`PRP2` 置零。

这里有两个不同的粒度。命令的 `NLB = 7` 告诉 SSD 要读 8 个 512 B 逻辑块。数据指针 PRP 描述的是主机内存页，这 8 个块可以只用一个 PRP。若数据跨页，驱动还可以用第二个页地址、PRP 列表或散布聚集列表（SGL）描述缓冲区。

### 3.2 提交队列与 DMA 方向

`nvme_sq_copy_cmd()` 把命令复制到 SQ 尾部并推进队尾。`nvme_write_sq_db()` 负责把新队尾通知控制器。驱动可以合并通知，启用 Doorbell Buffer 时也不一定每次都写 MMIO 寄存器。

控制器取走的提交项里有数据指针，4 KiB 数据本身不在提交项里。以控制器发起的 PCIe 访问为准，读写方向刚好和应用的叫法相反：

- **应用读 SSD**：控制器把读出的数据 DMA 写到主机内存，方向是 `DMA_FROM_DEVICE`。
- **应用写 SSD**：控制器通过 DMA 读主机内存，取走待写入的数据，方向是 `DMA_TO_DEVICE`。

控制器取走 SQ 里的写命令时，未必已经取完它指向的数据。即使另一个线程知道 SQ 已经腾出空位，也不能据此改写这块缓冲区。

## 4. 从完成队列回到调用线程

### 4.1 完成项与请求匹配

控制器写回 CQE 后，在中断路径上，`nvme_irq()` 调用 `nvme_poll_cq()` 扫描完成队列。函数名里有 `poll`，执行它的却是内核中断处理程序，应用线程仍在等 `ioctl()` 返回。

`nvme_cqe_pending()` 先比较 CQ 头部条目的 phase 位和驱动期望的值。两者相等，驱动执行 `dma_rmb()`，确保随后才读取完成项的其余字段。队头绕回起点时，驱动翻转期望的 phase，区分新一轮的完成项和旧内容。

两个线程各发一条同步读，后提交的先完成，驱动该唤醒谁？`nvme_handle_cqe()` 把当前队列的标签表和 CQE 中的 CID 交给 `nvme_find_rq()`。在这个内核版本里，CID 的低 12 位是请求标签（tag），用来查表；高 4 位是代次，用来核对标签复用后，完成项是否还对应这一轮请求。

`nvme_try_complete_req()` 把 CQE 的状态字段右移一位，去掉 phase，再把状态和命令结果记到请求里。驱动每消费一批完成项，就用 CQ head 门铃通知控制器哪些位置可以再用。这个门铃回收的是队列空间，应用线程等的是自己那条请求的完成回调。

### 4.2 缓冲区与返回值

以单请求成功完成为例，`nvme_pci_complete_rq()` 先解除 DMA 映射，再经 `nvme_complete_rq()` 结束块请求。`blk_end_sync_rq()` 唤醒等待者。随后 `nvme_submit_user_cmd()` 调用 `blk_rq_unmap_user()`，释放用户页引用，或者把中转页里的读数据拷回去，最后释放请求。

这解释了为什么读到 CQE 和应用能读 `buf` 之间还有一段距离。对这里的同步接口，**读成功返回后才能消费数据，写成功返回后就能复用源缓冲区**。调用还没结束时，其他线程也要遵守这个约束。

拦截实验中，模拟 `ioctl()` 返回 `0`，`nvme_ns_read()` 也返回 `0`。如果在真实设备上按开头修正后的参数读取，返回 `0` 就表示 4096 字节的读命令成功完成。检查返回值时要分三种情况：

| 返回值 | 含义 |
| --- | --- |
| `0` | 命令成功，不是读到文件尾 |
| 正数 | NVMe 完成状态，不能当成已传输的字节数 |
| `-1` | 库参数检查或系统调用失败，查看 `errno` |

底层接口还可以提供 `args.result`。`nvme_submit_passthru()` 在 `ioctl()` 返回非负值时把完成项的 DW0 写到这里。DW0 是命令相关的结果字段，和函数返回的状态分开传递。

### 4.3 写完成与持久化

如果写成功后马上复用 `buf`，SSD 不再需要原来的数据源。但假如设备启用了易失性写缓存，普通 Write 可以在数据仍处于缓存时完成。掉电后能否保留这笔数据，要看写命令和刷新策略。

`nvme_ns_write()` 把 `control` 设成 0，没有设置 FUA。若要求这笔写在成功完成前进入非易失介质，可以用 `nvme_write()` 设置 `control = NVME_IO_FUA`。在同一组拦截实验里，CDW12 从 `0x00000007` 变成 `0x40000007`，第 30 位变了，低 16 位的块数没变。FUA 不替其他命令规定先后顺序。

多个线程并发写同一个 namespace 时，如果要求整批写都持久化，先等每条写都成功返回，再调用 `nvme_ns_flush()` 并检查结果。Flush 保证覆盖提交它之前控制器已经完成的写。只等最后提交的那条写返回就发 Flush，可能漏掉先提交、后完成的写。

## 参考资料

- [NVIDIA/libnvme：tree.h 的读写接口注释](https://github.com/NVIDIA/libnvme/blob/185ece49499582e2ab51bbed72697520bd3421a6/src/nvme/tree.h#L661-L681)
- [tree.c：字节换算、读写封装与 LBA 格式](https://github.com/NVIDIA/libnvme/blob/185ece49499582e2ab51bbed72697520bd3421a6/src/nvme/tree.c#L1657-L2004)
- [linux.c：设备打开方式](https://github.com/NVIDIA/libnvme/blob/185ece49499582e2ab51bbed72697520bd3421a6/src/nvme/linux.c#L43-L75)
- [ioctl.h：Flush、Read 和 Write 入口](https://github.com/NVIDIA/libnvme/blob/185ece49499582e2ab51bbed72697520bd3421a6/src/nvme/ioctl.h#L3547-L3599)
- [ioctl.c：命令组装与透传](https://github.com/NVIDIA/libnvme/blob/185ece49499582e2ab51bbed72697520bd3421a6/src/nvme/ioctl.c#L1698-L1749)
- [Linux v6.12：NVMe ioctl 分派、权限与用户请求](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/ioctl.c#L18-L333)
- [blk-map.c：用户页映射和拷贝](https://github.com/torvalds/linux/blob/v6.12/block/blk-map.c#L594-L746)
- [blk-mq.c：同步等待与完成回调](https://github.com/torvalds/linux/blob/v6.12/block/blk-mq.c#L1344-L1406)
- [core.c：透传请求和普通块请求的区别](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/core.c#L1052-L1124)
- [pci.c：DMA、队列门铃与完成处理](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/pci.c#L468-L1091)
- [nvme.h：CID 编码、请求匹配与状态提取](https://github.com/torvalds/linux/blob/v6.12/drivers/nvme/host/nvme.h#L575-L730)
- [NVM Express NVM Command Set 1.0c：Read 和 Write 的 CDW12](https://nvmexpress.org/wp-content/uploads/NVM-Express-NVM-Command-Set-Specification-1.0c-2022.10.03-Ratified.pdf#page=34)
- [NVM Express Base 2.0c：第 7.1 节 Flush](https://nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-2.0c-2022.10.04-Ratified.pdf#page=346)
