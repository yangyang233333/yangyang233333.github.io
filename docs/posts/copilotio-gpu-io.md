---
title: "[OSDI 26] CoPilotIO：GPU 按需发起 I/O，CPU 轮询完成队列"
date: 2026-12-17
tags: ["CoPilotIO", "GPU", "NVMe", "CUDA", "PCIe"]
description: "CoPilotIO 让 GPU 按需读写 SSD，默认由 CPU 轮询完成队列，减少对 GPU 计算的干扰。"
---

CoPilotIO 让 GPU 按需读写 SSD，默认由 CPU 轮询完成队列，减少对 GPU 计算的干扰。

## 1. 背景

### 1.1 GPU 架构

在 NVIDIA GPU 上，一个线程块分配到一个流式多处理器（SM）上执行，每 32 个线程组成一个 warp。以 A100 为例，108 个 SM 共享 L2 缓存和显存，每个 SM 最多能驻留 64 个 warp。

一个 warp 挂起时，调度器可以选另一个就绪的 warp 执行。但如果这个 warp 在循环读一个标志位，即使每次读到的值都没变，它也有指令可执行，仍会参与调度。

GPU 线程还能通过 PCIe 直接读写主机内存，不必显式调用 `cudaMemcpy`。反过来，CPU 可以借助 GDRCopy 把显存映射到用户空间。

### 1.2 GPU I/O 引擎

SSD 能把数据直接写进显存，不等于 GPU 能自己决定何时读哪一块数据。

论文测试的 NVIDIA GPUDirect Storage（GDS）支持 SSD 和显存之间的点对点 DMA，数据不必经主机内存中转。但请求由 CPU 提交，GPU 内核不能在执行途中直接向 SSD 发起读取。即使用异步接口，CPU 仍要承担系统调用、缓冲区注册和 DMA 映射等开销。

BaM 把 NVMe 提交队列（SQ）、完成队列（CQ）和数据缓冲区都放在显存中。GPU 线程把命令填入 SQ，写门铃寄存器通知 SSD 取命令，随后轮询 CQ。基于 BaM 的 GeminiFS 和 GoFS 也让 GPU 能按需访问文件。

AGILE 把轮询 CQ 的工作交给专用 SM，应用可以继续计算，但仍需反复检查软件标志才能知道请求是否完成。另一种设计 CAM 让 GPU 把请求元数据写到主机内存，再由 CPU 提交 NVMe 命令。

## 2. 设计动机

以混合专家模型（MoE）推理为例。假设一个 warp 要预取下一个专家的权重，手头还有一段不依赖这次读取的计算。用 BaM 时，它一提交读请求就开始轮询 CQ。即使当前计算需要的数据已经齐备，也得等轮询循环退出才能继续。

作者把轮询造成的停顿分成三类：

- **同一 warp 内。** 轮询挡住了后面的独立指令，预取和计算只能串行执行。
- **同一 SM 的不同 warp 之间。** 轮询的 warp 反复获得发射指令的机会，挤占了计算 warp 的执行时间。在作者的对照实验中，计算 warp 与 BaM 轮询 warp 一起运行，耗时最多达到单独运行时的 1.71 倍。
- **不同 SM 之间。** 应用和轮询代码都访问显存。应用占用的显存带宽越多，轮询代码就越晚发现完成项，这次受影响的是 I/O 吞吐。

把轮询交给 CPU，吞吐能跟上吗？作者先在单盘上比较了两条 CPU 路径。同样用 16 个线程，GDS 在测试的请求大小下都没跑满这块 SSD；换成类似 SPDK 的用户态队列管理后，请求大于 16 KB 时就能跑满。小请求仍是难点：传输同样多的数据，CPU 每秒要处理更多完成项。

另一组实验仍让 GPU 轮询，只改变队列的位置。把 SQ 和 CQ 从显存移到锁页主机内存后，吞吐变化很小。轮询时，GPU 只需跨 PCIe 检查命令编号、状态等少量字段。这部分流量远小于 DMA 搬运数据产生的流量。

## 3. CoPilotIO 设计

### 3.1 设计目标与原则

