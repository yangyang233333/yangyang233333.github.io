---
title: "[SC 26] DNoF：让 CPU 和 DPU 共用一块 NVMe-oF 远程盘"
date: 2026-12-02T11:00:00+08:00
draft: false
description: "BlueField-2 跑满八个核，远程顺序读仍只有 10.7 GB/s。DNoF 让同一块盘同时走主机和 DPU 两条路径；读懂这组结果，得先分清它和谁比、哪些请求能分流。"
tags: ["SC 2026", "NVMe-oF", "DPU", "Linux 块层", "RDMA"]
categories: ["存储系统"]
---

一条 200 Gb/s 的存储链路，BlueField-2 网卡上的八个 Arm 核都用上了，顺序读却只有 10.7 GB/s。换主机 CPU 处理同一类 I/O，用约五个 x86 核就能接近线速。这是 SC 26 论文 DNoF 在测试台上测到的差距：把工作交给卡上的数据处理器（DPU），省下了主机核，却没有用满网卡。

DNoF 给同一块远程盘留了两条处理路径。应用仍然只打开一个块设备，小请求可以交给 DPU；DPU 忙不过来而网络还有余量时，空闲的主机核也能接单。多出来的是处理请求的算力，不是第二条网络链路。

## NVMe-oF 双路径架构

NVMe over Fabrics（NVMe-oF）让主机能像访问块设备一样访问网络另一头的存储。一条路是主机上的 NVMe/RDMA 驱动自己发命令；另一条路是 BlueField 用 SNAP 在主机面前呈现一个 PCIe NVMe 设备，由卡上的存储栈处理远程访问。问题不在于哪条路能连上，而在于：文件系统已经挂载之后，能不能换路，甚至让两条路同时工作？

把同一个后端映射成两块盘，上层会看到两个设备名；改做镜像写，又会把一份写入发两遍。DNoF 在主机的 NVMe 子系统里按命名空间的 UUID 配对，把指向同一份存储的两条路径收在同一个逻辑块设备下。文件系统只看到一块盘，例如 `/dev/nvme0n1`，内核也只为它注册一个 `gendisk`。

Linux 多队列块层（blk-mq）往下发请求时，每个硬件队列都有 CPU 和 DPU 两个子队列可选。**一次普通数据请求只选一路；两路并发指的是不同请求可以同时走。**

## I/O 保序与路径调度

假设一组有先后依赖的操作先写一个逻辑块，再读回同一块。写交给正忙的 DPU，读交给空闲的 CPU，看起来负载均匀了，却可能让读越过写。论文的做法是识别逻辑块地址（LBA）重叠等需要保序的请求，把相关操作留在同一路。要求刷出先前写入的 flush，以及限制后续 I/O 越过前序操作的屏障，也不能当成普通读写随意分流。控制命令走指定的主路径，默认是 DPU。

这里要把论文的设计和协议的保证分开。论文说目标端可以靠命令标签还原顺序；NVMe 基础规范给出的保证要窄得多：提交队列号和命令标识符一起，能认出完成的是哪条命令。它们不是跨队列的全局序号，把相关请求留在同一路也不等于写入已经落盘。原型默认关闭 DPU 侧缓存，论文没有给出开启写回缓存后，断电或切换路径能否恢复已确认写入的实验。

对可以分流的数据请求，默认选 DPU。打开静态规则后，大块顺序读、缓冲 I/O 等在这套硬件上更适合 CPU 的请求，可以直接走主机路径。单核随机读实验里，两条路的带宽曲线在约 16 KB 处交叉：小块 DPU 占优，大块 CPU 占优。换一代 DPU 或换一种负载，这个分界值得重测。

动态策略只管**原本还要发给 DPU 的请求**。它看 Linux 的 CPU 压力指标 PSI：能运行的任务有多少时间在等 CPU。压力低于阈值，就让主机分担。看的是任务有没有被迫等，而不是单看 CPU 利用率，更不是两条队列轮流发。

## 双路径 I/O 吞吐与延迟

