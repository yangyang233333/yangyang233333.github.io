---
title: "MFlashKV：面向高性能稀疏注意力服务的模型与存储协同设计"
date: 2026-12-08T00:23:00+08:00
draft: false
description: "解读 MFlashKV 如何用两层前瞻选择、学习型索引压缩、全局 LRU 缓存和 GPU 直驱跨节点 NVMe，让稀疏注意力从 HBM–SSD 层级读取 KV。"
tags: ["MFlashKV", "LLM", "KV Cache", "SSD", "GPU I/O", "论文阅读"]
categories: ["系统设计"]
---

MFlashKV 让稀疏注意力提前确定 KV 读取集合，把 SSD 读取藏进 HBM 缓存与模型计算窗口。

## 1. 稀疏注意力基础

LLM 推理分为 prefill 和 decode。Prefill 并行处理输入 token 并生成第一个输出 token，decode 再以自回归方式逐步生成后续 token。KV cache 保存历史 token 的 key 和 value，避免每一步重新计算，但完整注意力仍需要访问全部历史 KV，容量和带宽都会随上下文长度线性增长。

稀疏注意力让每个 query 只访问上下文的一部分。论文从三个维度描述现有方案。

- **选择机制**从滑动窗口、attention sink 等静态模式，到不重新训练模型的打分或淘汰，再到与模型联合训练的学习型选择。
- **选择粒度**可以是逐 token，也可以是连续 token 组成的固定大小 block。block 选择牺牲一部分粒度，换取更连续的内存访问和更低的选择开销。
- **KV 表示**可以保留每个 token 的原始 KV，也可以沿序列维度压缩后再执行注意力。

MiniMax-M4 与论文的目标模型采用 query-dependent 的学习型 block sparse attention。每个历史 token 的 KV 都要保留，选择器在每一步决定当前 query 要读取哪些 block。对于 agent 工作流，一次会话会跨多轮推理、工具调用和追加 prefill，KV 历史持续累积。

论文在 DeepSWE traces 中测得单个会话的 KV cache 中位数为 5.48 GiB。按 Little’s law，一个两节点服务单元同时承载 1,700–4,000 个会话时，需要 9.4–21.9 TiB KV，而节点只有 4 TiB DRAM。SSD 的容量和每字节成本更适合保留完整历史，HBM 只保存当前工作集。

现有 SSD 卸载方案通常在本地 SSD 上通过计算与 I/O 重叠隐藏读延迟。生产系统还需要跨节点的 disaggregated SSD pool，以支持多轮 agent、prefill–decode 分离和多节点 DP–EP 部署。读取集合依赖隐藏状态，存储系统必须尽早知道每一层将要读取的 block。

## 2. 动机

论文在生产平台上分析了存储访问、索引器开销和前瞻选择，得到三个观察。

### 1. 分布式 SSD 与小随机读

测试平台使用 3T 参数级 MiniMax-M4，68 层，三套 pipeline-parallel prefill 实例和一个多节点 decode 实例。32 块低延迟 NVMe SSD 分布在四个节点，通过 RoCEv2 组成存储池。

| 读取路径 | block 数 | P50 | P99 |
| --- | ---: | ---: | ---: |
| 本地，fio，QD1 | 1 | 32.3 μs | 37.1 μs |
| 远端，单次读取 | 1 | 65.6 μs | 82.4 μs |
| 远端，批量读取 | 64 | 137.0 μs | 155.7 μs |
| 远端，串行完成 | 16 | 802.1 μs | 825.6 μs |

远端单页读取的中位延迟约为本地的两倍。若由 CPU 驱动小随机读，还会增加命令组织、远端主机缓存和 GPU 同步开销。论文在 8 块本地 SSD 上测得，fio 以每块盘一个 job 时为 6.7 MIOPS，四个 job 时达到 20.6 MIOPS。MIOPS 表示每秒百万次 I/O，QD 表示队列深度。继续增加 job，CPU 从 27.8 个等效核心增加到 42.4 个，吞吐没有继续增长。

稀疏注意力的 block 分散在历史中，单个 token 的 KV 只有 256 B，而 SSD 最小读取粒度是 4 KiB。读取一个 token 仍会传输整页，浪费 93.8% 的字节。16 个 block 串行完成的 P50 为 802.1 μs，接近一个 decode layer 的 812 μs。批量读取 64 个 block 的 P50 为 137.0 μs，摊到每个 block 是 2.1 μs。因此，读取必须尽早批量发起，并且在飞行期间不占用 CPU 或 GPU 计算资源。

### 2. 索引器成为新的瓶颈

稀疏注意力只计算选中的 block，但 indexer 仍要扫描全部历史来选出 Top-k。它的扫描开销随历史长度和 batch size 增长，而 sparse attention 与 MoE 的计算增长较慢。