CoPilotIO 要保留 GPU 直接提交小请求的能力，减少三类轮询停顿。CPU 能及时处理完成项时，尽量把 SM 留给计算；CPU 跟不上时，再让 GPU 分担轮询，维持 I/O 带宽。

### 3.2 整体架构

按论文的设计，GPU 端的 `CoPilot-GPUIOLib` 负责提交请求。CPU 端的 `CoPilot-CPUIOLib` 在用户态管理 NVMe 队列，默认由 `CPUAgent` 轮询。GPU 内核启动时也会初始化 `GPUAgent`，但它起初不参与轮询。

一次读请求涉及四种数据结构，只有显存里的数据缓冲区接收从 SSD 读出的内容：

| 结构 | 位置 | 谁写，谁读 |
| --- | --- | --- |
| SQ | 显存 | GPU 提交命令，SSD 取命令 |
| 数据缓冲区 | 显存 | SSD 通过 DMA 写入，应用读取 |
| CQ | 主机内存 | SSD 写完成项，轮询方读取 |
| 屏障表 | 主机内存 | GPU 登记请求，轮询方查找通知对象 |

**公开代码走的是另一条通知路径。** 作者在 OSDI 2026 配套仓库的 `5ac629b` 版本里提供了随机读基准。开启 `--copilot --async` 后，GPU 仍直接提交 NVMe 命令，CPU 仍轮询 CQ，但 GPU 拿到的是命令编号，等的是显存里的标志位。

### 3.3 分开放置 SQ 和 CQ

论文把 SQ 留在显存里，GPU 可以就地填写命令。CQ 放在主机内存里，CPU 能在本地轮询。即使换成 GPU 轮询，它也通过 PCIe 零拷贝读取主机内存中的 CQ，不再反复访问显存中的队列。

这个改动减少了不同 SM 之间的显存争用。但如果发请求的 warp 还得自己盯着 CQ，它依然无法执行后面的计算，也仍会跟同一 SM 上的其他 warp 争用执行机会。

**库支持分开放，读带宽基准却把两个队列都放在主机内存。** `QueuePair` 的构造函数分别接收 `sq_placement` 和 `cq_placement`。但 `copilotio_read_bw.cu` 的 `main()` 在解析完命令行之后，又执行了这段代码：

```cpp
if (cfg.copilot) {
    cfg.qps = 16;
    cfg.sq_on_cpu = true;
    cfg.cq_on_cpu = true;
}
```

也就是说，只要打开 `--copilot`，程序就会请求 16 个队列对（QP），即使传了别的 `--qps` 值也会被覆盖。队列在主机内存里，为什么 GPU 还能提交命令？

`QueuePair` 先检查控制器是否要求队列占用物理连续的内存。如果有这个要求，而且一个控制器内存页放不下整条队列，就走 `createDmaHugepage()`；其余主机队列走 `createDmaPinned()`。两条路径都用 `nvm_dma_map_host()` 把这块内存映射给 SSD，再用 `cudaHostGetDevicePointer()` 取得 GPU 能访问的地址。

GPU 由此可以直接写主机内存里的 SQ，再写映射到 GPU 地址空间的门铃寄存器。CPU 不必代交命令。读出的数据仍按命令里的地址写到显存，主机内存只承载队列，不中转读出的数据。

### 3.4 异步 I/O 架构

**论文中的屏障路径。** 应用 warp 调用 `async_read`。GPU 端为这次请求创建一个硬件屏障 `cuda::barrier`，分配 NVMe 命令编号 `cid`，把二者的对应关系登记到屏障表，再将命令提交到 SQ，向应用返回屏障句柄。写请求使用 `async_write`。

**推迟等待。** 发起预取的 warp 拿到句柄后，先执行与本次读取无关的计算。直到第一条依赖新权重的操作之前，它才等待屏障。如果数据还没到，硬件会挂起等待的 warp，让调度器选择其他就绪的 warp。这样，应用不必在循环里检查完成标志。

**通知完成。** SSD 把数据写入显存，在主机内存的 CQ 中写入完成项。`CPUAgent` 从完成项取出 `cid`，用它查到这次请求的 `cuda::barrier`。CPU 端触发该屏障，正在等待的 warp 就能恢复执行。

论文没有展开 CPU 端通过什么指令或接口触发 GPU 屏障。用 GDRCopy 向显存写完成标志，是作者为不支持硬件屏障的平台给出的替代方案。

