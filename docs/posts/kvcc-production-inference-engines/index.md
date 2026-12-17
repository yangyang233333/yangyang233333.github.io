---
title: "[arXiv] KVCC：将 KV Cache 优化编译进生产推理引擎"
date: 2026-12-17T15:00:00+08:00
draft: false
description: "KVCC 用 DSL、编译器和运行时，把 14 种 KV Cache 优化接入未修改的 vLLM 与 SGLang。"
tags: ["论文阅读", "KV Cache", "LLM", "vLLM", "SGLang", "推理优化"]
categories: ["论文阅读"]
---

KVCC 用 DSL、编译器和运行时，把多种 KV Cache 优化编译进未修改的 vLLM 与 SGLang。

## 1. 背景与动机

### 1.1 KV Cache 优化

#### 1.1.1 LLM 推理中的 KV Cache

Transformer 推理包含两个阶段。Prefill 一次处理输入上下文，Decode 每次生成一个输出 token。为了避免重复计算，模型把每一层、每个 KV head 中所有历史 token 的 Key 和 Value 张量保存为 KV Cache。

围绕 KV Cache，一次请求会经过四个阶段：

- `pre-prefill`：模型处理上下文之前。
- `write`：每个推理步把新 token 的 K 和 V 写入 KV Cache。
- `attend`：注意力读取 Q 向量和 KV Cache。
- `post-forward`：一次前向计算结束之后。

现代推理引擎，例如 vLLM 和 SGLang，通常用分块格式管理 KV Cache。引擎先在 GPU 上为所有请求预分配 KV Cache Pool，再把它切成固定大小的 KV Block，并为每个请求维护 Block Table，把 token 位置映射到物理 Block。

一个请求的 KV Cache 由三个模块共同管理：调度器只有在 Pool 中有足够空闲 Block 时才接收请求，空间不足时会抢占请求；KV Cache Manager 分配 KV Block 并记录 Block Table；Attention Backend 根据 Block Table 读写 KV Cache。

KV Cache 的大小随上下文长度线性增长，通常会限制有效 Batch Size，进而限制 Decode 吞吐。例如，Qwen3-8B 的 BF16 KV Cache 每个 token 需要约 144 KB。在一张 80 GB 的 H100 上，扣除模型权重后假设剩余约 64 GB，最多只能容纳 14 个带有 32K token 上下文的并发请求。这比 Decode 进入计算受限区间时约 300 的 Batch Size 小 20 多倍。Pool 满后，新请求只能排队或抢占其他请求。

#### 1.1.2 三类 KV Cache 优化

为了缩小 KV Cache 占用，或者让不同请求更多复用已有 KV Cache，近期工作主要采用三类方法。

| 类型 | 机制 | 论文给出的代表性结果 |
| --- | --- | --- |
| 量化 | 用更少的 bit 保存 KV Cache 元素，例如用 2 bit 或 4 bit 代替 16 bit | KIVI 将 KV Cache 量化到 2 bit，Batch Size 最多扩大 4 倍，吞吐提升 2.35～3.47 倍 |
| Token Eviction | 只保留预算内的重要 token，淘汰其余 token | SnapKV 让生成速度提升 3.6 倍，内存占用降低 8.2 倍 |
| Non-prefix Reuse | 复用多个文本块的预计算 KV Cache，即使这些块不是输入的前缀 | CacheBlend 等方法让 TTFT 降低 2.2～3.3 倍 |

论文把修改 KV Cache 的形状、数据类型或内容的方法统称为 KV Cache Optimizations，简称 KVCC 中的 KV 优化方法。

### 1.2 少有方法进入生产引擎

这些方法在研究原型中经常取得明显收益，但很少进入大规模生产推理引擎，原因来自两方面。

研究者通常在 HuggingFace Transformers 这类研究框架中实现方法。研究框架里的 KV Cache 往往是每层一个连续张量，而生产引擎把 KV Cache 分散到固定大小的 Block 中，并由多个核心模块共同管理。因此，把研究原型接入生产引擎不是简单翻译，而是一次围绕引擎语义的重写。

论文统计了公开调研中的 128 个 KV 优化方法，其中只有 11 个，也就是 9%，曾经向 vLLM 或 SGLang 提交过相关 PR。进一步看 2024 年 11 月到 2026 年 5 月期间两个引擎的 42,454 个 PR，只有 50 个，也就是 0.12%，尝试加入 KV 优化方法，其中只有 8 个，也就是 16%，最终合并。这 8 个合并的 PR 全部实现了量化，没有一个实现 Token Eviction、低秩压缩或 Non-prefix Reuse。

生产引擎依赖跨模块的固定不变量，以便快速适配新模型和新硬件。例如，调度器、KV Cache Manager 和 Attention Backend 都假设请求的 KV Cache 只会追加 token，释放时也以完整 KV Block 为单位。Token Eviction 却会从上下文中间淘汰单个 token。要支持它，KV Cache Manager 需要移动并压紧保留 token，Attention Backend 需要跳过被淘汰 token，调度器也需要只统计保留 token。