在 1M token 历史上，decode 时 indexer 占单层时间的比例从 batch size 2 的 16% 增长到 batch size 64 的 56% 和 batch size 128 的 63%。16K token 的 append prefill 在历史从 64K 增长到 1M 时，indexer 比例从 17% 增长到 66%。即使所有 KV 已经在 HBM，attention 仍要等扫描完成。

索引键也会占据 HBM。原始 FP16 index key 每层每 token 为 256 B。即使压成未池化的 FP4，每 token 每层仍需 72 B，其中包含 scale。历史从 64K 增长到 1M 时，索引键从每请求 0.30 GiB 增长到 4.78 GiB，在主 KV 只有 16K token 工作集时，占 KV HBM 的 53%–95%。

简单的 4× AvgPool 会缩短扫描，却把一个窗口内重要程度不同的 key 等权合并。在未适配的 MiniMax-M4 checkpoint 上，直接使用 AvgPool 后，RULER-32K multi-key retrieval accuracy 从 81.8% 降到 28.2%。因此索引压缩需要与模型一起学习。

### 3. 训练无关的前瞻会牺牲精度或暴露读延迟

注意力必须等所有需要的 KV 到达 HBM。选择和读取越早开始，越有机会隐藏远端 SSD 延迟。Janus 使用更早的 hidden state 预测目标层的 block，再由目标层重新选择并补读预测遗漏的 block。

在 MiniMax-M4 上，使用 layer ℓ−1 的 pre-attention 状态、layer ℓ−2 的 pre-MoE 状态和 layer ℓ−2 的 pre-attention 状态时，典型层的遗漏率分别为 12.4%、16.0% 和 18.0%，最差层约为 47%–54%。若直接使用预测集合而不补读，RULER-32K multi-key accuracy 从 81.8% 降到 74.8%、70.2% 和 70.0%。补读会回到关键路径，抵消前瞻的收益。

论文观察到，早期 hidden state 在目标层归一化后与目标层输入的余弦相似度为 0.85–0.90 以上。由此得到的方向是，让模型训练出“早期选择就是最终选择”，同时把选择和读取放进前面的计算窗口。

## 3. MFlashKV 概览

MFlashKV 把模型、KV 表示、缓存规划和 I/O 传输放在同一条时间链路上设计。它不设置主机 DRAM KV 层，采用 HBM–SSD 两级层次。