**无锁查表。** CPU 端预先在主机内存中分配屏障表，每个 warp 独享自己的表，多个 warp 插入记录时不必争抢同一把锁。GPU 用零拷贝写入表项，CPU 直接用 `cid` 作下标。每个在途请求在对应的表里独占一个编号。

**回收编号。** CPU 触发屏障后，就把 `cid` 标为可复用。如果完成项报告 NVMe 错误，CPU 会在表中设置错误标志，仍然触发屏障并回收编号。**屏障通知表示请求结束，不保证读取成功。** warp 醒来后还要检查错误标志，再决定使用数据、重试或把错误返回给应用。论文没有说明编号复用时如何保留上一笔请求尚未被读取的错误标志。

**屏障表占用。** `cid` 是 16 位字段。作者按实际队列深度估算所需的表项总数：每个表项 8 字节，队列深度 1,024，每块盘 128 个队列对，4 块盘合计 `8 × 1,024 × 128 × 4` 字节，即 4 MiB。论文没有给出各个 warp 的私有表与队列对之间的映射关系。

**公开实现：先提交一批，再逐个等通知。** 在 `copilot_async_read_kernel()` 里，每个 GPU 线程用 `tid % n_qps` 选定队列对。第一个循环连续调用 `submit_read()`，把返回的命令编号存入 `cids`；第二个循环才按提交顺序调用四参数版 `poll_copilot()`。每个线程一批最多提交 32 笔，最后一批按剩余请求数截短。

**命令编号和 SQ 槽位分开分配。** `submit_read()` 进入 `submit_io_no_second()`，先调用 `get_cid()`。它从这条 SQ 的计数器取低 16 位作为候选编号，再用原子操作尝试占用该编号。若编号还在用，就换下一个。随后，线程用页缓存下标查出目标显存页的 DMA 地址，填入命令的 PRP 字段，再写入起始逻辑块地址和块数。

`sq_enqueue()` 另取一张票 `ticket`。低位决定要写哪个环形槽位，高位表示这是第几轮使用它。线程等到槽位的轮次匹配，才拷入 64 字节命令，并设置该槽位的 `tail_mark`。

多个线程可能先写完后面的槽。假设队尾正指向第 5 槽，第 6 槽已经写好，第 5 槽还空着。拿到 `tail_lock` 的线程调用 `move_tail()` 时不能跳过第 5 槽。等第 5 槽也就绪、队列还有空间时，一次门铃写就能把两条命令一起交给 SSD。

**CPU 如何认出新的完成项？** `CoPilotAgent::start()` 把一段连续的队列对分给一个 CPU 线程。线程在 `copilot_poll_thread()` 里轮流检查各条 CQ，每轮每条队列最多处理一项。下面的 `ci.head` 是这个线程在该 CQ 上的扫描进度：

```cpp
uint32_t pos = ci.head & ci.qs_minus_1;
bool expected_phase = (~(ci.head >> ci.qs_log2)) & 1;

uint32_t dword3 = ci.cq[pos].dword[3];
bool phase = (dword3 >> 16) & 1;

if (phase != expected_phase)
    continue;

uint16_t cid = dword3 & 0xffff;
```

以深度 1,024 的 CQ 为例，`head` 为 0 和 1,024 时读的都是第 0 槽，但第一次期待的 phase 是 1，第二次是 0。即使上一轮的内容还在，CPU 也不会把旧的完成项再处理一次。只有 phase 匹配，才从同一个 32 位字的低 16 位取出 `cid`。

**为什么还要两张表？** 异步基准为每个队列对分配两张显存表。`CoPilotNotify` 和 `CoPilotCQTable` 都先用 `cudaMalloc()` 分配显存，再通过 GDRCopy 固定并映射到 CPU 地址空间。两张表回答的是不同的问题。

| 索引 | CPU 写入的内容 | GPU 要回答的问题 |
| --- | --- | --- |
| `notify[cid]` | 完成标志、CQ 位置和扫描进度 | 我提交的那一笔完成了吗？ |
| `cq_table` 的第 `pos` 槽 | 命令编号、SSD 报告的 SQ 头和就绪标志 | 从 CQ 头开始，能连续回收多少项？ |

