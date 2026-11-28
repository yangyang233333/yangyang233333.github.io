---
title: "[ATC 26] SymRDMA：让 RDMA 访问可换出的远程虚拟内存"
date: 2026-11-29T06:25:00+08:00
draft: false
description: "SymRDMA 不要求 RNIC 原生处理 page fault，而是用 IOMMU/SMMU、哨兵页、黑洞页和软件修复，把 RDMA 的零拷贝路径接回操作系统的换页机制。"
tags: ["ATC 2026", "RDMA", "虚拟内存", "IOMMU", "论文阅读"]
categories: ["系统设计"]
---

RDMA 最快的路径，通常要求应用先把内存钉住。页面不能换出，操作系统也不能按需回收，应用为了保住零拷贝，往往要额外维护一块 pinned buffer。内存变大以后，RDMA 初始化和内存利用率都会变成问题。

ATC 26 论文 *SymRDMA: Enabling In-Situ Remote Virtual Memory Sharing* 的摘要给出的核心判断是：**不必让 RNIC 直接理解 page fault，也不必为每次访问动态修改 RNIC 的地址翻译表。** 让 IOMMU 或 SMMU 负责最后一层地址映射，再用软件检查一次传输结果，就能把“远程访问了一个已经换出的虚拟页”识别出来并修复。

这篇工作的公开预印本题名是 *NP-RDMA: Using Commodity RDMA without Pinning Memory*，发表于 2023 年；正式 ATC 论文和公开代码仓库使用 SymRDMA 这个名字。本文把正式版摘要、预印本详细机制和代码仓库实现分开标注：摘要结果不和预印本微基准混用，代码行为也不自动等同于正式论文正文。

## RDMA 的零拷贝为什么和换页冲突

注册 RDMA Memory Region 时，传统 verbs 栈需要知道虚拟地址对应的物理页，并保证这些页在整个 MR 生命周期内不会被换出。这样 RNIC 才能把远端 Read/Write 直接 DMA 到目标内存。

问题在于，操作系统的虚拟内存正好想做相反的事：冷页可以回收，缺页时再调入，内存压力大时可以把数据换到 SSD。把一大块应用内存全部 pin 住，会带来三个代价：

- **容量被锁死**：即使页面很久没有访问，也占着 DRAM。
- **应用要绕开虚拟内存**：很多程序只能维护小的通信 buffer，再在应用内存和 buffer 之间复制。
- **初始化变慢**：大内存池需要逐页建立并固定映射。

已有方案各有明显边界。动态注册和注销 MR 会把管理成本放进每个请求；只使用小的 pinned buffer 会牺牲 RDMA 的零拷贝；ODP 让支持 page fault 的 RNIC 介入，但需要特定硬件，而且远程缺页时的暂停、通知和重传路径很重。更换一代 RNIC 也不是数据中心里可以随时完成的部署动作。

SymRDMA 选择了一条更保守的路：**让普通 RNIC 继续完成它以为正常的 DMA，软件在 DMA 之后判断这次访问是否撞到了缺页。**

## 关键结构：IOMMU 把缺页映射到特殊页面

SymRDMA 把地址翻译拆成两层。RNIC 看到的 MR 和 IOVA 基本保持不变，IOMMU/SMMU 决定这个 IOVA 最终落到哪一页物理内存。

