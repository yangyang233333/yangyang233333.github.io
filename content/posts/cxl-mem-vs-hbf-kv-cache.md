---
title: "[行业调研] CXL.mem vs HBF，谁能更快承接KVCache市场？"
date: 2026-12-03T10:58:00+08:00
draft: false
description: "CXL 内存扩展已经有面向 KV 缓存的整机。HBF 的机会在下一代加速器，但峰值带宽还回答不了采购时最要紧的问题：命中一次，比重算省多少时间？"
tags: ["CXL.mem", "HBF", "KV Cache", "大模型推理", "内存分层"]
categories: ["行业调研"]
---

一个用户上传了长文档，问完第一个问题，隔两分钟又问了第二个。GPU 可以重新处理整篇文档，也可以取回上次算好的注意力键和值，也就是 KV cache。在用户没说话的两分钟里，这份缓存放在哪里，决定了第二个回答多久能开始，也决定了该不该为它买一层内存。

**截至 2026 年 12 月 3 日，如果看未来 12 个月谁更容易接到这类卸载订单，CXL.mem 接 DRAM 领先。** 原因很具体：已经有整机厂商披露客户部署，推理团队能拿现有软件测它值不值。HBF（高带宽闪存）更有机会的场景，是把大量会反复读的上下文留在下一代加速器附近。这是对导入速度的判断，不是对最终收入或份额的预测。

## 一边已有客户部署，一边还在等客户样机

2026 年 3 月 16 日，Penguin Solutions 发布 MemoryAI KV 缓存服务器，并称已有客户部署。它标出的最大容量是 11 TB：3 TB 来自服务器本地 DDR5，另外最多 8 TB 来自八张 CXL 扩展卡。**不是 11 TB 纯 CXL，更不是给每张 GPU 添了 11 TB 显存。** 这份公告足以说明产品已经走到部署阶段，但没有披露客户数量、出货量或 KV 业务收入。

HBF 走的是另一条产品路线。CXL.mem 是主机访问设备内存的协议，这里讨论的产品用它扩展 DRAM；HBF 则是把 NAND 闪存堆叠起来，通过 UCIe 这样的芯粒互连接口靠近处理器。前者可以扩已有兼容服务器的内存，后者需要加速器平台一起设计。将来一台机器完全可以在近端用 HBF，同时在主机侧保留 CXL 内存池。

8 月，开放计算项目（OCP）发布 HBF v0.7 规范，列出了 512 GiB 的堆栈配置示例和约 3 TB/s 的最高带宽档位。这是接口设计目标。11 月 19 日，Sandisk 表示首颗 HBF 芯片已流片、进入制造，配套控制器仍在开发。12 月 2 日，管理层说，目标是 2027 年把带控制器的实物交给客户验证。**不能把流片算成量产，也不能把普通 NAND 订单算成 HBF 的 KV 订单。**

## CXL 先卖出去的是容量，不是更快的内存

三星做过两组很容易被混为一谈的实验。第一组用八张 RTX PRO 6000 跑 vLLM 和 LMCache，缓存命中时从外层装回 KV。经过主机侧优化，CXL 内存池的应用吞吐约为本地主机 DRAM 后端的 92%。对照是**主机内存**，不是 GPU 显存；测的是这套配置下整个应用的吞吐，也不是说 CXL 介质有 DRAM 九成多的原始带宽。

第二组更接近采购问题：把 512 GB 主机 DRAM 和 1 TB CXL 池分别用作缓存后端，逐渐增加要保留的文档。工作集还放得下时，本地 DRAM 表现很好。超过它的容量后，一些文档下次再被问到，只能重新计算前缀；更大的 CXL 池还能保住它们。这是**不同容量下，命中和重算的对比**，不是等容量的介质测速。

对开头那个用户来说，多出来的内存只有在第二个问题到达时还留着那篇文档，才真正省下了 GPU 时间。如果本机 DRAM 已能留住高频前缀，或者大多数文档根本没人问第二次，扩 CXL 就没有同样的收益。另外，一台独立缓存服务器内部用 CXL 扩容，不意味着另一台机器上的 GPU 也能绕过网络直接读它；跨机取回还要算网络排队和传输。

## HBF 要赢，先看这段 KV 怎么读、怎么写