假设同一线程依次提交了编号 17 和 42，SSD 先完成 42，把完成项写在 CQ 第 0 槽，随后才把 17 写在第 1 槽。CPU 依次设置 `notify[42]` 和 `notify[17]`，同时按槽位顺序登记两项。GPU 线程虽然先等 17，但不会把第 0 槽误认成 17 的结果。

CPU 先写 `notify[cid]`，执行 `sfence`，再把 `cid` 和 SQ 头写到 `cq_table`，执行 `sfence` 后才设置该槽的 `ready`。因此，**看到某笔请求的通知，不代表回收这条 CQ 所需的信息也已就绪**。

**GPU 如何回收？** `poll_copilot()` 循环检查 `notify[cid].ready`。在支持的 GPU 上，等待循环用 `__nanosleep()` 退避，参数从 8 开始逐次翻倍，最大为 256。看到通知后，它清掉标志，调用 `drain_copilot_cq()`，最后用 `put_cid()` 释放自己的命令编号。

`drain_copilot_cq()` 用 `atomicCAS` 尝试取得这条队列的 `drain_lock`。没拿到就直接返回。拿到锁的线程从 `gpu_head` 开始，只处理连续就绪的槽，遇到第一个空缺就停。若例子里的两槽都已就绪，等 17 的线程就能顺便回收 42 对应的 CQ 槽，而 `notify[42]` 仍留给下一次等待。

完成项里的 `sq_head` 表示 SSD 已经从 SQ 取命令取到了哪里。SSD 取走命令后，对应的 SQ 槽就可以用来存下一条命令，**这不代表原请求的 DMA 已经完成**。回收线程根据本批最后一项的 `sq_head` 更新这些槽位的票号，再推进 `gpu_head`，用一次 MMIO 写把新的 CQ 头通知 SSD。

如果线程看到通知时，对应的 `cq_table` 槽还没就绪，后续在同一队列上调用 `poll_copilot()` 的线程可以接着回收。这个基准没有在最后一笔请求后再单独调用一次 `drain_copilot_cq()`。所以不能从 `put_cid()` 已经执行，推断 CQ 头也一定推进到了这笔请求之后。

这条路径里，CPU 读取了 phase 和 `cid`，没有把 NVMe 错误状态传给上述两张表，四参数版 `poll_copilot()` 也没有返回错误码。论文中的错误标志和硬件屏障不能直接套用到这个基准上。

### 3.5 基于 CQ 的 CPU 与 GPU 自适应协同轮询

论文提出了按队列切换轮询方的算法，公开的随机读基准只统计积压量。两者都关心 **CQ 里还有多少完成项没被取走**。仍在 SSD 内部执行的请求不计入这个数。

每个队列单独维护请求计数、当前轮询模式和新请求绑定的 CQ。每收到一个请求，计数加一。累计到 `R` 个请求时，计数清零，读取待处理完成项数 `p`，按两个阈值做一次判断，其中 `T_low` 小于 `T_high`。

- 当前由 CPU 轮询，且 `p > T_high`：唤醒同一 SM 上的轮询 warp，新请求改绑到 `GPUAgent` 负责的 CQ。
- 当前由 GPU 轮询，且 `p < T_low`：新请求改绑回 `CPUAgent` 负责的 CQ。`GPUAgent` 处理完原队列里剩余的完成项后可以休眠。
- 其他情况保持原绑定，包括 `p` 恰好等于任一阈值时。

**切换的是后续请求的去向。** 两组 CQ 始终都在主机内存中。启用 `GPUAgent` 时，`CPUAgent` 不会停下来，两者各读自己的队列，不会争抢同一个完成项。

每个 SM 最多用一个 warp 做这项轮询，它与应用共享 SM。`GPUAgent` 也按 `cid` 查表并通知屏障，应用仍在原来的位置等待，不用判断这次是哪一端处理了完成项。

**公开基准里的 `cq_pending`。** `CoPilotAgent::start()` 在启动时分配队列，默认每个队列对一个 CPU 线程。一个线程每处理 50 万个完成项，就从它负责的各条 CQ 的扫描位置向后检查 phase，汇总尚未处理的完成项数，打印为 `cq_pending`。这里没有按高低阈值重新绑定队列。GPU 处理的是 CPU 写入的 `cq_table`，并非接管对 NVMe CQ 的轮询。