这些不变量跨越多个模块，因此 KV 优化 PR 很难局限在单个文件或单个模块中。50 个 PR 中有 30 个，也就是 60%，至少修改了三个核心模块，修改量中位数为 1,018 行代码。

更重要的是，这些核心模块位于推理关键路径。KV 优化会给每个 Decode 步骤的 KV 写入和注意力计算增加操作。一个次优实现会拖慢引擎处理的所有请求，因此 PR 既要在多个模块中保持正确，又要把正常推理的额外开销压到最低，还要适应引擎持续演进。

研究者于是开始维护自己的重度修改版推理引擎，有的引擎服务一个方法，有的服务一类方法。这种做法会为每个新方法和每个新引擎重复工作，而且修改版引擎通常停留在实现它时的版本，主流生产引擎却仍在继续演进，研究和生产之间的距离反而更大。

### 1.3 少量操作且每个操作局部于一个模块

推理引擎已经提供了扩展接口，开发者可以不修改模块源码就扩展模块。但每个接口通常只覆盖一个模块，而一个 KV 优化方法会跨越多个模块。因此，适合接入的单位不是完整方法，而是方法由哪些操作组成。

#### 1.3.1 数据并行操作

KV 优化方法看起来各不相同，但本质上都是数据并行计算：沿着层、head、token 和 channel 等维度，同时处理大量元素。这类计算可以由少量基础操作组合而成，分为三类：

- **Map**：对每个元素应用同一个函数，例如缩放、舍入和类型转换。
- **Reduction**：沿某个维度合并元素，例如求和；也可以用 `scatter_reduce` 把多个元素合并成一个保留 token。
- **Indexing**：按位置选择、读取或写入元素，例如 `topk`。

以 SnapKV 为例，它先把 observation window 中的 Q 向量与 prompt 中的 Key 相乘，再把乘积累加为注意力分数，最后选择分数最高的 token 保留。这三个步骤分别对应 Map、Reduction 和 Indexing。KIVI、CacheBlend 以及论文评测的 14 个方法也可以用同一组操作表达。

| 方法 | 作用阶段 | Map | Reduction | Indexing |
| --- | --- | --- | --- | --- |
| QuaRot | `write`、`attend` | 是 | 是 | 否 |
| KIVI | `post-forward` | 是 | 是 | 是 |
| SnapKV | `attend`、`post-forward` | 是 | 是 | 是 |
| CacheBlend | `pre-prefill` | 是 | 是 | 是 |

#### 1.3.2 局部状态操作

这些计算读写的引擎状态也只有几类：KV Cache 内容、每个请求的 KV Cache Manifest、每一步注意力需要的 Q 向量，以及早先请求保存的 KV Cache。每一种读写都只需要一个模块已经持有的数据。

例如，记录 Q 向量只涉及 Attention Backend，释放被淘汰 token 对应的 KV Block 只涉及 KV Cache Manager。论文把这类读写称为状态操作，共有七种，每种引擎状态对应一到两种操作。由于状态操作具有局部性，它们可以通过对应模块的扩展接口实现，而不需要修改推理引擎源码。

于是，接入方式从“为每个方法修改引擎”变成“为每个引擎实现一次基础操作，再组合出不同方法”。新方法不必重复引擎接入工作，新引擎也只需要实现这些操作，就可以支持已有 KV 优化方法。

这仍然留下三个问题。状态操作必须运行在持有相应数据的阶段，但计算操作的输入可能来自多个阶段，编译器需要决定它们放在哪里；KV 优化会创建、删除和修改 KV Cache 数据，但引擎的 Pool 通常假设 Cache 只追加；如果每个基础操作都单独启动 Kernel，还会产生额外的 Kernel Launch 和 GPU 内存往返。

## 2. KVCC 设计原则

KVCC 由前端 DSL、编译器和运行时组成。研究者用 DSL 把一个 KV 优化方法写成一个 Python 函数，看到的是单个请求的一份连续 KV Cache 视图；编译器把它降低为基础操作，为每个请求阶段生成一个 IR 程序；运行时通过推理引擎的扩展接口执行这些 IR，并在模块之间传递方法状态。

![KVCC 系统总览，展示 DSL、编译器、运行时与未修改推理引擎之间的关系](system-diagram.png)

*图 1：KVCC 的系统总览。图像来自论文 Figure 2，论文采用 CC BY 4.0 许可。*

### 2.1 KVCC DSL

KVCC 提供嵌入 Python 的 DSL，由 KVView、数据类和前端操作组成。

#### 2.1.1 KVView

KVView 是请求 KV Cache 的虚拟视图。对使用者而言，它把一个请求的 KV Cache 虚拟成一份连续张量，因此使用者不必处理物理 KV Block 的分散布局，也不必手动维护请求的 Block Table。

#### 2.1.2 数据类

