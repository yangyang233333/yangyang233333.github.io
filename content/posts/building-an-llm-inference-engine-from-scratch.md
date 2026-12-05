---
title: "从零构建大语言模型推理引擎"
date: 2026-12-06T01:59:04+08:00
draft: false
author: "easonhuang"
description: "要在生产环境中真正把模型权重部署成推理服务，需要做些什么？"
tags: ["LLM", "推理引擎", "KV 缓存", "GPU", "CUDA"]
categories: ["AI Infra"]
---

翻译自 easonhuang 的博客。原文发表于 2026 年 11 月 20 日。

![推理引擎全貌。图中包括调度器、重叠调度、不规则批次、分页 KV 缓存和 Qwen3 模型，各项优化以红色标出。](https://yangyang233333.github.io/images/llm-engine-zh/engine-map.png)

推理引擎全貌。图中包括调度器、重叠调度、不规则批次、分页 KV 缓存和 Qwen3 模型，各项优化以红色标出。图中，用户发出的请求先进入等待队列。显存足够时，请求进入运行队列，显存不足时触发抢占。CPU 规划下一步，GPU 执行上一步。调度器分块预填充，分配 KV 页，用数据指针打包批次。模型重复执行直至 EOS，生成的 token 流式返回用户。CUDA 图只用于解码。

**简而言之**，运行一个大语言模型只需要一个简单的循环。要同时服务许多用户，让模型跑得快，还要充分利用 GPU，就成了一个系统问题。我会通过十项优化，展示怎样为 Qwen3-0.6B 构建推理引擎，让性能接近支撑大多数推理 API 的两个开源引擎 vLLM 和 SGLang。

你每向推理 API 发出一个请求，背后都有多得出乎意料的工作要做。每个请求都会和成千上万个其他请求一起进入等待队列。请求要先切分、组批，才能放到 GPU 上运行。计算时，它还得和数百个其他请求争用很有限的 GPU 显存。这一切都得足够快，你在聊天时才感觉不到明显的延迟。

这些核心思路大多在单张 GPU 上就能用。我们会一轮一轮地写代码，依次实现下面的优化。
1. [静态批处理](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#static-batching)
2. [KV 缓存](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#kv-caching)
3. [连续批处理](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#continuous-batching)
4. [分块预填充](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#chunked-prefill)（以及调度策略）
5. [FlashAttention](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#flash-attention)（以及[不规则张量](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#ragged-tensors)）
6. [分页 KV 缓存](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#paged-kv-cache)
7. [前缀缓存](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#prefix-caching)
8. [CUDA Graphs](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#cuda-graphs)
9. [重叠调度](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#overlap-scheduling)
10. [torch.compile](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#torchcompile)

## 1. Qwen 概览 {#summary-of-qwen}

![Qwen3 的架构。28 个解码器层依次堆叠。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-01.png)

Qwen3 的架构。28 个解码器层依次堆叠。从分词器向上，归一化、分组查询注意力、归一化、前馈网络这组结构重复 28 次。末端是 RMS 归一化和线性输出层。注意力含 16 个查询头、8 个 KV 头，前馈网络里的两支经 SiLU 和线性变换后相乘。

Qwen 与最初那篇[注意力论文](https://arxiv.org/abs/1706.03762)里的模型很像，主要有以下几处变化。
- [RoPE](https://arxiv.org/abs/2104.09864) 通过旋转向量，把“位置”引入注意力机制。这里有一份[讲解得很清楚的资料](https://huggingface.co/blog/designing-positional-encoding)。
- [分组查询注意力（GQA）](https://arxiv.org/abs/2305.13245)给每个注意力头配一个查询矩阵（query），一组头共享键矩阵（key）和值矩阵（value）。
- 用 RMSNorm 取代 LayerNorm。这种归一化方案的计算效率更高。
- QKNorm 在应用 RoPE 和计算点积之前，对键向量和查询向量做 RMS 归一化。
- SwiGLU 训练一个“门控矩阵”，再用这个门控矩阵乘到输出上。门控矩阵使用 [SiLU 激活函数](https://docs.pytorch.org/docs/2.15/_images/SiLU.png)，这样就能有选择地缩放单个神经元的输出。

可以在提交 `0d4e790` 中查看 Qwen3 的 PyTorch 实现。

我们给模型封装这样一个入口。
```python
def forward(self, input_ids: torch.Tensor, meta: BatchMeta, kv_cache) -> torch.Tensor:
    pass
```

其中，`input_ids` 是 token 的 ID，`BatchMeta` 保存当前批次的信息。

```python
@dataclass
class BatchMeta:
    pass
```

我们的调度器将遵循下面的接口约定。
```py
class Engine(Protocol):
    def add_request(self, request: Request) -> None: ...

    def step(self) -> list[TokenEvent]:
        ...

    def has_unfinished(self) -> bool: ...
```

## 2. 静态批处理 {#static-batching}

生成 token 受显存带宽限制。每个解码步里，GPU 都得从显存流式读取整个模型的权重，每条序列却只生成一个 token。例如，Qwen3-0.6B 的 bf16 权重大约占 1.2 GB。假设显存带宽为 360 GB/s（我这张 3060 的规格值）〔原注 13〕，就有下面的结果。

> **原注 13**　360 GB/s 和 51.2 TFLOP/s 是 3060 规格表上的数字，Roofline 图也用这两个值。我的卡超了频，实测大约是 403 GB/s 和 55.7 TFLOP/s，所以实际结果有时会略高于这里的估算。

![TPS = 显存带宽 ÷ 模型权重大小 = 360 ÷ 1.2 = 300 tok/s](https://yangyang233333.github.io/images/llm-engine-zh/weight-bandwidth.png)

![RTX 3060 的 Roofline 模型。批大小为 8 时，理想上界为 2,400 tok/s。](https://yangyang233333.github.io/images/llm-engine-zh/roofline.png)

[拖动滑块改变批大小，查看 RTX 3060 的 Roofline 模型](https://yangyang233333.github.io/images/llm-engine-zh/roofline.html)。

但这只是一条序列的情况！小请求用不满计算核心，瓶颈在显存带宽。我们通常可以增大批大小，让整个批次复用每次读到的权重，使总吞吐量（tok/s）近似按比例增长〔原注 1〕，直到计算成为瓶颈。〔原注 3〕

> **原注 1**　Roofline 给出的是理想上界。它只计算权重矩阵乘法，并且假设内核能达到带宽和算力的峰值。真正的解码步做注意力计算时还要读取各条序列自己的 KV 缓存（它们在批次内不共享），也要付出内核启动的开销，所以实测吞吐量落在屋顶线下方，在拐点附近尤其明显。

> **原注 3**　拐点等于峰值算力除以显存带宽，即 51.2 TFLOP/s ÷ 360 GB/s ≈ 142 FLOP/字节。每个 bf16 权重占 2 字节，对批次内的每条序列都做 2 次浮点运算（一次乘法、一次加法）。所以，对大小为 B 的批次，每读一个字节的权重就做 B 次浮点运算，拐点对应的批大小约为 142。

所以，我们的服务引擎先采用下面的策略。
1. 维护一个请求队列。
2. 从队列中取出请求，一次最多取到设定的上限。
3. 让多条序列（希望不止一条）一起生成 token，直到全部结束。
4. 输出 token，或者把它们流式返回。

代码版本为 `rung-01-naive`（与上一版 `rung-00-qwen` 对比）。

## 3. KV 缓存 {#kv-caching}

计算注意力要从每个嵌入向量算出三个向量，分别是键、查询和值。每个向量都通过矩阵乘法计算，依赖上一层的输出。因此，重新计算整条序列的代价尤其高。

追加一个新 token 时，之前各个 token 的 K 和 V 都不变！所以我们可以把它们缓存起来。由于注意力具有**因果性**，只能往回看，之前的查询不会再用到，实际上也就不用保存。

![KV 缓存复用先前的键和值。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-03.png)

KV 缓存复用先前的键和值。预填充时，q1 到 q3 只能看到各自位置及之前的键。解码时，q4 与 k1 到 k4 做点积，再经 softmax 并用值向量加权，将结果送入下一层。

有了 KV 缓存，就可以把引擎的工作分成两个阶段。预填充（prefill）处理提示词，在每一层对每个 token 做注意力计算并存下 KV 缓存。解码（decode）利用 KV 缓存计算下一个 token，同时让缓存增长一个 token。

我们在 `BatchMeta` 里加入位置信息。
```diff
 @dataclass
 class BatchMeta:
     lengths: torch.Tensor
+    positions: torch.Tensor
```

KV 缓存保存在两个大张量里，一开始就一次性分配好并清零。
```python
@dataclass
class KVCache:
    k: torch.Tensor  # (layers, batch, num_kv_heads, max_len, head_dim)
    v: torch.Tensor
```

在注意力计算中，我们既把数据写入 KV 缓存，也读取缓存做注意力计算。
```diff
-v_expanded = torch.repeat_interleave(v_head, self.groups, dim=1)
-k_expanded = torch.repeat_interleave(k_rope, self.groups, dim=1)
+(k_cache, v_cache) = kv_cache
+rows = torch.arange(nb, device=x.device)[:, None]  # [B, 1]
+k_cache[rows, :, positions] = k_rope.transpose(
+    1, 2
+)  # [B, T, kv_heads, head_dim]
+v_cache[rows, :, positions] = v_head.transpose(
+    1, 2
+)  # [B, T, kv_heads, head_dim]
+
+# mask is (num_batch, num_toks, max_toks), True = blocked: causal by position
+max_toks = int(positions.max()) + 1
+mask = torch.arange(max_toks, device=x.device) > positions[:, :, None]
+k_all = k_cache[:, :, :max_toks, :]  # (nb, kvh, max_toks, hd)
+v_all = v_cache[:, :, :max_toks, :]
+
+v_expanded = torch.repeat_interleave(v_all, self.groups, dim=1)
+k_expanded = torch.repeat_interleave(k_all, self.groups, dim=1)

 att = q_rope @ k_expanded.transpose(2, 3)
-att_masked = att.masked_fill(mask, -torch.inf)
+att_masked = att.masked_fill(mask[:, None], -torch.inf)  # mask over all heads
 att_weights = torch.softmax(
     att_masked / self.head_dim**0.5, dim=-1, dtype=torch.float32
 ).to(x.dtype)
```

**代码注释译文**　掩码的形状是 (num_batch, num_toks, max_toks)。True 表示屏蔽，按位置实施因果掩码。掩码应用于所有头。

这样，每个解码步就从 83.6 ms 缩短到 11.2 ms，快了 7.5 倍！

代码版本为 `rung-02-kv-cache`（与上一版 `rung-01-naive` 对比）。

## 4. 连续批处理 {#continuous-batching}

![静态批处理与连续批处理，逐个槽位对照。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-04.png)

静态批处理与连续批处理，逐个槽位对照。红色是提示词 token（预填充），蓝色是生成的 token（解码），黑色是序列结束，虚线框是空闲槽位。

批处理方式也可以改进。现在我们会一直等到**所有**序列都完成，这意味着生成较长的序列会拖住短序列。我们来把队列改成动态的。

在任意一步，只要某条序列结束，就把它移出队列，再补进一条新序列。

落到代码上，请求会进进出出，所以需要给每个请求分配一个“槽位”来保存自己的 KV 缓存。

```diff
 @dataclass
 class BatchMeta:
     lengths: torch.Tensor
+    slot_ids: torch.Tensor
     positions: torch.Tensor
```

引擎会记录哪些 KV 槽位可用。
```diff
 def __init__(self, model: Model, n_batch=8, max_len=2048):
     self.n_batch = n_batch
     self.max_len = max_len
     self.model = model
-    self.waiting_queue: list[Request] = []
+    self.waiting_queue: deque[Request] = deque()
     self.running: list[RunningReq] = []
+    self.free_kv_slots = [i for i in range(n_batch)]
     self.cache = model.alloc_cache(n_batch, max_len)
     self.prefill = False
```

接纳请求时，给它分配一个空闲 KV 槽位，并标记它需要预填充。
```python
while self.waiting_queue and len(self.running) < self.n_batch:
    r = self.waiting_queue.popleft()
    new = RunningReq(
        r.req_id,
        list(r.prompt_ids),
        r.max_tokens,
        self.model.eos_token_ids,
        self.free_kv_slots.pop(),
    )
    to_prefill.append(new)
    self.running.append(new)
```

处理完这些 token 后，执行下面的逻辑。
```diff
-for req, t in zip(self.running, next_toks):
-    if req.done:
-        continue  # finished rows still ride along in the batch, but stay silent
+for req, t in next_toks:
     req.toks.append(t)
     req.generated += 1
+
+    if req.done:
+        self.free_kv_slots.append(req.slot)
     toks.append(TokenEvent(req.req_id, t, req.done))

+self.running = [r for r in self.running if not r.done]
```

**代码注释译文**　已完成的行仍留在批次里，但不再输出。

由于不用再等整个批次结束，TTFT 的 p50 从 2241 ms 降到 57 ms，快了 39 倍。E2E 的 p50（3740 ms 降到 1622 ms）和最大 TPS（150 升到 224）也有类似改善。TPOT 基本不变，因为我们改的只是调度方式，引擎每一步所做的计算还是一样。

代价是 ITL 的 p99 升高了，从 22.8 ms 升到 75.9 ms。新请求的预填充会造成延迟尖峰，让所有正在解码的请求停下来，下一节就来解决这个问题。

代码版本为 `rung-03-continuous`（与上一版 `rung-02-kv-cache` 对比）。

## 5. 分块预填充 {#chunked-prefill}

现在接纳请求时，我们会一次预填充整个提示词，所以批处理策略看起来更像下图。

![不分块的预填充会阻塞每一条正在解码的序列。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-05.png)

不分块的预填充会阻塞每一条正在解码的序列。灰色斜线框表示停顿等待。第 4 步接纳 S5、第 6 步接纳 S6 和 S7 时，其他仍在生成的序列都得等。

如何安排预填充和解码，取决于**调度策略**。这里我们沿用 vLLM 的策略，设置一个 `token_budget`，表示这一步能处理多少个 token。对每个解码请求，每一步都只需要 1 个 token 的预算，因为之前的 token 已经缓存，无须重新处理。预填充所需的预算则是还没进入 KV 缓存的 token 数。

我们优先安排所有解码请求，再用剩余的 `token_budget` 做预填充。由于解码受显存带宽限制，在一定范围内，预填充可以“免费搭车”。

现在，一个请求的预填充可能只做了一部分，所以需要记住已经处理了多少个 token。我们用 `num_computed` 保存已预填充的 token 数。注意，对所有处于解码阶段的请求，都有 `toks - num_computed = 1`，也就是序列的 token 数减去已计算的 token 数等于 1。

```diff
 @dataclass
 class RunningReq:
     req_id: int
     toks: list[int]
     max_tokens: int
     eos_ids: frozenset[int]
     slot: int
     generated: int = 0
+    num_computed: int = 0
```

我们加上一个核心循环，检查还有多少“预算”。
```diff
+while prefill_list and budget > 0:
+    req = prefill_list.popleft()
+    wants = len(req.toks) - req.num_computed
+    b = min(budget, wants)
+    to_prefill.append((req, b))
+    budget -= b
```

这样，ITL 的 p99 就从 75.9 ms 降到了 65.7 ms。代价是 TTFT 的 p50 略有增加，从 57 ms 升到 75.1 ms。我们没有立刻预填充完整条序列，所以长序列要等好几个步骤才会拿到第一个 token。

代码版本为 `rung-04-chunked`（与上一版 `rung-03-continuous` 对比）。

## 6. FlashAttention {#flash-attention}

现在，我们的注意力实现会在显存中显式生成一个 n × n 矩阵。这有两个问题。
1. GPU 做 softmax 这类运算时，需要把这个大矩阵搬进、搬出 HBM（显存），搬运很慢。
2. 矩阵占用 O(n²) 空间。为了避免推理时显存耗尽（OOM），运行模型要预留大量空闲显存，能分给 KV 缓存的空间就小了。

![每个查询都要和每个键计算注意力分数。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-06.png)

每个查询都要和每个键计算注意力分数。红色表示预填充，蓝色表示解码。每行应用 softmax，再按值向量加权，结果送往下一层。

我们会用 **[FlashAttention](https://arxiv.org/abs/2205.14135)** 这样的高效注意力内核。FlashAttention 的核心优化是把 Q、K、V 切成小块，在同一个融合内核中通过片上 SRAM 处理，这样 n × n 的矩阵就不用写入 HBM 或显存。让这件事成为可能的是在线 softmax，也叫增量 softmax。如果能给 softmax 的每一行设置一个“累加器”，每算出一个元素就更新累加器，再丢掉这个元素，内存占用就能从 O(n²) 降到 O(n)，每行只需一个累加器。

难的是在线 softmax 怎么算。要让 softmax 的数值稳定，就得减去最大值，以防溢出。

![第 i 项的 softmax 等于 exp(xᵢ − max(x)) 除以所有 exp(xⱼ − max(x)) 之和。](https://yangyang233333.github.io/images/llm-engine-zh/stable-softmax.png)

可没看完整条序列，我们并不知道这个最大值！

可以换一种算法。
1. 保存到目前为止的最大值，以及当前的分母。
2. 每读到一个新元素，就求出新的最大值，把原分母乘以 e^(旧最大值 − 新最大值)，调整到新的尺度。

把式子展开，就能看清它为什么成立。

![把按旧最大值计算的三个指数项之和乘以 exp(旧最大值 − 新最大值)，展开后旧最大值相消，得到按新最大值计算的同一组三项之和。](https://yangyang233333.github.io/images/llm-engine-zh/running-denominator.png)

但要算分子，难道不还是要为这一行的每个元素保留一个值吗？再想想，注意力会把每个 softmax 值乘以它对应的值向量，于是就有了下面的等式。

![各 softmax 权重与相应 V 向量的乘积之和，等于 Σᵢ exp(xᵢ − max(x)) Vᵢ 除以 Σⱼ exp(xⱼ − max(x))。](https://yangyang233333.github.io/images/llm-engine-zh/weighted-numerator.png)

这项求和里也有一个最大值，所以可以沿用刚才的办法，对它做同样的缩放。〔原注 8〕

> **原注 8**　这正是 FlashAttention 的分块计算能够成立的原因。每来一个新块，都可以重新缩放之前块的 softmax 结果，于是 Q、K、V 就能在一个融合内核里流经片上 SRAM，n × n 的分数矩阵始终不用写入 HBM（[Dao 等，2022](https://arxiv.org/abs/2205.14135)）。[FlashAttention-2](https://arxiv.org/abs/2307.08691) 进一步改进了工作划分，减少矩阵乘法之外的浮点运算，沿序列长度并行，并更好地在 warp 之间分配工作。对于解码，[Flash-Decoding](https://crfm.stanford.edu/2023/10/12/flashdecoding.html)（Dao、Haziza、Massa 和 Sizov，2023）把 KV 序列拆给多个线程块处理。

用在线 softmax，我们可以一次计算一个值，更新累加器后就把这个值丢掉。也就是说，完整 n × n 矩阵中的每个元素仍然都要计算，只是不用把整个矩阵存进内存。

我们用 [FlashInfer](https://github.com/flashinfer-ai/flashinfer) 提供的内核。

### 1. 不规则张量 {#ragged-tensors}

在深入实现之前，我们得先把相关数据都改用**不规则张量**（ragged tensor）表示。〔原注 6〕

> **原注 6**　也称为压缩稀疏行（CSR）布局。

![对比用填充对齐的批次与不规则的 CSR 布局。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-07.png)

对比用填充对齐的批次与不规则的 CSR 布局。左侧是填充到形状 [B, max_len] 的张量。右侧按 r0 到 r3 拼接数据，指针数组 [0, 3, 4, 9, 11] 给出各段边界。

不规则张量分两部分存储，一部分是“指针”列表，一部分是数据。第 i 个“指针”给出第 i 段数据在数据列表中的起点。第 i + 1 个指针给出第 i 段数据的终点，不包含这个位置。换句话说，`data_ptr` 记录了每段数据的范围。

这种布局很合适，因为不必把长短不一的序列填充到一样长再装进张量，能省下内存。许多注意力内核都采用这种布局，FlashInfer 的内核也一样。

---

```diff
+indptr = torch.nn.functional.pad(meta.lengths.cumsum(0), (1, 0)).int()
+paged_kv_indptr = torch.arange(len(meta.slot_ids) + 1).int()
+paged_kv_indices = meta.slot_ids.int()
+last_page_lens = (meta.positions[:, 0] + meta.lengths).int()
+self.prefill_wrapper.plan(
+    indptr,
+    paged_kv_indptr,
+    paged_kv_indices,
+    last_page_lens,
+    self.cfg.num_attention_heads,
+    self.cfg.num_key_value_heads,
+    self.cfg.head_dim,
+    kv_cache.k.shape[3],
+    causal=True,
+    q_data_type=self.embed_tokens.weight.dtype,
+)
```

FlashInfer 要求先调用 `plan()`，传入 `indptr`（`input_ids` 这个不规则张量里的指针部分），以及一个标明 `paged_kv` 存放位置的不规则张量。〔原注 11〕目前，每个槽位都只对应一个大小为 `max_len` 的巨页，稍后我们再把它拆成真正的小页。

> **原注 11**　这是因为 FlashInfer 需要掌握各条序列的长度，才能为 GPU 制定负载均衡的执行计划。

```diff
+rows = meta.slot_ids.repeat_interleave(meta.lengths)
+k_cache[rows, :, positions] = k_rope
+v_cache[rows, :, positions] = v_head
+
+out = prefill_wrapper.run(q_rope, (k_cache, v_cache))  # (N, qh, hd)
```

数据存进 KV 缓存以后，只要在缓存上调用 FlashInfer 的内核，就能得到输出值。

新的注意力内核，加上去掉填充，让预填充更快了，在线服务的 TTFT p99 从 191 ms 降到 72.6 ms。

不规则张量和进一步优化的内核也让解码受益。TPOT 的 p50 从 18.1 ms 降到 10.6 ms，p99 从 29.4 ms 降到 12.1 ms。算出一个 token 的时间缩短了，E2E、最大 TPS 和 ITL 也随之改善。

代码版本为 `rung-05-flash-attn`（与上一版 `rung-04-chunked` 对比）。

## 7. 分页 KV 缓存 {#paged-kv-cache}

目前的 KV 缓存按一个固定的序列长度分配到最大容量。这样做虽然正确，效率却不高，因为大多数请求都达不到最大上下文长度。

![连续分配 KV 缓存会留下碎片，分页分配的块能装进这些空间。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-08.png)

连续分配 KV 缓存会留下碎片，分页分配的块能装进这些空间。连续分配时，A 到 D 的缓存之间虽有空隙，却容不下新缓存。分页后，新请求所需的四页可以分别放进这些空隙。

我们需要一种动态分配 KV 缓存的方法。如果沿用连续的大块内存，就得动态调整大小，从而产生碎片。我们改用小页存储，一份完整的 KV 缓存由许多小页组成。〔原注 2〕只分配请求实际用到的页，无须**超额预留**，同一时间就能容纳更多请求。这样也更容易跨请求复用 KV，稍后会讲到，这叫前缀缓存。

> **原注 2**　这个思路来自操作系统的虚拟内存。引擎用一张表把每个请求的逻辑 KV 位置映射到块，就像页表把虚拟页映射到物理内存一样（[Kwon 等，2023](https://arxiv.org/abs/2309.06180)）。

我们改变 KV 缓存张量的形状。
```diff
+@dataclass
+class PagedKVCache:
+    kv: torch.Tensor  # (layers, num_blocks, 2, num_kv_heads, block_size, head_dim)
+
+    @classmethod
+    def alloc(
+        cls, layers, num_pages, num_kv_heads, page_size, head_dim, device, dtype
+    ) -> Self:
+        return cls(
+            torch.zeros(
+                (layers, num_pages, 2, num_kv_heads, page_size, head_dim),
+                dtype=dtype,
+                device=device,
+            )
+        )
```

引入更复杂的分页机制后，注意力所需的许多元数据得由引擎来计算。
```diff
 @dataclass
 class BatchMeta:
     lengths: torch.Tensor
-    slot_ids: torch.Tensor
+    paged_kv_indptr: torch.Tensor
+    paged_kv_indices: torch.Tensor
+    slot_mappings: torch.Tensor
     positions: torch.Tensor
+    indptr: torch.Tensor
+    last_page_lens: torch.Tensor
+    page_size: int
```

现在，引擎要做三件事。
1. 接纳请求时分配 KV 缓存。
2. 请求完成时释放缓存。
3. 空间不足时执行**抢占**。

在这个引擎里，抢占意味着把请求送回等待队列，等空间足够时重新做预填充。

```python
# 1) admission: only admit if the prompt's pages fit
while self.waiting_queue:
    r = self.waiting_queue[0]
    num_pages_needed = ceil((len(r.prompt_ids)) / self.page_size)
    # keep one free page per running request, so each can cross its next
    # page boundary before anyone needs preempting
    reserve = len(self.running)
    if num_pages_needed + reserve <= len(self.free_kv_slots):
        new = RunningReq(
            r.req_id,
            list(r.prompt_ids),
            r.max_tokens,
            self.model.eos_token_ids,
            [self.free_kv_slots.popleft() for _ in range(num_pages_needed)],
        )
        self.running.append(new)
        self.waiting_queue.popleft()
    else:
        break
```

**代码注释译文**　接纳请求时，只有放得下提示词需要的所有页才接纳。为每个运行中的请求留一张空闲页，这样它们都能先越过下一个页边界，再考虑是否需要抢占。

```python
# 2) completion: give the pages back
if req.done:
    self.free_kv_slots.extend(req.pages_idx)
```

**代码注释译文**　请求完成后归还所占的页。

```python
# 3) a decode crossing into a new page, with no free page left: preempt
if len(r.toks) > self.page_size * len(r.pages_idx):
    if self.free_kv_slots:
        r.pages_idx.append(self.free_kv_slots.popleft())
    else:
        # find the last
        idx = -1
        while self.running[idx].req_id in preempted:
            idx -= 1
        to_preempt = self.running[idx]

        self.free_kv_slots.extend(to_preempt.pages_idx)
        self.waiting_queue.appendleft(
            Request(
                to_preempt.req_id,
                to_preempt.toks,
                to_preempt.max_tokens - to_preempt.generated,
                -1,
            )
        )
        preempted.add(to_preempt.req_id)
        if to_preempt.req_id == r.req_id:
            # self preemption
            break
        else:
            r.pages_idx.append(self.free_kv_slots.popleft())
```

**代码注释译文**　解码跨入新页却没有空闲页时，执行抢占。找到最后一个符合条件的请求。此处是自我抢占。

现在，用同样多的内存，引擎能处理更多并发请求。以前我们固定 `n_batch=8`，并按完整的 `max_len=2048` 预留 KV 缓存，这些空间很少能用满。分页 KV 缓存让每个请求占用的内存随实际需要变化。这样，最大 TPS 从 577 tok/s 提高到 1315 tok/s，其他指标基本不变。

代码版本为 `rung-06-paged`（与上一版 `rung-05-flash-attn` 对比）。

## 8. 前缀缓存 {#prefix-caching}

对一个给定的 token，它的 KV 只依赖它前面的 token，因此两段提示词只要前缀相同，这段前缀对应的 KV 也相同。这样一来，我们就能找出请求间的共同前缀，让它们共享这部分 KV 缓存。

![前缀缓存以完整的块为单位构建哈希链。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-09.png)

前缀缓存以完整的块为单位构建哈希链。每块四个 token。第 0 块从空的前序哈希起算，第 1、2 块分别接续 h0、h1。第 3 块只有两个 token，没有填满，不计算哈希。

我们采用 vLLM 风格的哈希前缀查找。〔原注 5〕每个块的哈希由前一个块的哈希和当前块的 token ID 一起算出。接纳请求时，用同样的方式计算它的块哈希，找出最长的匹配前缀，把这段前缀标记为已计算，直接复用这些块，省去重算。

> **原注 5**　SGLang 则把缓存的前缀放在[基数树](https://en.wikipedia.org/wiki/Radix_tree)里（RadixAttention，[Zheng 等，2023](https://arxiv.org/abs/2312.07104)）。这使得它可以按 token 粒度，而不只按块粒度匹配前缀，也能利用树结构制定调度策略。

还没有 100% 填满的块不参与匹配，因为后续可能还要继续写入。

![块池中的引用计数与空闲队列。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-10.png)

块池中的引用计数与空闲队列。上排是使用中的块，下排是从队首到队尾的空闲队列。新分配从队首取块，缓存命中时引用计数从 0 升到 1，释放时从 1 降到 0 并回到队尾。

一个块可能被多个请求共享，所以我们用引用计数。还有一个细节，我们用双端队列管理空闲块。一个已使用的块变为空闲时（引用计数降为 0），就把它放到空闲队列末尾。需要新块时，从队首弹出一个。这样，最近请求留下的缓存能多“热”一会儿，很适合多轮对话、智能体等场景。

```diff
+@dataclass
+class Block:
+    hash: int
+    block_idx: int
+    ref_count: int
+
 @dataclass
 class RunningReq:
     req_id: int
     toks: list[int]
     max_tokens: int
     eos_ids: frozenset[int]
-    pages_idx: list[int]
+    pages: list[Block]
     generated: int = 0
     num_computed: int = 0
```

我们用字典保存一个查找块的索引。
```diff
+self.hash_to_blocks = {}
```

下面是这套哈希方案的代码。
```python
# (after the forward, for each page that just filled up)
# hash the blocks
for i in range(
    req.num_computed // self.page_size,
    (req.num_computed + b) // self.page_size,
):
    # starting block
    prev_hash = None
    if i > 0:
        prev_hash = req.pages[i - 1].hash

    h = hash(
        (
            prev_hash,
            tuple(
                req.toks[i * self.page_size : (i + 1) * self.page_size]
            ),
        )
    )
    req.pages[i].hash = h

    # keep the first block registered for h; a later duplicate stays private
    self.hash_to_blocks.setdefault(h, req.pages[i])
```

**代码注释译文**　前向传播后，给每个刚写满的页计算块哈希。从起始块开始。h 只登记第一个块，后来出现的重复块仍归各自请求私有。

现在，匹配一旦命中，空闲队列里的任意位置都可能要移除一个块。我们把空闲队列改成支持在 O(1) 时间内从任意位置删除。
```diff
-self.free_kv_slots = deque(range(num_pages))
+self.free_kv_slots = OrderedDict(
+    {i: Block(None, i, 0) for i in range(num_pages)}
+)
```

接纳请求时，先对序列计算哈希，用贪心方式找出最长匹配前缀，复用对应的块，并将各块的引用计数加 1。如果这一步要把某个块从空闲队列中取出，就要专门处理这种情况。
```python
# greedy match
prev_hash = None
for i in range((len(r.prompt_ids) - 1) // self.page_size):
    t = r.prompt_ids[i * self.page_size : (i + 1) * self.page_size]
    h = hash((prev_hash, tuple(t)))
    prev_hash = h
    if h in self.hash_to_blocks:
        b = self.hash_to_blocks[h]
        pages.append(b)
        if b.ref_count == 0:
            del self.free_kv_slots[b.block_idx]
        num_pages_needed -= 1
        num_computed += self.page_size
        b.ref_count += 1

    else:
        break

for _ in range(num_pages_needed):
    _, blk = self.free_kv_slots.popitem(last=False)
    # only drop the map entry if it points to this block (a duplicate copy
    # of the same prefix shares the hash but isn't the registered one)
    if self.hash_to_blocks.get(blk.hash) is blk:
        del self.hash_to_blocks[blk.hash]
    blk.hash = None
    blk.ref_count += 1
    pages.append(blk)
```

**代码注释译文**　贪心匹配。只有映射项指向当前块时才删除它。同一前缀的副本拥有相同哈希，但并非登记的那个块。

请求完成时，把块的引用计数减 1。计数降为 0 时需要特别处理，因为这个块又空闲了。
```diff
 if req.done:
-    self.free_kv_slots.extend(req.pages_idx)
+    for blk in reversed(req.pages):
+        blk.ref_count -= 1
+        if blk.ref_count == 0:
+            self.free_kv_slots[blk.block_idx] = blk
```

我们专门为此设计一个共享前缀的基准测试，这种负载很像现实里的多轮对话和系统提示词。在这个新负载下，TTFT 的 p50 从 47 ms 降到 17.8 ms，p99 从 98 ms 降到 31 ms。

代码版本为 `rung-07-prefix`（与上一版 `rung-06-paged` 对比）。

## 9. CUDA Graphs {#cuda-graphs}

![对比即时执行时逐个启动内核和重放一张 CUDA 图。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-11.png)

对比即时执行时逐个启动内核和重放一张 CUDA 图。即时执行为 8.9 ms。CPU 逐个启动内核，GPU 在归一化、Q、K、V、RoPE、注意力、输出投影和 MLP 等操作之间出现空闲，整套过程重复 28 层。CUDA 图为 6.7 ms，CPU 启动整张图后等待。

现在我们采用**即时执行（eager）**模式，也就是说，PyTorch 代码一步步地把内核放入队列。问题在于，准备和启动内核花的时间，比 GPU 真正执行内核还长！于是性能**受这部分开销限制**，GPU 只好闲着等下一条指令。

CUDA Graphs 可以解决这个问题。可以把一系列内核启动记录下来，之后直接重放，CPU 无须再为这些内核逐一做准备。唯一的约束是，所有东西都得和录制时一样，包括 GPU 缓冲区、缓冲区大小、内核等。在我们的实现里，这些限制使它只适用于解码，因为解码输入的形状保持一致，每个请求一个 token。

缓冲区大小必须相同，所以我们分别以 1、2、4、8、16、32 和 64 的批大小录图。随后找一张批大小最接近、又装得下当前输入的图，把输入填充到那个大小，再重放它。填充行会写到预留的“哑”KV 缓存页，因此不会碰到真实请求的缓存。

有个地方要注意。我们的策略允许预填充和解码混在一起，只要出现混合批次，这张图就处理不了。〔原注 4〕

> **原注 4**　vLLM 有几种办法绕过这个问题。它可以为注意力以外的所有操作录制分段图，因为这些操作都按 token 执行，段与段之间的注意力走即时执行。也可以把注意力一起录进完整的图，这取决于注意力后端，例如 FlashAttention3。SGLang 的调度器默认不混合预填充和解码，因此避开了这个问题，但可以用 `--enable-mixed-chunk` 改变这个行为（感谢 Reese 指出这一点！）。

我们按最大的批大小一次性分配静态 GPU 缓冲区，用来存输入 ID、位置、槽位映射和页表。每一步都把这一批的数据复制进去，因为一张图只能从录制时的那些地址读数据。

我们写一个函数来录制解码图。
```python
for b in reversed(self.buckets):
    decode = BatchDecodeWithPagedKVCacheWrapper(
        self.ws,
        kv_layout="HND",
        use_cuda_graph=True,
        use_tensor_cores=True,
        paged_kv_indptr_buffer=self.data.paged_kv_indptr_gpu[: b + 1],
        paged_kv_indices_buffer=self.data.paged_kv_indices_gpu,
        paged_kv_last_page_len_buffer=self.data.last_page_lens_gpu[:b],
    )

    # meta = a dummy batch of b decodes
    meta_gpu = self.data.view(meta, b)
    decode.plan(...)

    with torch.inference_mode():
        # warmup:
        for _ in range(3):
            self.net(self.data.input_ids_gpu[:b], meta_gpu, kv_cache, decode)

        g = torch.cuda.CUDAGraph()
        with torch.cuda.graph(g, pool=mem_pool):
            out = self.net(
                self.data.input_ids_gpu[:b], meta_gpu, kv_cache, decode
            )

    output[b] = (decode, g, out)
```

**代码注释译文**　meta 是一批由 b 个解码请求组成的占位数据。先预热。

我们允许给纯解码请求做填充，并为解码请求查找可用的图。
```diff
 self.free_kv_slots = OrderedDict(
-    {i: Block(None, i, 0) for i in range(num_pages)}
+    # page 0 is the dummy page the CUDA graphs' padding rows write into
+    {i: Block(None, i, 0) for i in range(1, num_pages)}
 )
```

**代码注释译文**　第 0 页是 CUDA 图中填充行写入的哑页。

```python
if nt == b and nt <= self.max_buckets:
    # we can replay a graph

    # find max graph we can calc
    pad_buckets = self.buckets[bisect_left(self.buckets, nt)]
    return self.replay_graph(input_ids, meta, kv_cache, pad_buckets)

else:
    # eager mode
```

**代码注释译文**　可以重放图。找到可用于计算的图规模。这里走即时执行。

```python
def replay_graph(self, input_ids, meta, kv_cache, pad_to):
    nt = input_ids.shape[0]
    self.data.view(meta, pad_to)  # copy this batch into the static buffers
    self.data.input_ids_gpu[:nt].copy_(input_ids)

    (decode_wrapper, g, out) = self.graphs[pad_to]
    # pad indptr / indices / last_page_lens so rows nt..pad_to point at the dummy page
    decode_wrapper.plan(...)

    g.replay()
    return out[:nt]
```

**代码注释译文**　把当前批次复制进静态缓冲区。填充 indptr、indices 和 last_page_lens，让 nt 到 pad_to 范围内的填充行指向哑页。

这里优化的是解码步，所以主要影响 TPOT，其 p50 从 9.6 ms 降到 6.7 ms（下降 30%）。随之改善的还有 ITL（p99 从 23.3 ms 降到 17.1 ms）、E2E 和最大 TPS。

代码版本为 `rung-08-graphs`（与上一版 `rung-07-prefix` 对比）。

## 10. 重叠调度 {#overlap-scheduling}

![重叠调度让 CPU 提前一步工作。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-12.png)

重叠调度让 CPU 提前一步工作。无重叠时，CPU 启动图的间隙里 GPU 闲置。有重叠时，GPU 执行第 n 步，CPU 已经发起第 n + 1 步，之后再处理第 n 步的结果。

目前，代码先做一次前向传播，等 GPU 完成，追加生成的 token，再重复这个过程。等待 GPU 会浪费时间。在这段时间里，CPU 可以做自己的计算，比如规划注意力内核、整理缓冲区，并把第 n + 1 步排入队列。

这能减少“气泡”，也就是 GPU 等 CPU 时留下的空闲间隙。

这样做有一个后果。我们处理第 n 步的结果时，可能才发现请求已经结束，可第 n + 1 步的内核已经启动了！这会浪费一点计算，不过输出序列通常很长，多算一个 token 影响不大。我们可以安全地丢弃它。

这需要把代码重构成下面的样子。
```python
def step():
    new = schedule()             # build + launch step N+1, don't wait for it
    out = []
    if in_flight is not None:
        out = process(*in_flight)  # wait for step N, append its tokens
    in_flight = new
    return out

def schedule():
    admit, pick decodes + prefill chunks (counting num_scheduled as already done)
    input_ids = known tokens from CPU, placeholders for tokens step N hasn't returned
    fill placeholders on the GPU from step N's argmax
    out = model.forward(input_ids, meta, cache)    # async
    next_gpu = out.argmax(-1)                     # stays on GPU for step N+2
    next_cpu = copy next_gpu to CPU (non_blocking) + record an event
    return to_process, next_gpu, next_cpu, event

def process(to_process, next_gpu, next_cpu, event):
    event.synchronize()                           # waits for N only
    append tokens, hash full pages, free finished requests
```

**伪代码和注释译文**　构造并启动第 N + 1 步，无须等它结束。等待第 N 步，追加它生成的 token。接纳请求，选择解码请求和预填充块，把 num_scheduled 计入已完成量。输入由 CPU 上已知的 token，以及第 N 步尚未返回的 token 的占位符组成。在 GPU 上用第 N 步的 argmax 结果填入占位符。异步执行前向传播。结果留在 GPU 上，供第 N + 2 步使用。以非阻塞方式把 next_gpu 复制到 CPU，再记录一个事件。仅等待第 N 步。追加 token、计算满页的哈希、释放已完成的请求。

每个请求还会记录 `num_scheduled`（已经发起计算、但结果还没处理的 token 数），这样调度器就会把在途工作算作已完成。棘手之处在于，第 N + 1 步的输入包含第 N 步尚未产出的 token。我们先留出占位符，再直接在 GPU 上用第 N 步的 argmax 结果填进去。

```python
row_of = {}
if self.in_flight is not None:
    prev_batch = self.in_flight[0]  # to_process
    row_of = {r.req_id: j for j, (r, b) in enumerate(prev_batch)}

if to_process:
    ids, dst, src = [], [], []
    for x, b in to_process:
        start = x.num_computed + x.num_scheduled - b
        if start < len(x.toks):
            ids.extend(x.toks[start : start + b])  # known, from the CPU
        else:
            dst.append(len(ids))  # flat position in the packed input
            src.append(row_of[x.req_id])  # r's row in N
            ids.append(0)  # placeholder

    # pinned + non_blocking: a blocking copy would wait for step N to finish
    ids_gpu = torch.tensor(ids).pin_memory().to(self.device, non_blocking=True)
    if dst:
        dst_gpu = (
            torch.tensor(dst).pin_memory().to(self.device, non_blocking=True)
        )
        src_gpu = (
            torch.tensor(src).pin_memory().to(self.device, non_blocking=True)
        )
        ids_gpu[dst_gpu] = self.in_flight[1][src_gpu]
```

**代码注释译文**　取出上一批待处理项 to_process。已知的 token 来自 CPU。记录在打包输入中的一维位置。记录请求 r 在第 N 步所在的行。填入占位符。使用锁页内存和非阻塞复制。阻塞复制会等到第 N 步结束。

效果没有我预期的那么大，可能是因为 CUDA 图已经帮了不少忙。也可能是解码步太短，没法把重叠调度的好处发挥出来，这大概和我们用的是一个很小的 0.6B 模型有关。

不过在有负载时（每秒 8 个请求，共享前缀），ITL 的 p99 从 16.2 ms 降到 12.3 ms，TPOT 的 p99 从 9.2 ms 降到 8.3 ms。可能是因为负载上来后，更多步骤会把预填充和解码混在一起。这些步骤走即时执行（用不上 CUDA 图），调度工作更多，每一步可通过重叠执行掩盖的 CPU 时间也更多。

这项收益也有代价。TTFT 变差了，在主基准测试中，p99 从 66.7 ms 升到 75.8 ms，在共享前缀测试中，p50 从 17.0 ms 升到 22.4 ms。

代码版本为 `rung-09-overlap`（与上一版 `rung-08-graphs` 对比）。

## 11. torch.compile {#torchcompile}

在 PyTorch 的即时执行模式下，每个操作都单独运行内核，反复读写 HBM。`torch.compile()` 可以把这些内核**融合**在一起〔原注 9〕，把多次往返减为一次。

> **原注 9**　TorchInductor 是 `torch.compile` 的默认后端，会为融合后的操作生成在 GPU 上执行的 [Triton](https://triton-lang.org/main/index.html) 内核。

![内核融合减少了往返显存的次数。](https://yangyang233333.github.io/images/llm-engine-zh/scheduler-15.png)

内核融合减少了往返显存的次数。图中 Memory 表示显存，Compute 表示计算。

[Horace He 的《从第一性原理出发，让深度学习飞快运转》](https://horace.io/brrr_intro.html)

编译只需一行代码。
```python
self.net.forward = torch.compile(self.net.forward, dynamic=True)
```

对注意力计算里一些并非 PyTorch 原生的步骤，我们禁用优化。〔原注 10〕

> **原注 10**　PyTorch 的优化会把原本就地写入 KV 的操作变成先复制、再更新、最后复制回去。

```py
@torch.compiler.disable
def _write_kv_and_attend(meta, kv_cache, k_rope, v_head, q_rope, wrapper):
    page_idx = meta.slot_mappings // meta.page_size
    offset_idx = meta.slot_mappings % meta.page_size
    kv_cache[page_idx, 0, :, offset_idx] = k_rope
    kv_cache[page_idx, 1, :, offset_idx] = v_head
    return wrapper.run(q_rope, kv_cache)
```

我们还手动快速试了几组参数。影响最大的是把 `token_budget` 从 512 提到 2048。大量请求同时到达时，每一步就能为更多请求做预填充。我们也把 `num_pages` 从 2048 加到 4096，足够整个基准测试使用，并把 CUDA 图录制到批大小 128。

在每秒 1.8 个请求时，几乎全部收益都来自编译。单靠编译，TPOT 的 p50 就从 6.1 ms 降到 4.6 ms，TTFT 的 p50 从 39 ms 降到 27 ms，调参几乎不影响这两个数。调参倒是在最大负载下有用。仅编译就让最大 TPS 从 1451 提到 1911，调参再把它推到 2143。两者加起来，我们的吞吐量就和 vLLM 很接近了。

代码版本为 `rung-10-compile`（与上一版 `rung-09-overlap` 对比）。

## 12. 最终结果 {#final-results}

文末介绍的 serve 基准测试中，同时在途的请求大约只有一个，所以我也把到达速率从每秒 1 个请求一直测到每秒 16 个。低负载时，我们比另外两个引擎每个 token 慢 0.3 到 0.5 ms。随着批次变大，开销被分摊到更多 token 上。到每秒 8 个请求时，我们就领先 vLLM 了，和 SGLang 的差距也保持在约 6% 以内。

![不同负载下，TPOT 随请求到达速率的变化。](https://yangyang233333.github.io/images/llm-engine-zh/sweep.png)

不同负载下，TPOT 随请求到达速率的变化。纵轴为每个输出 token 耗时的 p50，刻度从 3 ms 起。横轴为每秒到达的请求数。蓝线是我们的引擎，橙线是 vLLM，绿线是 SGLang。

## 13. 结语 {#conclusion}

从 KV 缓存版本往后，经过八步优化，我们在最大负载下的 tok/s 提高到了大约原来的 14 倍（从 150 到 2143），TTFT 的 p50 从 2241 ms 降到 24 ms。

TPOT 的大幅改善主要来自内核和引擎本身的工作，而 TTFT 和 ITL 通常更多取决于调度决策。在同一张 3060 上，我们的吞吐量目前约为 vLLM 的 98%。以后我们会试试推测解码等技术，也可能用更大的模型和 GPU 来测试这个引擎，那就需要用到各种跨 GPU 的并行技术了。

把这些优化一级一级做出来很有意思。概念很简单，难的是决定服务在负载下应该怎么运行。要想出平均延迟和吞吐量都很漂亮、却会因为请求饥饿而出现**糟糕**长尾的策略，实在太容易了。

这篇文章我写得很开心，也希望你读完能从中学到点东西 :)

## 14. 致谢 {#acknowledgements}

感谢 Ian 和 Daniel 帮我通读了这篇文章的初稿。

## 参考资料 {#resources}

- [Karpathy 讲 GPT 的视频](https://www.youtube.com/watch?v=kCc8FmEb1nY)，实现 Transformer 时我常看这份资料。
- 所有配图都用 [Excalidraw](https://excalidraw.com/) 绘制。
- [《剖析 vLLM》](https://www.aleksagordic.com/blog/vllm)，介绍了 vLLM 工作原理的细节。
- 关于 Qwen 的架构，可读 [《Attention Is All You Need》](https://arxiv.org/abs/1706.03762)、[《RoFormer：旋转位置嵌入（RoPE）》](https://arxiv.org/abs/2104.09864)、[《GQA：分组查询注意力》](https://arxiv.org/abs/2305.13245)以及 [Hugging Face 博客的《设计位置编码》](https://huggingface.co/blog/designing-positional-encoding)。
- [Nano vLLM](https://github.com/GeeeekExplorer/nano-vllm)，给了我做这个项目的灵感。

## 15. 附录：完整结果 {#appendix-full-results}

**在线服务测试。随机提示词，每秒 1.8 个请求，另列最大 TPS**（延迟单位为 ms，每格依次为 p50 / p90 / p99）。

| 实现版本 | [TTFT](https://yangyang233333.github.io/images/llm-engine-zh/ttft.png) | [TPOT](https://yangyang233333.github.io/images/llm-engine-zh/tpot.png) | [ITL](https://yangyang233333.github.io/images/llm-engine-zh/itl.png) | [E2E](https://yangyang233333.github.io/images/llm-engine-zh/e2e.png) | [最大 TPS](https://yangyang233333.github.io/images/llm-engine-zh/tps.png) |
| ------------------ | ---------------------- | ------------------- | ------------------- | -------------------- | ------------------- |
| 朴素实现 | （太慢，未统计） | （太慢，未统计） | （太慢，未统计） | （太慢，未统计） | （太慢，未统计） |
| KV 缓存 | 2241 / 4767 / 7589 | 18.1 / 21.5 / 29.1 | 18.1 / 21.5 / 22.8 | 3740 / 7422 / 9642 | 150 |
| 连续批处理 | 57.2 / 97.6 / 184 | 17.9 / 23.9 / 28.9 | 16.1 / 24.4 / 75.9 | 1622 / 3852 / 4640 | 224 |
| 分块预填充 | 75.1 / 143 / 191 | 18.1 / 24.2 / 29.4 | 16.4 / 25.4 / 65.7 | 1616 / 3863 / 4582 | 222 |
| FlashAttention | 42.1 / 61.1 / 72.6 | 10.6 / 11.3 / 12.1 | 10.2 / 11.6 / 26.4 | 884 / 2169 / 2454 | 577 |
| 分页 | 41.0 / 59.7 / 70.2 | 9.6 / 10.8 / 12.0 | 9.0 / 10.7 / 23.1 | 808 / 1924 / 2144 | 1315 |
| 前缀缓存 | 41.4 / 59.9 / 70.7 | 9.6 / 10.3 / 11.2 | 9.2 / 10.7 / 23.3 | 858 / 1974 / 2232 | 1296 |
| CUDA 图 | 40.4 / 56.9 / 66.7 | 6.7 / 7.4 / 8.7 | 6.5 / 6.9 / 17.1 | 588 / 1403 / 1635 | 1380 |
| 重叠调度 | 39.1 / 61.0 / 75.8 | 6.1 / 6.8 / 7.2 | 6.0 / 6.3 / 16.3 | 550 / 1299 / 1506 | 1451 |
| 编译并调参 | 24.1 / 33.5 / 48.1 | 4.7 / 5.3 / 5.9 | 4.5 / 4.9 / 8.8 | 428 / 975 / 1149 | 2143 |
| vLLM | 24.9 / 34.9 / 46.0 | 4.2 / 4.6 / 4.8 | 4.3 / 4.6 / 5.2 | 381 / 908 / 1039 | 2176 |
| SGLang | 24.3 / 34.3 / 46.2 | 4.0 / 4.4 / 5.0 | 4.0 / 4.3 / 6.0 | 355 / 848 / 988 | 2187 |

**在线服务测试。共享前缀，每秒 8 个请求**（384 个 token 共享，每个请求另有约 128 个自己的 token。延迟单位为 ms，每格依次为 p50 / p90 / p99）。

| 实现版本 | [TTFT](https://yangyang233333.github.io/images/llm-engine-zh/pfx.png) | TPOT | ITL | E2E | 输出 tok/s |
| -------------------------- | ------------------ | ------------------ | ----------------- | ----------------- | --------- |
| 分页（无前缀缓存） | 47.0 / 70.8 / 97.9 | 11.6 / 13.7 / 31.7 | 9.9 / 12.4 / 32.5 | 926 / 2219 / 2796 | 601 |
| 前缀缓存 | 17.8 / 23.4 / 30.8 | 9.2 / 10.1 / 11.9 | 8.7 / 10.5 / 16.3 | 757 / 1709 / 2090 | 619 |
| CUDA 图 | 17.0 / 21.4 / 28.2 | 7.2 / 7.9 / 9.2 | 6.9 / 7.6 / 16.2 | 607 / 1352 / 1689 | 636 |
| 重叠调度 | 22.4 / 27.0 / 33.8 | 6.6 / 7.1 / 8.3 | 6.4 / 7.1 / 12.3 | 538 / 1236 / 1522 | 633 |
| 编译并调参 | 16.0 / 18.9 / 23.5 | 4.9 / 5.2 / 5.8 | 4.8 / 5.1 / 9.5 | 382 / 910 / 1138 | 623 |
| vLLM | 18.0 / 20.9 / 26.3 | 4.7 / 5.0 / 6.1 | 4.6 / 4.9 / 10.4 | 359 / 878 / 1123 | 610 |
| SGLang | 17.7 / 21.5 / 25.8 | 4.4 / 4.8 / 7.1 | 4.2 / 4.5 / 12.2 | 351 / 843 / 1051 | 641 |

**延迟测试。闭环，批大小为 8，输入 128 个 token，输出 64 个 token**（单位为 ms，每格依次为 p50 / p90 / p99）。

| 实现版本 | [解码步](https://yangyang233333.github.io/images/llm-engine-zh/dec.png) | 预填充 | [整个批次](https://yangyang233333.github.io/images/llm-engine-zh/bat.png) |
| --- | --- | --- | --- |
| 朴素实现 | 83.6 / 99.9 / 103 | 66.0 / 66.1 / 66.1 | 5482 / 5483 / 5484 |
| KV 缓存 | 11.2 / 12.3 / 12.8 | 68.0 / 68.9 / 69.1 | 793 / 796 / 797 |
| 连续批处理 | 12.3 / 13.0 / 13.9 | 70.1 / 70.1 / 70.1 | 846 / 847 / 847 |
| 分块预填充 | 12.8 / 13.5 / 49.0 | 38.6 / 38.6 / 38.6 | 910 / 920 / 922 |
| FlashAttention | 9.6 / 10.8 / 30.9 | 30.6 / 30.7 / 30.8 | 684 / 712 / 718 |
| 分页 | 9.1 / 10.6 / 29.9 | 29.4 / 29.5 / 29.5 | 661 / 664 / 665 |
| 前缀缓存 | 9.4 / 10.4 / 11.2 | 11.0 / 11.1 / 11.1※ | 606 / 615 / 617 |
| CUDA 图 | 6.7 / 6.9 / 7.1 | 12.0 / 12.5 / 12.6 | 435 / 435 / 436 |
| 重叠调度 | 6.1 / 6.2 / 6.3 | 9.3 / 9.7 / 9.8 | 405 / 405 / 405 |
| 编译并调参 | 4.6 / 4.7 / 4.7 | 5.9 / 6.2 / 8.2 | 305 / 306 / 307 |

※ 命中前缀缓存，因为这项测试反复使用相同的提示词。

**原文术语提示**

- **TTFT**（time to first token），从请求到达至收到第一个输出 token 的时间。
- **TPOT**（time per output token），从第一个输出 token 往后，一个请求内输出 token 之间的平均间隔。
- **ITL**（inter-token latency），同一个请求中两个连续 token 之间的时间。
- **E2E**（end-to-end latency），从请求到达到收到最后一个 token 的总时间。
- **TPS**（tokens per second），所有请求合计每秒生成的输出 token 数。
- **KV 缓存**（KV cache），把已处理 token 的注意力键和值存起来，免去每一步的重复计算。
- **预填充**（prefill），第一次遍历提示词，一次处理提示词里的每个 token，填好 KV 缓存。
- **解码**（decode），生成新的 token，每一步为每个请求生成一个，并从 KV 缓存读取先前的信息。
- **HBM**（高带宽内存），这里指 GPU 的主存储器（显存），容量大，但比内核运算时所用的片上存储器慢得多。

## 16. 测试结果与基准测试 {#results-benchmarking}

![在线服务测试中的首个 token 延迟（TTFT）](https://yangyang233333.github.io/images/llm-engine-zh/ttft.png)

在线服务测试中的首个 token 延迟（TTFT）。每秒 1.8 个请求，纵轴为 ms，第 02 级的 2241 ms 超出了图的刻度。

![在线服务测试中每个输出 token 的耗时（TPOT）](https://yangyang233333.github.io/images/llm-engine-zh/tpot.png)

在线服务测试中每个输出 token 的耗时（TPOT）。每秒 1.8 个请求，纵轴为每个输出 token 的毫秒数。

![在线服务测试中的相邻 token 延迟（ITL）](https://yangyang233333.github.io/images/llm-engine-zh/itl.png)

在线服务测试中的相邻 token 延迟（ITL）。每秒 1.8 个请求，纵轴为相邻 token 的间隔，单位为 ms。

![在线服务测试中的端到端延迟（E2E）](https://yangyang233333.github.io/images/llm-engine-zh/e2e.png)

在线服务测试中的端到端延迟（E2E）。每秒 1.8 个请求，纵轴为每个请求的毫秒数。第 02 级的上须超出了绘图范围。

![最大吞吐量](https://yangyang233333.github.io/images/llm-engine-zh/tps.png)

最大吞吐量。纵轴为每秒生成的输出 token 数，越高越好。

![共享前缀负载下的首个 token 延迟（TTFT）](https://yangyang233333.github.io/images/llm-engine-zh/pfx.png)

共享前缀负载下的首个 token 延迟（TTFT）。每秒 8 个请求，384 个 token 共享，每个请求另有约 128 个自己的 token，纵轴为 ms。

![延迟测试中一个解码步的耗时](https://yangyang233333.github.io/images/llm-engine-zh/dec.png)

延迟测试中一个解码步的耗时。批大小为 8，输入 128 个 token，输出 64 个 token，纵轴为 ms。

![延迟测试中整个批次的耗时](https://yangyang233333.github.io/images/llm-engine-zh/bat.png)

延迟测试中整个批次的耗时。批大小为 8，输入 128 个 token，输出 64 个 token，纵轴为 ms。第 01 级超出了绘图范围。

我们在一张 12 GB 的 RTX 3060 上用 bf16 测试 Qwen3-0.6B，并对照 Hugging Face 的实现检查结果是否正确。

我们采集以下指标。
- **TTFT**，首个 token 延迟，也就是等到第一个 token 生成要花多久。
- **TPOT**，每个输出 token 的耗时。
- **ITL**，相邻 token 之间的延迟，也就是两个 token 之间隔了多久。
- **E2E**，从头到尾完成整次生成的耗时。

我们记录这些指标的 p50、p90 和 p99，因为不同的优化会影响不同的分位数。

为了得到这些数据，我们运行三种基准测试。
- **serve** 模拟用户以平均每秒 1.8 个请求的速率到达，到达过程服从泊松分布。**这是主要的基准测试**，因为它模拟了真实环境里的行为，也能测出请求到达时间不均匀时引擎的表现。
- **latency** 测量引擎执行一步要花多久，用它来找出内核或引擎本身的改进。
- **throughput** 一次发出一批请求，看看引擎每秒能生成多少个 token（TPS）。

我们主要关注 **serve** 基准测试，因为它最贴近真实使用情况。

每次正式测试前我们都会预热，让所有需要即时编译（JIT）的代码完成编译，也让内核选择等工作先完成。

每轮 serve 测试发送 100 个请求，提示词由随机 token 组成。输入以 512 个 token 为基准，输出以 128 个为基准，两种长度都在各自基准值的 ±80% 范围内均匀抽取。和真实服务一样，生成遇到 EOS（序列结束标记）就停止，因此输出平均约 90 个 token。除了 SGLang 的最大 TPS 取三次测试的平均值，其余数字都来自单次运行。vLLM 0.34.0 和 SGLang 0.5.23 都以 bf16 运行，采用默认配置，主表关闭前缀缓存，共享前缀表开启。SGLang 捕获解码 CUDA 图的批大小最大为 128。我们的引擎在进程内测试，vLLM 和 SGLang 则经过各自的 HTTP 服务器，因此每项延迟指标我们都稍占便宜。〔原注 12〕

> **原注 12**　我们的引擎在进程内测试。测试驱动直接调用 `engine.step()`，对生成的 token 立即打时间戳，中间不经过 HTTP、分词或反分词。vLLM 和 SGLang 则通过各自兼容 OpenAI 的 HTTP 服务器，以流式方式测量。当每个 token 只花约 4–5 ms，这部分开销就不能忽略，因此这种测法对我们的引擎有利。

完整的结果表在[附录](https://yangyang233333.github.io/posts/building-an-llm-inference-engine-from-scratch/#appendix-full-results)。

所有代码都在 GitHub 的 `GuyOnWifi/scheduler` 仓库中。