## 4. 实验评估

### 4.1 实验环境与方法

测试平台配有两颗各 32 核的 Xeon Gold 6530、256 GB DDR5 内存和 4 块 1 TB 三星 990 Pro。作者在 A100 40 GB 和 H800 80 GB 上测试，使用 CUDA 12.4。主要对照组是同步 I/O 的 BaM 和异步 I/O 的 AGILE。GDS 不支持由 GPU 内核按需提交请求，单独比较随机读带宽。

下列结果来自论文。配套的 `microbenchmark/run.sh` 只比较 4 KB 随机读带宽。脚本给 BaM 配的是每个线程块 32 个 warp、队列深度 1,024；给 CoPilotIO 配的是每块 1 个 warp、队列深度 4,096。CoPilotIO 每线程读 10 次：`--sms 24` 时分两批提交，先 8 笔再 2 笔；其余三个测试点每批只有 1 笔。启用异步接口并不意味着每个线程始终有多笔请求在途。

### 4.2 微基准测试

#### 4.2.1 减少 I/O 停顿

**同一 warp 内。** 32 个 warp 各自交替执行随机读和不依赖读取结果的乘加运算。固定读次数，逐步增加计算量。计算与 I/O 耗时接近时，两者重叠的收益最大，CoPilotIO 相对 BaM 的加速比约为 1.8 倍。计算继续增加后，加速比开始回落。

**同一 SM 的不同 warp 之间。** 固定 4 个计算 warp，逐步增加随机读 warp。当每个线程块共有 32 个 warp 时，计算 warp 在 BaM 下的停顿比例约为 20%，在 AGILE 下约为 12%，在 CoPilotIO 下约为 4%。

**不同 SM 之间。** 当超过 24 个 SM 同时产生显存访问流量时，BaM 和 AGILE 的 I/O 带宽开始下降。到 54 个 SM 时，两者都降到了约 3 GiB/s，CoPilotIO 仍在 6.5 GiB/s 左右。

#### 4.2.2 纯 I/O 性能

即使不运行计算内核，忙于轮询的 warp 也可能拖慢其他 warp 提交下一笔 I/O。用 96 个 SM、每个 SM 32 个 warp 做 4 KB 随机读写，三种引擎的平均延迟如下：

| 引擎 | 随机读 | 随机写 |
| --- | ---: | ---: |
| BaM | 47.72 μs | 43.11 μs |
| AGILE | 38.77 μs | 34.28 μs |
| CoPilotIO | 37.75 μs | 33.14 μs |

#### 4.2.3 与 GDS 的比较

单盘随机读实验中，GDS 使用 16 个 CPU 线程。请求为 4 KiB 时，GDS 的读带宽不到 0.2 GB/s，CoPilotIO 约为 4.7 GB/s。请求增至 256 KiB 时，两者分别约为 5.0 和 6.8 GB/s。单次传输的数据越多，每个请求的内核开销占比就越小。

### 4.3 自适应轮询的效果

作者让每秒请求数（IOPS）随时间变化。累计请求数接近 4 万时，只用 CPU 轮询时的带宽一度降至约 3.5 GB/s，协同轮询组的带宽仍接近 6 GB/s。此时统计的 96 个 CQ 中，GPU 负责轮询的接近 80 个，活跃的 CPU 轮询核从最多 16 个降到约 4 个。

### 4.4 CoPilotIO 的扩展性

四盘 8 KB 随机读实验配置了 108 个 NVMe 队列对，队列深度为 1,024，每个 SM 运行 16 个 warp。CoPilotIO 用 24 个 SM 就达到了约 24 GiB/s，接近图中标出的 25 GiB/s 上限。按论文正文的描述，BaM 和 AGILE 则要用超过 72 个 SM 才能跑满带宽。

这里统计的是参与 I/O 测试的 SM，并非专门留给轮询的 SM。摘要另有“所需 SM 减少 50%”的概括，未给出对应的测试条件，不能直接用这个比例解释这组四盘数据。

### 4.5 GPU 文件系统性能