![NP-RDMA 公开预印本的实现结构：非固定 MR、IOMMU 映射、版本检查和双边修复](https://yangyang233333.github.io/images/atc26/symrdma-implementation.png)

*图：公开预印本 NP-RDMA 的实现架构，展示 MR、IOMMU mapping、检查模块和 two-sided handler。它用于说明机制，不代表正式版实现图逐字不变。图片来自公开预印本图 6，按 CC BY-NC-ND 4.0 原图转载并标注来源。*

```text
RDMA Read/Write
      │
      ▼
RNIC 使用已注册的 IOVA
      │
      ▼
IOMMU / SMMU 做最后一层映射
      │
      ├── 常驻页       → 真实物理页
      ├── 换出页 Read  → signature page
      └── 换出页 Write → black-hole page
```

常驻页和普通 RDMA 没有区别。换出页则不再让 RNIC 访问一个失效的 DMA 地址：读请求被导向预先分配的 **signature page**，写请求被导向 **black-hole page**。

这两个特殊页面解决的是两个不同问题：

- signature page 让一次错误 Read 有一个可识别的返回内容，而不是触发 RNIC 的硬件缺页。
- black-hole page 吸收错误 Write，避免把数据写入错误的物理位置；之后软件通过校验判断这次 Write 是否真的落到了目标页。

IOMMU/SMMU 的作用很重要。SymRDMA 不依赖每种 RNIC 都能动态修改 Memory Translation Table，也避免每次换页都要求 RNIC 刷新自己的翻译缓存。Linux 的 MMU notifier 用来跟踪换出事件，换入则在后续修复路径中懒更新。

代价是系统同时维护了 MMU 和 IOMMU/SMMU 两套相关映射。它不是“打开 IOMMU 就结束”，而是把页状态变化同步到设备可见的地址空间。

## 先乐观地做一次单边操作

SymRDMA 的第一条路径是 optimistic one-sided。正常情况下，它尽量保持原来的 RDMA Read/Write，只增加很小的检测成本；只有检测到疑似缺页时，才切换到需要远端 CPU 参与的修复路径。正式论文把这套机制概括成三部分：Optimistic Fault Suppression、Remote Seqlock 和 Server-Initiated Repair。

### Read：检查 signature page

对于 Read，换出页读回的是 signature page 中的魔数。用户态库检查 DMA 到本地 buffer 的内容，如果命中 signature，就说明目标页当前没有常驻映射，需要发起修复。

一次正常 Read 仍然只走 RNIC 和 DMA，不需要远端 CPU 参与。因此，缺页处理的成本不会平摊到所有请求上。

### Write：用 black-hole 和回读确认

Write 更难判断。数据被 black-hole page 吸收后，RNIC 仍可能报告操作完成。SymRDMA 为 Write 准备了辅助校验路径：保留写入源的快照，再发起辅助 Read，把远端内容读回并与源数据比较。

如果回读内容与源数据一致，说明 Write 落到了真正的目标页；如果回读仍是黑洞特征，说明目标页缺失，需要修复后重试。连续的大批量 Write 可以共享检查，避免每个小片段都单独增加一次校验。

这条路径允许系统把“是否缺页”的判断推迟到软件，而不是把 page fault 语义塞进 RNIC 硬件。

### 大传输：用 Remote Seqlock 避免逐字节扫描

对大块 Read/Write，逐页扫描 signature 或做完整内容比较会变贵。SymRDMA 为每个虚拟页维护一个可远程访问的版本号，形成轻量级 Remote Seqlock：页面每次换入或换出，版本递增。

一次大传输并行发出三类操作：

1. 读取传输前的页版本。
2. 读取或写入实际数据。
3. 再读取一次页版本。

如果前后版本一致且满足稳定状态，说明数据传输期间页面没有发生换入、换出或映射变化。这个检查把“页面是否稳定”从内容扫描变成了轻量的版本判断。

## 发现缺页后，再切到双边修复

乐观路径发现缺页后，SymRDMA 采用 Server-Initiated Repair，也就是 catch-all two-sided 路径修复。远端软件知道哪个虚拟页需要调入，先临时 pin 相关本地 buffer，再通过 RDMA Send 交换地址和控制信息；目标端把页面调入后，使用反向 RDMA 操作完成数据传递，最后让发起端重试原来的请求。

小消息可以直接 inline 到 Send 中，减少临时 pin 和额外往返的成本。对大消息，系统仍然需要面对 page-in、临时 pin 和控制面往返，但这部分只发生在真正缺页的请求上。

这个设计的边界也很清楚：**SymRDMA 并没有让缺页变成零成本，而是把缺页从每个请求的固定约束，变成少数请求才支付的慢路径。**

## 可配置的顺序，避免一个缺页卡住整条 QP

如果一个 page-fault 请求排在一串正常请求前面，严格的 QP 顺序会造成 head-of-line blocking。后面的请求即使访问不重叠的内存，也要等前面的慢路径完成。

SymRDMA 扩展了应用可表达的顺序约束：只有有依赖的操作需要等待，访问不重叠内存且允许 relaxed ordering 的请求可以先执行。公开代码仓库中对应的 `BEFORE` 和 `AFTER` hint 默认关闭，也可以通过严格模式让所有支持的请求采用保守顺序；这是代码仓库的接口行为，不把它单独归因于正式论文摘要。

这不是单纯的调度优化。它把 RDMA 的“顺序保证”从一个全局开关变成了应用可以按请求选择的约束，从而把缺页延迟限制在真正相关的操作上。

## 实现方式：应用无感，但系统栈并不简单

公开代码仓库把实现组织成三部分：

- `LD_PRELOAD` 库拦截 RDMA verbs，让未修改的应用可以继续调用原有接口。
- 修改后的内核模块建立 IOMMU 领域、管理 signature/black-hole 映射，并接收页状态通知。
- SIR 服务处理服务端发起的修复请求，让远端页面调入后能够通知发起端重试。

公开代码仓库还包含 `kernel/`、`nprdma/`、`sir/` 和 OFED 适配层。它要求 Mellanox/NVIDIA `mlx5` RNIC、Intel VT-d 或对应 IOMMU/SMMU、特定 Linux/MLNX_OFED 环境，以及两台相互连接的 RDMA 主机。换句话说，论文的“应用透明”只描述应用接口，不代表部署只需要替换一个动态库。

## 数字说明了它把成本放在哪里

正式 ATC 版本摘要报告的核心结果是：

| 场景 | SymRDMA 结果 |
| --- | --- |
| 图遍历延迟，对比 gRPC | 低 `11–14×` |
| 图遍历延迟，对比 ODP | 低 `5–7×` |
| Spark，对比生产版本 | 快 `1.5–1.7×` |
| 企业存储容量 | 扩展到原来的 `5×` |
| 企业存储平均延迟 | 增加约 `9%`，正式摘要未展开完整基线配置 |
| 企业存储，对比复制方案 | 复制方案延迟增加约 `45%` |
| 企业存储，对比 ODP | ODP 延迟约为 SymRDMA 的 `6×` |

这些数字需要按场景理解。图遍历收益来自直接访问远端对象，而不是把对象序列化后走 RPC；Spark 的正式摘要结果是相对生产版本的端到端对比，预印本的 `0–5.4%` 则是 TPC-DS 相对全量 pin 基线的细粒度结果，两者不是同一个基线。企业存储的 `9%`、复制方案的 `45%` 和 ODP 的 `6×` 来自正式摘要对照，摘要页没有展开全部硬件和负载配置，不能自行换算成纯内存基线。

公开预印本还给出了更细的微基准结果：无缺页场景增加约 `0.1–2 μs`，minor page fault 增加约 `3.5–5.7 μs`，major page fault 增加约 `60 μs`。在预印本的 Spark 实验中，300 GB 内存池初始化时间从 `120 s` 降到 `6 s`，物理内存最多减少 `86%`，TPC-DS 性能下降 `0–5.4%`。这些数字属于预印本详细实验，不与正式版摘要的应用级汇总混为一谈。

预印本的 Spark 部署实验还讨论了不能安装内核模块时的纯用户态 fallback：用临时 MR 注册和双边路径工作，但 MR 注册大约需要 `50 μs`，小请求延迟会恶化 `10–20×`。这是预印本部署变体的结果，不应当当作正式版摘要的通用性能承诺。它至少说明，IOMMU 加内核支持不是可有可无的工程细节，而是低延迟路径的基础。

## 这套设计真正改变了什么

SymRDMA 没有重新发明 RDMA 的数据面，而是把操作系统虚拟内存的状态变化接到了现有 RDMA 栈的两侧：

1. **地址层**：IOMMU/SMMU 把换出页导向可识别的特殊页。
2. **检测层**：signature、black-hole 和页版本让软件判断单边操作是否命中缺页。
3. **修复层**：只有异常请求才走 SIR 和双边传输。
4. **顺序层**：不相关的请求可以越过被缺页阻塞的操作。

它的关键不是“远程内存一定和本地内存一样快”，而是把远程虚拟内存共享从应用自建 buffer、复制和全量 pin 的模式，推进到由操作系统管理页面、由 RDMA 提供快路径的模式。

## 适合什么场景，又要警惕什么

SymRDMA 更适合内存池大、冷数据比例高、RDMA 访问以大块数据为主的系统。Spark 和企业存储正好符合这个条件：初始化或容量压力很大，热点数据仍然需要低延迟，冷数据可以接受换页。

它不适合被理解成所有 RDMA 小消息都能无损支持换页。纯用户态 fallback 对小请求很不友好；缺页仍然需要远端软件、临时 pin 和重试；IOMMU 映射要和自定义内存管理保持一致；乐观校验还可能因为并发或魔数碰撞出现误判，导致数据被写两次。

更现实的落地顺序是：先确认业务能接受 page-fault 慢路径，再评估 RNIC、IOMMU、内核和 OFED 版本，最后用真实的 swap 和 cache-miss 工作负载测量，而不是只跑无缺页的 `ib_read_bw`。

## 参考资料

- [SymRDMA: Enabling In-Situ Remote Virtual Memory Sharing，ATC 2026 正式论文与 DOI](https://doi.org/10.1145/3828523.3857051)
- [SymRDMA 公开代码仓库](https://github.com/ShenHuijun/SymRDMA-codes)
- [公开预印本 NP-RDMA: Using Commodity RDMA without Pinning Memory](https://arxiv.org/abs/2310.11062)
- [ATC 2026 官方会议日程](https://sigops.org/s/conferences/atc/2026/schedule.html)
- [CC BY-NC-ND 4.0 许可说明](https://creativecommons.org/licenses/by-nc-nd/4.0/)