作者用两台 Xeon Silver 4316 服务器、BlueField-2 和 200 Gb/s 网络做实验，主机原型基于 Linux 5.4.43。先用远端内存充当块设备，尽量拿掉 SSD 瓶颈。在 fio 的 64 KB 顺序读写、队列深度 64 测试里，论文报告 DNoF 的吞吐约为**只用 DPU 的 2.36 倍**。换成 4 KB 随机读写，同样是深度 64，报告的是 **IOPS 为 DPU+ 的 1.44 倍**。这里的 DPU+ 指八个 DPU 核全部启用，不是 CPU 与 DPU 一起跑。两个数字都不能读成「比主机 CPU 快这么多」。

换成四块 NVMe SSD 组成的 RAID 0，顺序读的差别不在峰值：**纯 CPU 最后也能接近同一带宽，DNoF 用更少的主机核就到了。** 图中绿线在约三个主机核时就趋于水平，论文把链路上限记为约 24,000 MB/s。四盘随机读则要约十二个主机核才达到约 280 万 IOPS，纯 CPU 接近二十核才到这一水平。这两处核数都不含参与工作的 DPU 核。

![四盘 RAID 0 顺序读：横轴为主机核数，纵轴为 MB/s；DNoF 比纯 CPU 更早进入相近的带宽平台，DPU 单路径曲线更低](https://yangyang233333.github.io/images/sc26/dnof-ssd-sequential-read.png)

*图：Wenhao Gu 等，DNoF V1.0.0 实验附件，四盘顺序读（对应论文图 8b，队列深度 64）。附件按 CC BY 4.0 发布，此处仅将 PDF 转为 PNG，曲线和坐标未改。*

到了 RocksDB，图例换了一套名字：图 10 用 DNoF 表示按负载选一条路，用 DNoF+ 表示 CPU 和 DPU 同时处理 I/O。作者预填 1,000 万个键值对，启用直接 I/O，关闭后台自动合并（compaction）。用 4 KB 值随机读，选单路的 DNoF 吞吐是纯 CPU 的 1.164 倍。

两路并发时，64 KB 值的随机读受益最多。作者把并发收益概括为单路径配置的平均约 1.5 倍，没有把这个平均数的分母固定为纯 CPU 或纯 DPU：图 10 的 4 KB 子图按纯 CPU 归一化，64 KB 子图按纯 DPU 归一化。写入还得由一个线程带头成批提交，这段串行工作不会因为存储栈多一条路就快一倍。

判断自己的系统值不值得这样分流，可以让同一后端分别只走 CPU、只走 DPU：固定请求大小和队列深度，同时记录带宽、占用的主机核数和业务延迟。若 DPU 已经到顶、网络还有余量、业务也让得出 CPU，值得再测双路。若每次都得等读完才能继续计算，更该看另一个数字：深度为 1 的随机读中，DNoF 从入队到完成平均约 33–36 微秒；纯 CPU 约 32 微秒，纯 DPU 约 34.5 微秒。吞吐上去了，单次读并没有更快。

## 参考资料

- [IEEE Computer Society：DNoF 正式论文与全文下载（SC 26，重点见图 6、8、9、10 和算法 1）](https://www.computer.org/csdl/proceedings-article/sc/2026/478900a594/2lkuzKWHFte)
- [Zenodo：DNoF V1.0.0 实验附件、版本与许可](https://zenodo.org/records/21292547)
- [作者仓库：四盘顺序读原图（ssdDNoF-bw-read.pdf）](https://github.com/jackey-gu/DNoF/blob/V1.0.0/Artifacts/ssdDNoF-bw-read.pdf)
- [Creative Commons：署名 4.0 国际许可](https://creativecommons.org/licenses/by/4.0/)
- [NVM Express 基础规范 2.0d：队列取命令与执行次序（第 30 页）、完成项的命令标识符（第 109 页）](https://www.nvmexpress.org/wp-content/uploads/NVM-Express-Base-Specification-2.0d-2024.01.11-Ratified.pdf)
- [Linux 内核文档：blk-mq 的硬件派发队列与基于标签的完成通知](https://docs.kernel.org/block/blk-mq.html)
- [Linux 内核文档：PSI 如何度量资源争用](https://docs.kernel.org/accounting/psi.html)