![MFlashKV 架构与单层 KV 读取路径](https://yangyang233333.github.io/images/mflashkv/mflashkv-architecture.png)

*论文图 6 的架构与单层读取路径截图，来源为 MFlashKV 论文第 10 页，版权归 MiniMax。*

### 1. 架构与请求生命周期

服务 GPU 的 HBM 保存模型权重、运行时缓冲区、活动会话的完整压缩索引键、固定驻留的 sink 和 local KV block，以及一个跨请求、跨 offloaded layer 共享的 HBM cache pool。每个 offloaded layer 由三个 GPU 侧模块驱动。

1. **训练过的前瞻 indexer**从两层之前的 pre-MoE state 得到目标 layer 的最终 Top-k block IDs。
2. **MFlashKV cache planner**对 block ID 去重，查询全局 HBM LRU，给 miss 预留 HBM slot，并生成 I/O 列表。
3. **GPU-driven I/O engine**把 miss 按目标 SSD 分组，通过 RDMA 写入 NVMe submission queue，随后在目标 layer 使用前回收 completion queue 和 staging slot。

完整 KV 历史以 4 KiB block 分条带存放在服务节点和存储节点的 NVMe SSD 上。服务 GPU 通过本地 RNIC loopback 或远端 RNIC 访问统一的 RDMA 接口。存储端只暴露注册过的 NVMe queue、doorbell 和有界 staging slot，数据路径不需要两端 CPU 为每个 I/O 工作。pinned host memory 只承担受控的 I/O staging，完整 KV 仍由 SSD 保存，主机 DRAM 不作为请求长期驻留的 KV 层。

Prefill 的并发量较小，活动请求的完整 KV 可以放进 prefill HBM。请求到达时，运行时从 SSD pool 异步加载历史 KV 和压缩索引，执行完成后再异步写回新 KV，并用 prefill 的尾部选择预热 decode cache。

Decode 同时处理更多请求，每一步都动态选择历史 block。因此 decode HBM 只保存每个会话的压缩索引和有限工作集。完成的 KV block 异步写回 SSD，暂停会话在写回完成后释放 HBM，后续 turn 可以在任意节点恢复。

单个 decode layer ℓ 的读取顺序如下。

1. layer ℓ−2 的 pre-MoE state 输入 layer ℓ 的 indexer，indexer 在 HBM 中扫描压缩 FP4 index。
2. indexer 产生最终 Top-k IDs，attention 不再执行第二次选择。
3. planner 去重 ID，区分 HBM hit 与 miss，并为 miss 预留 slot。
4. I/O engine 把读命令写入目标 NVMe submission queue，敲响 doorbell 后立即返回。
5. SSD 读取页面到 staging slot，layer ℓ−1 同时继续计算。
6. finish 阶段检查 completion queue，把 staging slot 中的 4 KiB 页面搬到预留的 HBM slot。
7. 所有服务该 layer 的 queue 都完成后，attention 读取已经就绪的 KV。

### 2. 单层时间预算与路线图

两层前瞻为 layer ℓ 打开从 layer ℓ−2 的 pre-MoE state 到 layer ℓ attention 之间的窗口。论文将窗口写成：

```text
Aℓ = T_MoE(ℓ−2) + T_layer(ℓ−1)
```

选择和缓存规划耗时记为 T_selℓ，SSD 读取到 HBM 完成耗时记为 T_fetchℓ。attention 不被读取阻塞的充分条件是：

```text
T_selℓ + T_fetchℓ ≤ Aℓ
```

将两个阶段分别放入对应的计算区间，可以使用更简单的调度约束：

```text
T_selℓ  ≤ T_MoE(ℓ−2)
T_fetchℓ ≤ T_layer(ℓ−1)
```

两层指选择所用的 state 来自 ℓ−2，1.5-layer 指可用时间覆盖 ℓ−2 的 MoE 加上完整的 ℓ−1，ℓ−2 的 attention 已经完成，ℓ 的 attention 是截止点。这两个不等式是性能预算，正确性仍由 attention 的 ready dependency 保证。读取迟到时，计算会等待，系统不会丢弃已选择的 block。后续章节分别缩短选择、控制 miss 数量，并降低每个批次的跨节点读取开销。

## 4. 前瞻选择：创建窗口

训练无关的预测会产生遗漏，未经适配的早期选择直接供 attention 使用又会影响检索精度。MFlashKV 把每个 offloaded layer 的实际读取集合提前 1.5 个 layer 暴露出来，再用索引压缩和 page-sized KV 让这个窗口可以容纳选择与读取。

### 1. 提前学习实际读取集合

设 layer ℓ−2 的 attention 之后、MoE 之前的 residual state 为 xℓ−2^pre。MFlashKV 把它送入 layer ℓ 的 Index Branch，使用 stop-gradient 隔离主干梯度。

```text
qℓ^idx = fℓ^Q(sg(xℓ−2^pre))
kℓ^idx = fℓ^K(sg(xℓ−2^pre))
Iℓ     = TopKBlocks(qℓ^idx, K̄ℓ^idx)
```

fℓ^Q 和 fℓ^K 使用 layer ℓ 的 attention-input RMSNorm 参数、index projection 和位置编码，重新得到当前 token 的 index query 与未压缩 index key。K̄ℓ^idx 是历史 token 产生的压缩 index key。

Index Branch 使用 16 个 index query heads，单个共享 index key head 的维度为 128。TopKBlocks 对每个 16-token candidate block 计算各 head 和压缩 key 的最大点积相似度，返回 k=128 个 block ID。只有 Index Branch 使用提前的 state。Main Branch 仍从 layer ℓ 自己的输入 xℓ 计算该层的 KV。

Attention 直接使用 Iℓ，因此预取集合和最终使用集合一致，不再需要目标 layer 的第二次索引和 corrective read。固定的 sink、local block、新生成 token 的 block 始终驻留 HBM，只有历史 block 会产生 miss。

### 2. 调度选择与获取

Index ℓ 与 layer ℓ−2 的 MoE block 并行运行。专家并行时，indexer 可以填充 MoE 的 all-to-all 阶段。选择与规划完成后，I/O engine 发起 miss，layer ℓ−1 继续执行，finish 在 layer ℓ attention 开始前收集数据。

选择点取在 layer ℓ−2 的 pre-MoE state。若使用 layer ℓ−1 的 pre-attention state，选择会和 layer ℓ−1 attention 共享时间，而且远端读取只有一个 layer 的窗口。若退回 layer ℓ−2 的 pre-attention state，会增加额外的 representation drift，却没有得到更长的有效调度空间。

Layer 0 和 1 没有更早两层，使用自身输入选择并把 KV 保留在 HBM。Layer 2–5 使用 MiniMax-M4 的四个 dense layer 的 state，仍然从 SSD 服务，在小 batch 下会有轻微读取停顿，batch 增大后停顿消失。

Prefill 不执行 decode 中按层 issue/finish 的读取路径。它直接在 HBM 中运行同一个适配后的两层前瞻 selector，生成新 token 的压缩索引，并记录尾部 Top-k 选择供 decode 预热。

### 3. 将选择限制在窗口内

未压缩 index 的扫描长度随历史增长，而 MoE block 的时间大致固定。MFlashKV 用 Softmax Pool 对每四个连续的 128 维 index key 做一次学习型汇聚。设窗口 i 内的四个 key 为 k4i+j，j∈{0,1,2,3}，每层有一个可学习 probe q̂ℓ：

```text
k̄i = Σj wij k4i+j
wij = softmaxj(q̂ℓ k4i+jᵀ / √128)
```

probe 会为显著 key 分配更高权重，使它们主导汇聚结果。每个 16-token block 产生四个 pooled key，block 边界仍然保留，扫描长度和 key 数量都缩短四倍。decode 中的新 token 先放在固定驻留的 tail block，积累四个 token 后再压成一个索引条目。

FP4 量化把原生 FP16 index key 从 256 B 降到每 token 每层 72 B。再结合 4× Softmax Pool，每 token 每层的索引占用为 18 B。一个 16-token block 的索引从 4,096 B 降到 288 B，总体缩小 14.2 倍，相比未池化 FP4 再缩小 4 倍。完整压缩索引可以驻留 HBM，选择过程不需要从 SSD 读取索引。

### 4. 一个选中块对应一次 SSD 读取

SSD 对 2 KiB 和 4 KiB 读取的时间接近，因此 MFlashKV 选择填满 4 KiB 页面，同时避免把过多未选中的邻居带进来。

Main Branch 使用 shared-KV MQA，128 个 query head 共享每 token 一个 256 维存储向量。前 64 维应用 RoPE 作为 key，后 192 维不旋转，直接作为 value 使用。FP8 存储时，一个 16-token block 的 payload 为：

```text
16 × 256 B = 4,096 B = 4 KiB
```

模型、缓存和传输层统一以 16-token block 为单位。下文的 KV block 指 16-token 单元，SSD page 指 4 KiB 页面，HBM slot 指缓存中的存放位置。4-token pooling window 只用于压缩 index，与 KV block 是两个粒度。一个缺失 KV block 对应一次对齐的 4 KiB SSD 读取和一个 HBM slot。sink、local block、部分驻留的 tail block 固定在 HBM，只有选中的历史 block 会 miss。稀疏 kernel 会把每个 query 的选中 block 流式载入片上存储，128 个 head 可以复用同一份 block。

### 5. 训练与适配模型

两层前瞻改变了 indexer 的输入分布，索引压缩改变了候选 key 的数量。MFlashKV 从中间 checkpoint 继续训练，分两阶段先启用两层前瞻，再启用 4× Softmax Pool，同时保留原有 optimizer state 和学习率计划。

Index Branch 输入的 pre-MoE residual 在送入共享 RMSNorm 前 detach。Index Branch 的损失不会向共享 RMSNorm 权重传播，更新范围限制在 Index Branch。训练时增加 KL divergence，让 Index Branch 对选中 token 的多头评分分布对齐 Main Branch 的 detached、group-averaged attention 分布。

Softmax Pool 的 probe q̂ℓ 先用 index query 在 token 和 query head 维度上的 calibration mean 初始化，再与 Index Branch 一起优化。教师分布先在 token 级别计算，再把每个池化窗口内四个 token 的概率求和，学生分布对 pooled key 打分后进行 KL 对齐。当前 query 所在的 local block 可能聚合未来位置，因此它同时从 teacher 和 student 的 KL target 中排除，以保持因果性。

## 5. MFlashKV 缓存规划器

前瞻选择决定读取何时开始，fetch window 仍然只有一个 layer 的计算时间。缓存规划器需要提高平均命中率，也要抬高最差 layer 的命中率，让一个 batch 中最拥挤的 layer 的 miss 数量仍能在窗口内完成。

### 1. 提高平均命中率与最差层命中率

论文回放了 1,533 条生产 decode trace，历史长度从 64K 到超过 512K。每个请求每层每步有 8 个 speculative query token，每个 token 选择 128 个 block，共 1,024 次选择，但实际只有 294–311 个不同 block。后文的命中率按每层每步的 distinct historical block 统计，Q 表示每请求每层的平均缓存 quota，单位是 token。下一步会重复选择其中约三分之二，说明有限 HBM 可以吸收大多数读取。

在每请求、每层独立分配、配额 Q=32K token 的情况下，最差层的 miss 约为平均层的两倍，是最冷层的六倍。L5–L8 和 L64 形成两个命中率低谷，低谷位置会随 Q 和历史长度变化。新请求和短请求的分区还可能空闲，长请求却发生抖动。

论文比较了容量相同的四种 exact-LRU 共享范围。

| 规划范围 | 解决的问题 |
| --- | --- |
| 每请求、每层 | 分区隔离，无法借用空闲 slot |
| 跨请求、每层 | 长请求可以使用短请求留下的空闲 slot |
| 每请求、跨层 | 热层可以使用同一请求冷层的 slot |
| 全局 | 同时跨请求和跨层共享 slot |

在 64 个混合长度并发请求、Q=32K 时，全局 pool 将最差层命中率从 85.2% 提高到 89.3%。同一批请求中最忙的 layer 平均读取 3.1K 个 block，P99 为 4.3K，比隔离分区少 30%。无限容量 cache 的 L5–L8 仍只有 91.5% 命中率，剩余缺口来自首次访问，需要 prefill 预热。

因此 MFlashKV 在每个 decode GPU 上放置一个跨所有 offloaded layer 和请求的 exact-LRU pool。把 quota 缩小五倍以上，step time 增长最多 1.7%。全局 pool 的读取量比 per-request pool 少 1%–10%，并且无需在请求进出时重新规划分区。

### 2. 规划单层

Planner 将一个 batch 的选择转换为 attention block table、新 token 的写入位置和 miss 列表。它使用 256-slot descriptor 组成的冷到热链表，避免数百万 slot 的逐 slot 指针追踪。每个缓存 block 记录所属 history 的 generation，释放 history 时递增 generation，slot 变冷后即可在 O(1) 时间失效。

规划分三步运行。

1. **Resolve** 合并 speculative query token 的重复选择，也合并共享 prefix 的请求。
2. **Access** 直接处理 pinned block，在一次并行遍历中把 hit 移到热端，为 miss 领取冷端 slot。
3. **Emit** 写入 attention block table，并为每个不同 miss 生成一个存储读取请求。

I/O engine 不负责选择 HBM slot，finish 只需把 staging page 搬到 planner 预留的位置。三个 block table 组成环，保持一个正在执行的计划和最多两个提前计划，使规划可以放进 serving device execution graph。

Planner 在 layer ℓ−2 的 MoE 旁边运行，计划按 attention 消费顺序提交，最多有两个计划中的 layer 等待消费。sink、local block、等待写回的 block 和预热暂借的 slot 暂时离开 LRU 链。正在读取或等待 attention 的 block 保持精确 recency，pool 还为两层最坏工作集预留空间，冷端淘汰不需要逐 slot 检查。

### 3. 用 Prefill 预热缓存

请求从 prefill 转入 decode 时，decode cache 是冷的。第一步选中的历史 block 全部需要从存储读取，读取量约为 steady-state 的 12 倍，随后命中率逐步上升，到 20 步仍低于稳态 91.5%。

论文比较随机历史 block、最近连续 KV 和 prefill 最后 x 个 token 选中的 block。随机预热即使填满 544 MiB，第一步也只命中 18%。最近 16K token 的 tail 在 128K–192K 历史上命中 40%，超过 512K 历史后降到 30%。

Prefill 自己的选择能找到分散在历史中的显著 block。相近的预加载量下，最后 64 个 token 的选择并集把第一步命中率提高到 74%，超过 512K 历史仍高于 71%。最后 512 个 token 的选择并集达到 84% 的第一步命中率和 90% 的第二步命中率。

MFlashKV 采用 best-effort tail warm-up。设 L_ext 是 prefill 实际计算、没有复用 prefix 的 prompt token 数，预热使用最后 min(L_ext, 512) 个 token 的选择，并受每层 2,048 个 block 的配额限制。每层 kernel 用 atomicMax 记录 block 被尾部 token 选中的最新位置，prefill 保留最近选择的 block。请求加入 decode batch 前，prefill 通过 RDMA 把这些 block 写入 decode GPU 冷端借出的 slot。

即使只有 16-token tail，第一步命中率也能达到 61%，传输量不到填满 32K recent KV 的四分之一。512-token tail 把每请求命中率从 81.6% 提高到 90.5%，decode 阶段 SSD 读取减少 25%，代价是每请求一次 512 MiB 的 GPU-to-GPU RDMA 传输，且在第一步 decode 前完成。

## 6. GPU 驱动的跨节点访问

Planner 生成一批带 LBA 和预留 HBM slot 的 4 KiB 读取。I/O engine 需要满足三个条件。

- 一整个 miss batch，包括最慢的远端读取，也要在 layer ℓ−1 的时间内完成。
- 读取飞行期间不能占用 layer ℓ−1 的 GPU 计算资源。
- GPU 必须直接从 device 上的 miss list 发起读取，让 I/O submission 进入 device execution graph，避免每层都同步 GPU 和 host。

MFlashKV 让 serving GPU 直接驱动本地和远端 NVMe queue，并把一个 batch 拆成 submission kernel 和 completion kernel。

### 1. GPU 驱动的 NVMe 队列

存储侧 kernel module 创建 NVMe submission queue 和 completion queue，每个 SQ entry 对应一个 4 KiB staging slot。每个 queue pair 暴露五类 RDMA region，覆盖 SQ、CQ、staging buffer、SQ-tail doorbell 和 CQ-head doorbell。doorbell region 只覆盖对应的 4-byte 寄存器。

staging buffer 位于 pinned host memory 或存储节点 GPU 的 HBM。队列深度决定缓冲区大小。深度 256 的 queue 需要 1 MiB payload slot 和 20 KiB SQ/CQ 空间。Serving GPU 通过 device networking interface 驱动 RNIC，把命令写入远端 SQ，再通过 RDMA 写 SQ-tail doorbell。doorbell 最终作为 PCIe peer-to-peer 寄存器写到 SSD controller，触发 SSD 执行命令。

这个数据路径没有远端 CPU polling loop、software target 或 CPU relay。CPU 只负责初始化、注册和恢复。每个 GPU 在它访问的 SSD 上拥有独立 queue pair，block 以 4 KiB 为单位条带化到多个 SSD，planner 再按目标 SSD 分组提交，避免单块盘决定整个 batch 的完成时间。

### 2. 提前发起，在使用前完成

**Issue** 阶段为每个 distinct miss 构造 64-byte NVMe command，写入目标 4 KiB page 的 LBA 和 staging slot 地址。GPU 通过一条 RDMA work-request chain 完成三步，写 SQ 中的 command，读取 8-byte SQ region，再以带 fence 的写操作更新 SQ-tail doorbell。readback 和 fence 确保 SQ 内容在 doorbell 之前可见，issue 完成后立即返回。

**Finish** 阶段接近消费 layer 时读取 CQ entry，并以带 fence 的读取把 staging page 搬到预留 HBM slot。它按 command ID、phase 和 status 匹配 completion，验证 SSD 已写入数据且页面可见，再写一次 CQ-head doorbell 回收 batch。Attention 要等服务该 layer 的所有 queue 就绪。

Issue 返回后没有常驻 GPU polling。SSD 在后台独立服务读取，GPU 计算资源继续执行 layer ℓ−1。Finish 若发现读取已完成，会在一条 RDMA work-request chain 中同时取回 completion 和数据页。若仍有未完成读取，finish 会等待它们再向 attention 提供数据。

Planner 把 miss ID、LBA 和目标 slot 写入 device memory，issue kernel 直接读取这些值。decode step 的 execution graph 可以在 miss 数量变化时重复使用，不需要 host callback、device-to-host 拷贝或每层 graph break。写回沿用同一协议，使用低优先级 queue、bounded outstanding writes 和 FUA，FUA 让写入在 NVMe completion 前完成强制持久化，避免写流量争用 fetch window，未完成的 tail block 始终驻留 HBM。

## 7. 评估

论文在 MiniMax-M4 上回放 agentic session，考察 SSD 扩展 KV 容量后能否保持 HBM 级延迟，以及相同 GPU 能否服务更多会话。

### 1. 实验设置

Prefill 和 decode 部署在不同实例。Prefill 使用三套 pipeline 实例，decode 使用 16 个 data-parallel attention rank 和 expert-parallel MoE。一个五层 draft model 每步提出七个 token。所有系统使用 GPU HBM 的 90% 存放权重和 KV。历史位于四节点 32 块 SSD，queue depth 为 1,024，使用 round-robin arbitration。

工作负载包含 429 个 DeepSWE session、51,225 个请求，每个 session 复制 10 份并闭环回放。单请求平均 prompt 为 114.4K token，其中 session history 为 113.8K，新输入为 0.65K，输出为 0.77K。所有系统使用相同的 speculative acceptance，平均每步接受 4.16 个 token。

对比项包括全量 HBM、SGLang HiCache、使用 DRAM 的 MFlashKV、Janus 和 SSD 版 MFlashKV。DRAM 版保留 MFlashKV 的前瞻、缓存规划和模型，只把 SSD pool 换成每个 decode 节点 1.4 TiB 的 pinned host-memory store。

### 2. 端到端服务性能

在 768 个并发 session 时，KV 仍能放入 HBM。MFlashKV 的输出吞吐为 38.5K token/s，全量 HBM 为 38.8K token/s，达到后者的 99.3%。MFlashKV 的中位 TPOT 为 14.2 ms，读取停顿占 decode 时间 1.7%。Janus 的中位 TPOT 为 27.8 ms，读取停顿为 23.4%。

在 1,152 个 session 时，历史超过 HBM。全量 HBM 因下一轮需要重算被驱逐历史，吞吐降到 2.1K token/s。MFlashKV 的 batch 增长到每 rank 50.7 个请求，吞吐达到 47.6K token/s，中位 TPOT 为 17.1 ms，读取停顿为 0.8%。DRAM 版吞吐为 42.9K token/s，HiCache 为 38.6K token/s。

继续增加到 1,920 个 session，MFlashKV 的平均 decode batch 达到每 rank 78.8 个请求，吞吐升到 53.8K token/s。读取停顿从 1,152 个 session 的 0.8% 降到 1,536 个 session 的 0.3% 和 1,920 个 session 的 0.2%。在后两个负载下，MFlashKV 的输出吞吐是 Janus 的 1.5–1.6 倍，中位 TPOT 约为其一半。1,920 个 session 时，MFlashKV 完成 70.0 个请求/s，Janus 完成 42.9 个请求/s。

在中位 TPOT 不超过 25 ms 的条件下，各系统测得的最高输出吞吐如下。

| 系统 | 最高吞吐，K token/s | 限制因素 |
| --- | ---: | --- |
| All-HBM | 38.8 | HBM 容量 |
| HiCache | 38.6 | step time |
| MFlashKV（DRAM） | 42.9 | DRAM 容量 |
| Janus | 未达到目标 | 读取停顿 |
| MFlashKV（SSD） | 53.8 | 本次测试负载未触顶 |

在固定 batch 的测试中，MFlashKV 达到全量 HBM 吞吐的 95.1%–97.5%。每 rank 128 个请求时，MFlashKV 吞吐为 59.1K token/s，比 DRAM 版在 64 个请求时的最佳值 51.2K 高 15.5%。每 rank 每步的 SSD 读取量从 5.9 MB 增长到 205.9 MB，去重后的 miss rate 从低于 0.9% 增长到 2.32%，layer 32 的 KV 都能在 attention 前 0.12–0.28 ms 完成。

### 3. 消融研究

缓存 quota 从 64K 降到 12K token 时，读取量增加 6 倍，step time 增长最多 1.7%。降到 8K 时，step time 增长 7%–8%，降到 6K 时增长 18%–24%。4K 已经低于每步选择的 294–311 个不同 block，step time 增长到 3.8–5.6 倍。

每请求、每层的独立分区需要容纳一个 layer 的 distinct block。对 1,533 条 64K–512K 历史 trace，最忙 layer 每步平均需要 9.2K token 的工作集。8K quota 下，per-layer 分区在 85% 的 trace 上会溢出，而全局 pool 仍能把 step time 控制在 64K quota 的 8% 以内。

只把选择提前、让读取 inline，收益有限。完整的 MFlashKV 调度在 64K 和 8K quota 下分别把 step time 压到 no-lookahead 的 1/1.30 和 1/1.59 左右。它每步隐藏 28–31 ms 的选择、规划和读取，只暴露 2.2–2.4 ms，其中 KV 读取暴露 0.6–0.9 ms。Janus 在两个 quota 下的 step time 仍分别为 MFlashKV 的 1.37 倍和 1.64 倍，corrective read 让每步暴露 19.0–22.1 ms 的 KV 读取。

### 4. 模型质量与适配

训练无关的测试显示，前瞻和索引压缩的损失集中在选择性检索任务。RULER-32K multi-key 用于长上下文多键检索，PPL 是 perplexity，SWE-bench Verified 统计代码修复任务的通过率。两层 pre-MoE lookahead 与 Softmax Pool 同时启用但不训练时，RULER-32K multi-key accuracy 从 baseline 的 81.8% 降到 32.8%，agent trajectory PPL 从 1.19568 变为 1.19638，SWE-bench Verified 从 24.75% 变为 24.54%。单独使用 AvgPool 时，multi-key accuracy 为 28.2%，单独使用 Softmax Pool 时为 53.2%，说明 query-aligned pooling 保留了更多决定选择的 key。

继续训练不需要重置 optimizer state 或学习率计划。两次切换期间 LM loss 保持连续，lookahead 切换后的 matched-batch loss 差异为 0.002。Softmax Pool 切换后，RULER-256K、RULER-512K 和 LongBio-512K 的初始下降在约 420B token 内恢复到切换前或更高水平，MRCR-512K 基本保持稳定。

Post-SFT 结果如下。

| 基准 | Baseline | Lookahead | MFlashKV |
| --- | ---: | ---: | ---: |
| AIME | 87.39 | 91.32 | 88.52 |
| MMMU-Pro | 73.86 | 74.23 | 73.37 |
| DeepSWE | 40.22 | 40.22 | 43.48 |

在 AIME 和 MMMU-Pro 上，MFlashKV 与 baseline 相差 −0.49 到 +1.13 个百分点。在长程编程的 DeepSWE 上，MFlashKV 比 baseline 和 Lookahead 都高 3.26 个百分点。

### 5. GPU 驱动 SSD 访问与扩展

本节的端到端结果仍来自四节点 32 SSD 平台，随后单独报告 8 块远端 SSD 的传输 microbenchmark、单节点带宽测试和 1–32 个 GPU/SSD pair 的 paced test。

远端单块 SSD 上，64 和 192 个读取组成的 batch 延迟分别是单次读取的 2.1 倍和 3.9 倍。64 个读取的摊销时间为每 block 2.14 μs。把相同的 64 reads/SSD 分布到 8 块 SSD，整体 batch 从 64 增加到 512，延迟从 137.02 μs 增加到 176.13 μs，吞吐达到单盘的 6.1 倍，即理想线性扩展的 76%。

在 8 块远端 SSD、150 个读取的 microbenchmark 中，submission 中位耗时为 16.22 μs，占无间隔整批延迟 110.11 μs 的 15%。立即调用 finish 时耗时 91.52 μs，延迟 500 μs 后调用 finish 时为 43.01 μs。把 finish 延后到模型真正需要 KV 的位置，在六种 batch size 下每层节省 16.0–75.2 μs，估算每步节省 1.1–5.0 ms，即 SSD step time 的 2.7%–4.4%。

把 SQ 写入、readback 和 doorbell 写入串成一条有序链后，submission 中位耗时从 55.26 μs 降到 16.22 μs，整批延迟从 151.39 μs 降到 110.11 μs，降低 27%。单节点带宽在 1 到 8 块 SSD 间增长 7.92 倍，达到理想线性的 99.0%。

在 1 到 32 个 GPU/SSD pair 的 paced test 中，P50/P99 batch service latency 只增加 6.6%/4.4%。从 8 个本地节点 pair 扩展到 32 个跨节点 pair 时，增加幅度为 1.6%/1.2%。5.22M 次测量没有 I/O 或数据校验错误，也没有超过 5 ms 的服务时间。论文特别说明，这个测试在 admission 之后开始计时，并跳过错过的 launch period，结果代表稳定的已接纳请求服务延迟，不代表持续吞吐或模型 deadline 保证。

## 8. 讨论

MFlashKV 采用 HBM–SSD 两级层次的理由是，GPU 从 host DRAM 命中时也要经过 PCIe。在相同 PCIe 代际下，最窄链路决定 GPU 能从 DRAM 或 SSD 阵列获得的带宽。DRAM 的单次读取更快，但在有足够独立请求并能容忍 SSD 读取延迟的工作负载上，SSD 阵列可以接近相同的带宽上限。把活动工作集留在 HBM，其余历史放在 SSD，可以省去主机 DRAM KV 层。

论文还讨论了 SSD 的物理连接方式。在一个 8-GPU 服务器中，8 块 ×4 的 SSD 暴露 32 条 PCIe lane，8 个 ×16 的 GPU 接口暴露 128 条，SSD 接口的聚合峰值带宽约为 GPU 接口的四分之一。GPU 配对 NIC 访问 host-attached SSD 时，流量还要经过 CPU root complex 才能到达存储分支。

论文提出把存储 lane 接到每个配对 NIC 的 PCIe switch。每个 NIC 为四块 ×4 NVMe SSD 保留 16 条下行 lane，配合合适的 backplane，一个 8-GPU 服务器最多可以连接 32 块 SSD，并按工作负载选择 SSD 与 GPU 的比例。这是论文提出的硬件布局方向。

## 9. 相关工作

稀疏注意力和早期选择覆盖静态窗口、推理时打分或淘汰，以及与模型联合训练的选择。已有方案通过跨 step 或跨 layer 复用选择、从早期 state 预测，或让 indexer 滞后一层来暴露读取。它们可能留下关键路径上的 corrective read，损失长程检索，或没有足够时间同时隐藏索引和远端 SSD 读取。

稀疏注意力的 KV 卸载方案包括把完整历史放在 host DRAM 的 HiSparse、ECHO 和 ESS，以及使用本地 SSD 的 SolidAttention 和 Janus。前者受 DRAM 成本和容量限制，后者把模型视为固定黑盒，依赖跨 step 复用或带 corrective read 的预测。MFlashKV 训练每层的 indexer 使用两层前瞻，并把压缩索引保留在 HBM，从而在 disaggregated SSD pool 上直接服务。

Mooncake、LMCache、Strata、FlatCake 和 Tutti 主要为 dense KV 管理 HBM、DRAM 和 SSD 的层次，并利用执行前已知的读取集合。稀疏注意力的读取依赖 hidden state，无法直接套用这个前提。BaM、GoFS、AGILE 和 CoPilotIO 让 GPU 驱动本地 NVMe queue，远端 SSD 通常通过 NVMe-oF 或 CPU relay 访问。MFlashKV 用 one-sided RDMA 直接访问远端 queue 和 doorbell，把 GPU initiated access 扩展到跨节点 SSD。

## 10. 结论

MFlashKV 将 KV 选择的时机和粒度同时交给模型与存储系统设计。训练过的两层前瞻 indexer 提前暴露最终读取集合，消除目标层重新索引和 corrective read，打开 1.5-layer 的计算窗口。Softmax Pool 和 FP4 让完整索引驻留 HBM，4 KiB page-aligned shared-KV layout 让每个 miss 对应一次 SSD 读取，全局 LRU 和 prefill warm-up 控制 miss 数量，GPU-driven RDMA–NVMe engine 批量完成跨节点访问。

在 3T 参数级 MiniMax-M4 的 agent session 回放中，MFlashKV 在 KV 放入 SSD 后仍保持 HBM 级服务性能，并把容量扩展到 HBM 和 host DRAM 之外。在中位 TPOT 不超过 25 ms 时，它测得的吞吐是全量 HBM 的 1.39 倍，是 DRAM 版的 1.25 倍到 1.39 倍。相比 Janus，输出吞吐提高 1.5–1.8 倍，单输出 token 延迟降低 48%–52%。

## 参考资料

[MFlashKV 论文 PDF](https://github.com/MiniMax-AI/MFlashKV/blob/main/docs/MFlashKV-MiniMax.pdf)

[MFlashKV GitHub 仓库](https://github.com/MiniMax-AI/MFlashKV)