作者改动不到 20 行代码，把 GoFS 的底层 I/O 引擎从 BaM 换成 CoPilotIO。4 KB 随机读带宽从 2.986 GB/s 提高到 3.506 GB/s，提升 17.4%。AGILE 在接入 GoFS 时遇到运行错误，未纳入这组比较。

### 4.6 实际应用性能

**MoE 推理。** 作者改造了 FlashMoE 算子，把专家权重放在 SSD 上。合成负载采用 Top-2 路由，2,048 个专家共有 64 GB 权重。每个专家的上投影和下投影矩阵共 32 MB，分成 512 个 64 KB 的页，由一个 warp 的 32 个线程协同读取。

一部分 warp 执行当前专家的矩阵乘法，另一部分预取下一个专家的权重。预热 32 次后，作者取 32 次前向计算的平均延迟，CoPilotIO 相对 BaM 的加速比最高为 **1.44 倍**。

**DLRM 推荐模型推理。** 测试使用 Criteo 1TB Click Logs 数据集，批大小为 2,048，软件缓存为 2 GB。嵌入向量从 SSD 读取，稠密矩阵乘法由 cuBLAS 执行。测量 10,000 次迭代的端到端耗时，以 BaM 为基准，AGILE 和 CoPilotIO 的加速比分别为 1.41 倍和 **1.85 倍**。

## 5. 讨论

### 5.1 收益较大的场景

两组推理实验的差别在于，省下的轮询时间里有多少计算可以做。MoE 实验中，矩阵乘法和 GPU 轮询合计只占总时间的约 32%，其余大部分时间花在存储 I/O 上。DLRM 查嵌入表和计算多层感知机的耗时相近，计算更容易填满等待数据的空档。

在 4 KB 到 64 KB 的细粒度访问中，一个 warp 无须等上一笔请求完成就能继续提交下一笔。更多请求同时在途，SSD 内部的多个 NAND 芯片也能并行工作。作者还讨论了数据库扫描、图遍历、检索增强生成和 KV 缓存卸载等潜在用途。

### 5.2 收益有限的场景

纯计算负载很少等待存储，大块顺序传输用较浅的队列就能跑满 SSD，两者花在轮询上的时间都少。如果 CPU 核本来就很紧张，高 IOPS 下就得把更多轮询交还给 GPU，CoPilotIO 相对 GPU 自行轮询的优势也会缩小。

## 6. 结论

CoPilotIO 把按需提交和完成轮询分开。GPU 在运行时决定读哪块数据，默认由 CPU 检查请求是否完成。应用 warp 可以把等待推迟到第一次使用数据的位置，在此之前继续计算或提交其他请求。

## 参考资料

- [Guanyi Chen、Qi Chen、Shu Yin、Jian Zhang：CoPilotIO，OSDI 2026 会议页面](https://www.usenix.org/conference/osdi26/presentation/chen-guanyi)
- [CoPilotIO: CPU as a Co-pilot for GPU I/O to Free GPU Compute（论文全文）](https://www.usenix.org/system/files/osdi26-chen-guanyi.pdf)
- [CoPilotIO 配套代码与实验说明，版本 5ac629b](https://github.com/ScaleXLab/OSDI26-CoPilotIO/tree/5ac629bcf256470ff542d9d25ce73567e5876fd5)
- [读带宽基准：批量提交、队列位置与轮询线程初始化](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/microbenchmark/copilotio_read_bw.cu#L102-L274)
- [queue.h：为 SQ 和 CQ 分别分配内存并映射门铃](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/copilot-io/include/queue.h#L92-L195)
- [nvm_parallel_queue.h：命令编号、票号与 SQ 尾推进](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/copilot-io/include/nvm_parallel_queue.h#L28-L328)
- [copilot.h：显存通知表、CPU 轮询与积压统计](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/copilot-io/include/copilot.h#L15-L345)
- [page_cache.h：异步读、等待通知和批量回收](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/copilot-io/include/page_cache.h#L3490-L3592)
- [run.sh：两套引擎的随机读测试参数](https://github.com/ScaleXLab/OSDI26-CoPilotIO/blob/5ac629bcf256470ff542d9d25ce73567e5876fd5/microbenchmark/run.sh#L14-L63)