做个量级估算。假设模型有 80 层，每层 8 个 KV 头、头维度 128，K 和 V 均用 2 字节的 BF16。每个 token 的 KV 合计 `2 × 80 × 8 × 128 × 2` 字节，即 320 KiB。一个 32,768-token 前缀就是 **10 GiB**，这是所有层合计，不是每张并行卡都要搬 10 GiB。

假设整段都得搬回，且传输不能与计算重叠，端到端有效带宽 50 GB/s 时约需 215 毫秒；若能实测到 1 TB/s，则约需 11 毫秒。**这是同一份数据的两道除法，不是 CXL 与 HBF 的跑分。** 分层预取、KV 量化、并发请求争用都会改写结果。真正该拿来和这段等待时间比较的，是 GPU 重新计算这个前缀要多久，而不是另一份规格书的峰值。

这也解释了不同的 KV 不会去同一个地方。正在逐 token 解码、每步都要读的 KV，优先留在加速器本地显存。等下一轮会话的前缀，可以暂存在主机 DRAM 或 CXL 池。**HBF 更值得争的是容量大、写完后会读很多次、还能按块提前取的那部分。** 至于很少再命中的冷数据，它的对手还有 NVMe SSD，甚至是直接丢弃、需要时重算。Supermicro、IBM 与 NVIDIA 已经发布过用全闪存服务器存 KV 的方案。

HBF 还有一笔写入账。v0.7 规范中的 NAND 页是 4 KiB，写入需要对齐，耐久度取决于具体产品。让一个已经写完的共享前缀服务一百次查询，和会话每次被抢占就把同一批 KV 重新写一遍，消耗的擦写次数不同。最高档聚合带宽不能告诉买方，这两种负载各自能持续跑多久。

## 哪些数据会改变采购决定？

手上已有推理集群，先按自己的文档长度、并发和提问间隔重放一段流量。让本地 DRAM、CXL 池和 NVMe 各跑一遍：**先用相同缓存容量，看一次命中要等多久；再按相同预算配置容量，看能多保住多少次命中。** 另外跑一组完全不留 KV、直接重算的基线。记录首 token 等待时间的第 99 百分位（P99 TTFT），也看开始回答后的逐 token 延迟。最终比较的是每个在时限内完成的请求要花多少钱，包括 GPU 等数据的时间。

对 CXL，下一份比发布会更有说服力的证据，是生产客户复购，以及不用厂商定制软件也能守住尾延迟。对 HBF，则是带控制器的实物、有名称的加速器平台和可采购的整机，再加上真实 KV 负载下的回填时间、持续写入寿命和报价。如果这些结果能让更多请求在同一预算内按时完成，才有理由把 HBF 从下一代平台的设计选项，提前到眼前的采购清单。

## 参考资料

- [Penguin Solutions：MemoryAI KV 缓存服务器的配置与部署公告，2026 年 3 月 16 日](https://ir.penguinsolutions.com/news/news-details/2026/Penguin-Solutions-Introduces-Industrys-First-Production-Ready-CXL-Based-KV-Cache-Server/default.aspx)
- [三星半导体：CXL 内存池上的 KV 卸载测试，含八卡吞吐与容量对照](https://semiconductor.samsung.com/news-events/tech-blog/breaking-ai-memory-limits-with-cxl-memory-pooling/)
- [OCP：High Bandwidth Flash 工作组与 v0.7 架构规范](https://www.opencompute.org/projects/semi-private-workstreams/high-bandwidth-flash/)
- [SK hynix：HBF 容量、带宽档位与 UCIe 接口说明](https://news.skhynix.com/en/hbf-at-fms-2026/)
- [Sandisk 管理层：2026 年 11 月 19 日摩根士丹利会议发言记录，含流片和控制器进度](https://stockanalysis.com/stocks/sndk/transcripts/803591-morgan-stanley-twenty-fifth-annual-asia-pacific-summit-2026/)
- [Sandisk 管理层：2026 年 12 月 2 日瑞银会议发言记录，含客户样机目标](https://stockanalysis.com/stocks/sndk/transcripts/803755-30th-annual-ubs-global-technology-and-ai-conference/)
- [NVIDIA Dynamo：KV Block Manager 的卸载条件与分层策略](https://docs.nvidia.com/dynamo/v1.3.0/components/kvbm)
- [Supermicro：与 IBM、NVIDIA 联合发布全闪存 KV 缓存方案](https://www.supermicro.com/en/pressreleases/supermicro-launches-kv-cache-solution-ibm-and-nvidia)