有些方法还需要读取不在 KV Cache 中的数据，例如 SnapKV 和 PyramidKV 需要最近 token 的 Q 向量，TurboQuant 需要 codebook。KVCC 同样把这些数据暴露为虚拟数据类，使用者只需声明方法需要读取什么数据，不必进入推理引擎提取并保存这些数据。

主要数据类包括：

- `QWindow`：最近 `W` 个 token 的 Q 向量。
- `Evidence`：Reduction 的结果，例如每个 token 一个分数，并可以跨推理步累积。
- `Selection`：沿 token 或 channel 维度选择出的若干位置，例如 `topk` 的结果。

#### 2.1.3 前端操作

KVCC 的计算操作分为三组：

- **Map**：`map` 对每个元素或对齐的元素对应用函数，并重载数据类的 `+`、`-`、`*`、`/` 等算术运算。
- **Reduction**：`reduce` 沿一个维度或滑动窗口合并元素；`scatter_reduce` 按组把多个元素合并成一个结果。
- **Indexing**：`gather` 保留指定位置，`cat` 拼接多个 KVView，`topk` 返回最大若干元素的位置。

此外，KVCC 把两种可以由 Map 和 Reduction 推导出的操作单独保留为一等操作。`score_reduce` 表示矩阵乘法后再 Reduction，便于使用 FlashInfer 和 FlashAttention 的高效 Kernel；`forward` 直接复用推理引擎现有的模型前向逻辑，不要求 KVCC 或方法作者重写模型计算。

KVCC 还提供 `quantize`、`pairwise_cos` 和 `attn_mass` 等标准库函数，并允许用户注册或替换这些函数的实现。

下面是论文用 SnapKV 展示的 KVCC 程序。它记录 observation window 的 Q 向量，计算 prompt token 的注意力分数，再选择要保留的 token，并把它们与末尾窗口拼接。

```python
@kv_method("snapkv", update_period=128, budget=1024, obs=32)
def snapkv(kv: KVView, *, budget: int, obs: int) -> KVView:
    tail: Scalar = smax(0, kv.tokens - obs)
    A: Evidence = kv.queries(window=obs).attn_mass(
        kv.tok[:tail], combine="sum", per="head", smooth=("max", 7)
    )
    keep: Selection = A.topk(
        smax(0, budget - obs),
        domain=kv.tok[:tail],
        fallback=sink_window(4, budget),
    )
    return kv.tok.gather(keep).cat(kv.tok[tail:])
```

这段代码只描述如何更新 KV Cache，没有显式管理 Q 向量、分数缓冲区、物理 Block 或请求状态。后续编译器和运行时负责把这些描述变成引擎可以执行的程序。

### 2.2 KVCC 编译器

编译器要回答三个问题：程序需要推理引擎的哪些状态，应该对这些状态放置哪些操作，以及每个操作应该在哪个请求阶段运行。前两个问题通过推断状态操作解决，第三个问题通过操作放置解决。

#### 2.2.1 状态操作推断

KVCC 把以下四类数据视为推理引擎状态：

1. KV Cache 内容。
2. 每个请求的 Manifest，也就是每层、每个 head 保留哪些 token，以及这些 token 以什么格式存储。
3. 每一步注意力需要的 Q 向量。
4. 早先请求保存的 KV Cache。

对应的状态操作包括：`load` 和 `store` 读取或覆盖 KV Cache 内容；`read_manifest` 读取当前 Manifest，`commit_manifest` 发布新的 Manifest；`record` 和 `read` 保存、读取 Q 向量；`match` 查找覆盖当前请求 token 的已保存 KV Cache。

编译器从数据类推断这些副作用。例如，程序声明 `QWindow` 时，编译器会加入把 Q 向量写入缓冲区的 `record` 和读取该缓冲区的 `read`。当计算读取 KVView 的 Key 时，编译器会加入 `load`。

#### 2.2.2 操作放置

程序虽然写成一个 Python 函数，但其中的操作可能属于请求生命周期的不同阶段。KVCC 按数据依赖关系放置操作，只有输入可用之后，操作才能运行。

编译器先把程序降低为基础操作，然后找到只能在一个阶段运行的固定操作。例如，Attention Backend 读取 Q 向量后就会丢弃它，因此 `record` 被固定在 `attend` 阶段；所有层的 Q 向量只有在一次前向计算完成后才全部存在，因此读取 Q 向量并计算分数会放在 `post-forward` 阶段。

之后，编译器沿计算图向前遍历，把依赖固定操作输出的操作放在所有输入都已经可用的最早阶段。没有被固定操作约束的操作，则放在它的最早依赖者所在阶段，让结果尽量在使用它的地方产生，不必跨阶段保存。

最终，KVCC 为四个阶段分别生成一份与推理引擎无关的 IR：

```text
pre-prefill -> write -> attend -> post-forward
```

以 SnapKV 为例，`attend` IR 记录 Q 向量；`post-forward` IR 读取 Q 向量和 KV Cache，计算分数、执行 `topk`，并淘汰低分 token。

### 2.3 KVCC 运行时

编译完成后，运行时把这些 IR 放进推理引擎执行。它由引擎接口、执行器和方法状态管理器组成。

#### 2.3.1 引擎接口

运行时为每个计算操作和状态操作定义抽象接口，由具体引擎实现。vLLM 或 SGLang 的集成只需要通过自己的扩展接口实现这些操作一次，KVCC 不固定具体实现。

运行时还为每个阶段提供一个入口，例如 `KVCC.rt.attend()` 和 `KVCC.rt.post_forward()`。引擎集成从负责该阶段的模块扩展接口调用对应入口。

#### 2.3.2 执行器

引擎集成调用入口后，执行器遍历该阶段的 IR，解析每个操作的参数，再调用引擎集成提供的实现。对于每个请求，执行器维护 KVView 中虚拟 token 到引擎实际 token 索引的映射，引擎集成据此找到 KV Cache Pool 中正确的内存地址。

#### 2.3.3 方法状态管理器

KV 优化方法还需要跨阶段、跨推理步保存辅助数据，例如记录的 Q 向量、累积的分数和保留 token 列表。这些数据称为方法状态，由 KVCC 运行时而不是推理引擎拥有和管理。

运行时在推理引擎确定 KV Cache Pool 大小之前一次性分配方法状态缓冲区，使引擎的 GPU 内存 profiling 能把它们计算在内。缓冲区大小由内存规划决定。方法淘汰 token 时，运行时也会同步重排方法状态，例如让累积分数继续与保留 token 对齐。

### 2.4 数据管理与优化

最简单的安全实现会为每个辅助缓冲区预留最坏情况大小，例如直接按最大上下文长度分配；淘汰 token 时只让注意力忽略它们，直到请求结束才释放对应 Block；同时关闭引擎的 Prefix Cache，因为被修改的 KV Cache 不能再跨请求共享。

这种做法可能消耗比优化本身节省的更多内存和 Prefill 计算。KVCC 根据方法的前端实现和配置，做三项数据管理优化，而且不需要修改引擎。

#### 2.4.1 内存规划

如果方法配置为每个请求最多保留 `X` 个 token，编译器知道缓冲区最多只需要容纳 `X` 个 token，不必按最大上下文分配。

KVCC 也不保存每个新 token 的完整注意力分数，因为它们的大小会随请求长度增长。以 SnapKV 为例，运行时只保存方法请求的最近 32 个 Q 向量，以及这些向量对应 attention logits 的 log-sum-exp。只有在方法读取分数时才计算分数，读取后立即释放，而不是一直保存到请求结束。

#### 2.4.2 内存回收

有些方法在不同 head、不同层选择不同 token，但推理引擎通常按 Block 管理 KV Cache。只有当一个 Block 中所有 head 和所有层的 token 都被淘汰时，整个 Block 才能释放。

KVCC 于是分别处理每层、每个 head，把保留 token 移动并压紧到请求 Block 末尾的一个窗口中。窗口长度由保留 token 最多的 head 决定。压紧后，窗口之前的 token 槽位不再活跃，可以返回 KV Pool 给其他请求使用。

![KVCC 的内存回收过程，展示不同 head 的保留 token 如何压紧到窗口](memory-reclamation.png)

*图 2：内存回收。图像来自论文 Figure 4，论文采用 CC BY 4.0 许可。*

#### 2.4.3 Prefix Cache 边界

引擎的 Prefix Cache 假设缓存 token 保存的是未修改的 Key 和 Value，并且 token 写入 Pool 后不会再被请求修改。KV 优化会破坏这两个假设，而且修改后的 KV Cache 可能依赖请求本身。同一个 token 对一个请求可能被淘汰，对另一个请求却很重要。

KVCC 因此为每个方法在请求 token 中推导一个边界。边界之前的 token 保留引擎原有的 Cache Identity，可以被其他请求复用；边界之后的 token 只属于当前请求。边界来自方法前端实现中“哪些 KV Cache 是请求私有的”这一信息，从而保证请求命中 Prefix Cache 时与未命中时得到相同输出。

### 2.5 执行优化

最初的朴素实现严格按前端程序逐个执行操作。这样做时，KV 优化带来的 Kernel Launch、临时结果、低效算术和重复计算开销可能超过它节省的 KV Cache 读写和计算。

例如，TOVA 每个请求只保留 1,536 个 token，注意力读取的 Key 明显少于完整 KV Cache，但朴素实现的平均 ITL 是 59.3 ms，反而高于完整 KV Cache 的 53.1 ms。KVCC 在编译阶段和运行前分别使用以下四种优化。

#### 2.5.1 操作融合

如果每个小操作单独运行，每个操作都要启动 Kernel 并写出临时结果，而且相同工作会在每一层、每个请求上重复发生。KVCC 把一个操作合并到读取其结果的操作中，再把所有层和请求的同类工作批量执行。

例如，先给每个 token 打分、再选择分数最高的 Top-K token 时，KVCC 把两步融合成一次 score-and-select，避免把分数写入 GPU 内存。CacheBlend 的两个前向过程也可以融合成一次对两组 token 的模型前向。

#### 2.5.2 代数重写

KVCC 用分配律等代数规则，把原本发生在每个 Key 元素或每一对 Key 上的计算改写为等价但更便宜的形式。

假设 4 bit 量化把 Key `k` 保存为整数 code `c`，每个 token 有 scale `s` 和 offset `z`：

```text
k = s * c + z
```

直接计算需要先恢复完整精度，再求与 Query `q` 的点积：

```text
q · (s * c + z)
```

KVCC 将其改写为：

```text
s * (q · c) + z * sum(q_i)
```

这样 scale 和 offset 每个 token 只应用一次，不必对 Key 的每个元素应用一次，也不必物化完整精度的 Key。

#### 2.5.3 消除冗余

很多 KV 优化方法每隔几个推理步才修改一次 KV Cache。KVCC 分析 IR 的计算图和方法配置，为每个操作准备执行计划，让执行器跳过当前步骤不会被读取的结果。

例如，TOVA 每 `T` 个步骤根据上一步的注意力淘汰 token。KVCC 只在第 `T` 个步骤记录 Q 向量并计算分数，其余 `T - 1` 个步骤跳过这两项操作。

#### 2.5.4 按布局选择 Kernel

没有一个 Kernel 能在所有存储布局、模型和 GPU 上都最快。对于同一个操作，编译器列出适配当前布局的候选 Kernel。模型加载到 GPU 时，KVCC 短暂 profiling 这些候选项，并保留最快的实现。

## 3. 实现

KVCC 的原型通过两个推理引擎的标准扩展接口实现，分别是 vLLM 的插件系统，以及 SGLang 的插件系统和 Hook Registry。

在 vLLM 中，KVCC 注册自定义 Attention Backend，调用 `write` 和 `attend` 入口；同时注册 KV Connector，在请求处理上下文之前调用 `pre-prefill`，每次前向计算之后调用 `post-forward`。在 SGLang 中，Attention Backend 调用 `attend`，KV Pool 的写入函数调用 `write`，Worker 的每次前向计算周围的 Hook 调用 `pre-prefill` 和 `post-forward`。两个引擎的 KV Connector 或 Prefix Cache Backend 扩展还负责实现 Prefix Cache 边界。

两个引擎都会把 Decode 前向步骤捕获成 CUDA Graph 并反复重放。为了不丢失这项性能，KVCC 的 `write` 和 `attend` 程序在引擎 CUDA Graph 内运行，Kernel 参数只依赖 Batch Shape。每一步都会变化的数据，例如每个请求的保留 token 列表，放在运行时一次性分配且地址固定的缓冲区里，每步只更新缓冲区内容。

`post-forward` 程序位于引擎 CUDA Graph 之外。对于重复出现的 Batch Shape，KVCC 会把这些程序捕获为独立 CUDA Graph，以降低它们自身的 Kernel Launch 开销。

代码规模如下：

| 组件 | 规模 |
| --- | ---: |
| 前端 DSL | 约 3.1K 行 Python |
| 编译器 | 约 4.2K 行 Python |
| 执行器 | 约 3.1K 行 Python |
| 引擎接口 | 约 100 行 |
| vLLM 引擎实现 | 约 2.7K 行 |
| SGLang 引擎实现 | 约 2.2K 行 |
| 两个引擎共享代码 | 约 3.8K 行 |
| 自定义 Triton Kernel | 约 4.6K 行 |

Triton Kernel 用于支持融合打分和选择、不同 head 使用不同 token 集合做注意力，以及直接对量化 Key 和 Value 做注意力计算。

## 4. 评测

### 4.1 评测设置

#### 4.1.1 模型与硬件

实验使用 NVIDIA H200 GPU，每张显存 141 GB。模型包括：使用 Grouped-Query Attention 的 Qwen3-8B，包含 8 个 Attention 层和 24 个 Linear Attention 层的混合模型 Qwen3.5-9B，以及 230B 参数的 MoE 模型 MiniMax-M2.7。Non-prefix Reuse 实验使用 Mistral-7B-Instruct-v0.2。

#### 4.1.2 方法与预算

论文评测 14 个方法：

- 长上下文 Token Eviction：SnapKV、TOVA、Scissorhands、PyramidKV。
- 长推理 Token Eviction：TriAttention、Random Attention、Expected Attention、R-KV。
- 量化：4 bit 的 QuaRot、TurboQuant、SAW-INT4，以及 2 bit 的 KIVI。
- Non-prefix Reuse：CacheBlend。
- Sparse Attention：每个 KV head 读取 1,024 个 token 的 Quest。

每个 Token Eviction 方法使用近无损预算，也就是在 LongBench 或 MATH-500 上达到完整 KV Cache 准确率 97% 以上的最小 token 预算。

#### 4.1.3 工作负载

- **LongBench**：从 NarrativeQA、HotpotQA、TriviaQA 和 QMSum 随机抽取 128 个 prompt，平均长度 16,358 token，每个 prompt 发送四次，关闭 reasoning，最多生成 1,024 token，QPS 扫描范围为 0.5～8。
- **MATH-500**：500 道题目，prompt 平均 94 token，开启 reasoning，使用 Qwen3 采样，最多生成 31,000 token，QPS 范围为 0.25～2。
- **MuSiQue**：沿用 CacheBlend 设置，把上下文切成 512 token 的块并预计算 KV Cache。每个问题使用检索得到的前 6 个块的 KV Cache。

评测将有手写集成的方法与对应集成比较。没有手写集成的方法使用带完整 BF16 KV Cache 和 GPU Prefix Cache 的原生 vLLM、SGLang 作为基线。端到端结果报告输出 token/s，Decode 步骤报告 ITL，Prefill 入口报告 TTFT。

### 4.2 引擎集成与开发量

7 个手写集成总共在 59 个引擎文件中增加 20,245 行代码。使用 KVCC 后，每个方法只需要一个最多 48 行的函数，并复用 KVCC 标准库，因此比手写集成少 22～631 倍代码，而且没有方法修改引擎源码。

在连续五个 vLLM 版本 0.30～0.34 上，原生引擎改动超过 250K 行，而 KVCC 为保持兼容最多只需要修改 10 行。这些修改来自引擎侧变量重命名或参数删除。KVCC 方法、编译器和执行器都不需要修改。

### 4.3 与手写集成的速度比较

论文把每种方法相对于同一版本引擎的完整 KV Cache 归一化，以消除不同引擎版本带来的性能差异。SAW-INT4 的 Kernel 和实现经过作者大量调优，KVCC 达到相当的系统性能。对其他六个手写集成或 Vortex，KVCC 的输出吞吐更高，KVCC 的整体加速范围为 1.49～2.63 倍。

具体而言，TurboQuant、vLLM 的 QuaRot KV Cache、R-KV 和 TriAttention 的手写集成相对完整 KV Cache 分别只有 0.46 倍、0.53 倍、0.50～0.52 倍和 0.92～0.97 倍吞吐。Random Attention 和 Vortex 的 Quest 分别只有 1.21～1.30 倍和 1.10～1.17 倍提升。

#### 4.3.1 量化

单个请求运行时，vLLM 上游的 TurboQuant 和 QuaRot 相对完整 KV Cache 把 Decode 计算延迟分别增加 2.7 倍和 1.8 倍。KVCC 上的两者最多只增加 1.17 倍。手写版本的 Decode 变慢抵消了量化带来的容量收益。

#### 4.3.2 R-KV

R-KV 手写引擎的重要 token 打分过程需要比较每一对保留 Key，占据 Decode 时间的 73%。每隔 1,024 个 token 才淘汰一次可以降低这部分成本，但相对完整 KV Cache 的提升仍只有 1.07～1.13 倍。

#### 4.3.3 TriAttention 与 Random Attention

这两个方法运行在同一个 vLLM 修改版引擎上。在 2 QPS 时，手写版本每个步骤分别需要 61 ms 和 53 ms，完整 KV Cache 为 61 ms；KVCC 版本只需要 34 ms 和 28 ms，完整 KV Cache 对照为 66 ms。

论文把原因归结为三点：修改版引擎被迫关闭 CUDA Graph、TriAttention 的打分和选择每个 Decode 步骤增加 36% 开销，以及运行时关闭 Prefix Cache，导致更多请求被抢占。

#### 4.3.4 Quest

从 1.25 QPS 起，KVCC 让输出吞吐提升 1.49～1.59 倍，而 Vortex 只有 1.10～1.17 倍。此时 Vortex 有 12～17% 的答案一直重复到 31,000 token 上限，MATH-500 得分从约 95 降到 77～83；KVCC 仍保持约 95 分。论文推测，长答案填满了 Vortex 的 KV Pool，使其反复撤回请求，运行中的请求数只有 66～76 个，而 KVCC 约为 104 个。

### 4.4 没有先前手写集成的方法

#### 4.4.1 LongBench

Token Eviction 在 vLLM 和 SGLang 上的输出吞吐最多提升 3.28 倍和 3.05 倍，并在 3 QPS 时把中位 TTFT 控制在 0.3 秒以内。此时完整 KV Cache 已经需要等待 24 秒。

收益来自缓存容量。128 个长上下文 prompt 总计约 2.1M token，超过 GPU 上约 0.8M token 的完整 KV Pool。因此完整 KV Cache 的命中率只有 37%，而淘汰 token 后的缓存可以容纳全部 prompt。

KIVI 也因为容量增加，在 vLLM 和 SGLang 上分别最多提升 1.86 倍和 1.71 倍吞吐。在中位 TTFT 不超过 1 秒时，两者都能服务 3～4 QPS，是完整 KV Cache 1 QPS 的 3～4 倍。

#### 4.4.2 MATH-500

Expected Attention 在 vLLM 和 SGLang 上的输出吞吐最多提升 1.69 倍和 1.36 倍。

在 vLLM 1 QPS 下，长输出生成使完整 KV Cache 触发 11,490 次抢占，而 Expected Attention 一次也没有触发。它的 Decode 步骤只读取保留 token，把 ITL 从 61.4 ms 降到 32.8 ms。

#### 4.4.3 Non-prefix Reuse

在 KVCC 上，CacheBlend 相对把每个块全部重新计算，在 vLLM 和 SGLang 上分别达到 3.6 倍和 3.4 倍输出吞吐。在 18 QPS 时，中位 TTFT 仍不超过 0.51 秒，而完整重算的 TTFT 已经升到 8.7 秒。CacheBlend 只重算 15% 的 token，两个引擎上的 F1 得分与完整重算的差距都在 3% 以内。

### 4.5 优化消融

#### 4.5.1 执行优化

论文在 vLLM 上逐项加入执行优化，并让所有请求都在引擎最大并发数下运行，因此每个柱子的 Decode Batch Size 相同。

没有这些优化时，8 个 Token Eviction 方法中有 4 个比完整 KV Cache Decode 更慢。R-KV 的 ITL 是 80.0 ms，完整 KV Cache 是 28.9 ms。全部优化一起使用后，ITL 降低 1.14～4.69 倍，所有 Token Eviction 方法都比完整 KV Cache 更快。

不同方法受益于不同优化：TOVA 和 Scissorhands 主要受益于冗余消除和操作融合；R-KV 主要受益于代数重写和操作融合；QuaRot 和 SAW-INT4 主要受益于代数重写；TurboQuant 和 KIVI 主要受益于 Kernel 选择。4 bit 方法的 Decode 仍然比 BF16 慢，因为注意力 Kernel 使用前需要解码，但端到端收益来自减少内存占用。

#### 4.5.2 内存规划

内存规划把每个并发请求的额外内存降低 2.8～91 倍，从 113～151 MB 降到 1.3～54 MB。原因是 KVCC 按方法最多保留的 1,536～4,608 个 token 规划列表，而不是按最大上下文 32,768 token 规划。

以 256 个并发 Random Attention 请求为例，额外缓冲区从 29 GB 降到 1.9 GB，留给 KV Cache 的 Pool 比例增加 30%。

### 4.6 其他模型架构

#### 4.6.1 大型 MoE 模型

在四张 GPU 上由 vLLM 服务的 MiniMax-M2.7 上，Random Attention 在 MATH-500 上最多提升 1.50 倍输出吞吐，使用 2,048 token 预算时准确率下降控制在 2% 以内。QuaRot 在 LongBench 上最多提升 1.44 倍输出吞吐，并把 4 QPS 时的中位 TTFT 从 18.9 秒降到 0.36 秒。

收益小于 Qwen3-8B，原因是四张 GPU 带来的内存压力更小，而且 KV 优化没有覆盖 Expert 层，Expert 层在 Decode 中占据主要计算量。

#### 4.6.2 混合模型

Qwen3.5-9B 的 32 层中只有 8 层保留 KV Cache，KVCC 仍然可以在这些层上运行相同的程序。QuaRot 在 LongBench 上最多提升 2.53 倍输出吞吐，因为 4 bit KV Pool 可以保留全部 prompt，而完整 KV Cache 需要重新计算大多数 prompt。Random Attention 在 MATH-500 上最多提升 1.43 倍。

这个收益小于 Qwen3-8B，是因为长答案要使用 8,192 token 的预算才能接近无损，预算是前者的 4 倍，淘汰释放的内存更少。

## 5. 相关工作

### 5.1 KV Cache 优化

已有工作通过 Token Eviction、量化和跨请求的 Non-prefix Reuse 缩小 KV Cache 占用。KVCC 不提出新的 KV 优化方法，而是把这些方法带入主流推理引擎。

### 5.2 稀疏注意力 DSL

Vortex 是面向稀疏注意力的 DSL。它减少注意力计算量，但不改变 KV Cache 的大小。修改 KV Cache 本身还需要操作放置和数据管理，因此 KVCC 的范围更广。KVCC 也支持稀疏注意力，在 Quest 上取得与 Vortex 相近的性能。

### 5.3 修改版推理引擎

已有系统会修改内存管理器、调度器或注意力 Kernel，以支持一个方法，或者一类 Token Eviction、Sparse Attention 方法。这些系统没有弥合研究与生产之间的距离，因为每个新方法和新引擎都要重复接入工作，而且修改版引擎停留在实现时的版本。

KVCC 则通过两个引擎共同提供的扩展接口，作为插件运行在未修改的 vLLM 和 SGLang 上。

### 5.4 异构 KV Cache 管理

Jenga、DiffKV、vTensor 和 vToken 管理大小或精度不统一的 KV Cache。它们与 KVCC 互补，可以作为某个状态操作，例如 `commit_manifest` 的优化实现，让所有 KV 优化方法共享。

### 5.5 存储系统与张量编译器

上下文缓存系统决定 KV Cache 在何时、何处存储和加载，这与 KVCC 正交。KVCC 借鉴张量编译器的思路，把“计算什么”和“如何执行”分开。

## 6. 讨论

### 6.1 为什么不直接使用 Coding Agent

Coding Agent 可以降低写集成代码的成本，但写代码本身并不是主要瓶颈。

第一是可验证性。维护者需要审查处于关键路径上的补丁，7 个手写集成一共涉及 20,245 行代码，而 KVCC 方法最多只有 48 行。

第二是可维护性。手写补丁要针对每个方法、每个引擎和每个版本重新验证，KVCC 连续适配五个 vLLM 版本时最多只改 10 行。

第三是性能。7 个手写集成中有 4 个低于完整 KV Cache，而 KVCC 编译器可以统一优化每个方法。Coding Agent 可以像写 Python 一样生成 KVCC 程序，不需要直接生成引擎内部代码或汇编。

### 6.2 为什么仍需要推理时优化

模型已经开始在训练时缩小 KV Cache，例如使用混合层或 Latent Attention，但 KVCC 仍有用。

一方面，内存压力不仅由模型架构决定，也取决于工作负载。在只有 8/32 层保存 KV Cache 的 Qwen3.5-9B 上，QuaRot 仍然把吞吐最多提升 2.53 倍。

另一方面，有些 KV Cache 用法只有在服务阶段才出现，例如把多个独立缓存的文本块做 Non-prefix Reuse。CacheBlend 在 KVCC 上的吞吐是每个块全部重算的 3.6 倍。

## 7. 结论

论文提出 KVCC，一个由 DSL、编译器和运行时组成的完整系统，把 KV Cache 优化方法与 LLM 推理引擎分离。研究者用类似 PyTorch 的代码写一次方法，KVCC 把它编译成可以高效运行在未修改推理引擎中的程序。KVCC 在 vLLM 和 SGLang 上实现，并用 14 个方法、多个工作负载和模型架构验证了这条路径。

## 8. 附录补充

### 8.1 PR 研究细节

论文附录定义了 KV 优化 PR、核心模块和外部贡献者样本，并对 vLLM、SGLang 的 PR 做了关键词过滤和人工分类。对 8,651 个一般 PR 的补充统计显示，修改三个或更多核心模块时，两个引擎的合并率都会下降，首次贡献者同时修改至少 1,000 行代码和三个或更多核心模块时，合并率只有 9% 和 11%。论文也强调，未合并不一定等于被拒绝，可能是作者停止响应、被其他 PR 取代或主动撤回。

### 8.2 近无损预算

Qwen3-8B 上，LongBench 的近无损预算为：SnapKV 1,024 token、TOVA 1,536 token、Scissorhands 1,536 token、PyramidKV 1,536 token。MATH-500 上，Random Attention 为 2,048 token、TriAttention 为 3,072 token、Expected Attention 和 R-KV 为 4,096 token。每个预算都对应相对完整 KV Cache 不超过约 3% 的分数下降。

### 8.3 操作放置算法

附录给出了编译器的三遍放置过程。第一遍固定 `match`、读取 Q 向量、读取由 Q 向量计算的分数、编码新 token 以及选择保留 token 等操作；第二遍把操作放到所有输入可用的最早阶段；第三遍从后往前处理没有被输入固定的操作，并把不依赖当前步骤变化值的操作延后执行，以避免每一步重复计算。

### 8.4 操作与数据类

附录列出了 `KVView`、`QWindow`、`Evidence` 和 `Selection` 等数据类，以及 Map、Reduction、Indexing、`score_reduce`、`forward` 等计算操作。状态操作覆盖 KV Cache 的加载和写回、Manifest 读取和提交、Q 向量记录和读取，以及历史 KV Cache 匹配。附录还列出了这些操作在 vLLM、SGLang 中对应的扩展接口。

### 8.5 方法程序

附录给出了 14 个评测方法的 KVCC 程序，包括长上下文和长推理 Token Eviction、量化、Non-prefix Reuse 和 Sparse Attention。每个方法都以相同的 DSL 表达，差异主要体现在数据类、基础操作组合、更新周期、预算和 Kernel 配置。

## 参考资料

- [论文 HTML：KVCC: Compiling KV Cache Optimizations into Production Inference Engines（arXiv:2612.16243v2）](https://arxiv.org/html/2612.16243v2)
- [论文 PDF：KVCC: Compiling KV Cache Optimizations into Production Inference Engines（arXiv:2612.16243v2）](https://arxiv.org/pdf/2612.16243v2)
- [论文摘要页与版本记录](https://arxiv.org/abs/2612.16243v2)

*论文作者：Yuyang Huang、Yuhan Liu、Rui Zhang、Junchen Jiang。本文按论文原文整理，论文以 CC BY 4.0 许可发布。*
