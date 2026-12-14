---
title: "用 Roofline 判断 LLM 算子是计算密集还是访存密集"
date: 2026-12-14
tags: ["Roofline", "LLM", "GPU", "推理优化", "CUDA"]
description: "以 A100 上的线性层和 Decode Attention 为例，画出 Roofline，估算算术强度，再用 Nsight Compute 核对实际瓶颈。"
---

画一张 Roofline 图，判断 LLM 算子受限于算力还是显存带宽。

同一个线性层，把 1 个 token 换成 32 个，计算量就变成了原来的 32 倍。如果权重只从显存读一次，搬运的数据却可能只多了不到 1 MiB。多出来的计算要花多少时间？

## 1. Roofline 的两条上限

这里的 I/O 指 GPU 读写高带宽显存（HBM），不包括读磁盘、跨卡通信或通过 PCIe 搬运数据。分析一次 GPU 内核（kernel）调用，先看两个量：

- **计算量 F**：做了多少次浮点运算，单位 FLOP。一次乘加算一次乘法和一次加法，共 2 FLOP。
- **访存量 Q**：有多少字节跨过 HBM 接口，读和写都算。一个字节读两次就计两次，第二次若命中片上缓存则不再计入。

两者相除得到**算术强度** `I = F / Q`，单位 FLOP/B。它表示平均每读写 1 字节显存，能做多少次浮点运算。

设 GPU 的峰值算力为 `C`，显存带宽为 `B`。算完至少要 `F / C` 秒，搬完至少要 `Q / B` 秒。即使计算和访存能完全重叠，也得等两者都结束。取较长的一项，就得到总耗时 `t` 的下界：

`t ≥ max(F / C, Q / B)`

用 `F` 除以这个时间下界，就得到吞吐量 `P = F / t` 的上界：

`P ≤ min(C, B × I)`

把算术强度画在横轴，吞吐量画在纵轴。`B × I` 是一条斜线，`C` 是一条水平线。取两条线中较低的一段，就得到了形似屋顶的 Roofline。两线相交的位置叫拐点，横坐标是 `I* = C / B`。

以 **NVIDIA A100 80GB SXM** 为例，稠密 BF16 Tensor Core 峰值是 312 TFLOP/s，HBM 带宽是 2,039 GB/s，也就是 2.039 TB/s。这里用十进制单位，两个 T 正好约掉，拐点是 `312 / 2.039 ≈ 153 FLOP/B`。

![A100 的 BF16 Roofline，拐点为 153 FLOP/B。线性层一次处理 1 或 32 个 token 时在斜线侧，512 个时在水平线侧。](roofline.png)

图中的 `M` 是一次处理的 token 数。空心圆表示线性层的**理论上限**，实心点是假设耗时为 150 μs 的算例，都不是实测结果。读图时先看横坐标：

- **拐点左侧，访存密集（I/O 密集）**。`I < I*`，搬数据花的最短时间更长。只提高峰值算力，斜线不会变高。
- **拐点右侧，计算密集**。`I > I*`，做计算花的最短时间更长。只提高显存带宽，水平线不会变高。

横坐标只能告诉你哪条上限更低。要判断一个实现是否已经跑满带宽或算力，还得看实际吞吐量离这条线有多远。

## 2. 线性层的权重复用

### 2.1 计算量与访存量

考虑不带偏置的线性层 `Y = XW`。输入 `X` 的形状是 `[M, K]`，权重 `W` 是 `[K, N]`，输出 `Y` 是 `[M, N]`。`M` 是这次矩阵乘法一起处理的 token 数，`K` 和 `N` 是输入、输出维度。

输出有 `M × N` 个元素，每个元素做 `K` 次乘加，所以 `F = 2MNK`。假设三个矩阵都用 BF16 存储，每个元素 2 字节，输入和权重各从 HBM 读一次，结果写回一次：

`Q = 2 × (MK + KN + MN)` 字节

`I = MNK / (MK + KN + MN)` FLOP/B

取 `K = N = 8192`，仅权重就占 `2 × 8192² = 128 MiB`。每多算一个 token，只多读一行输入、多写一行输出，共 `2 × (8192 + 8192) = 32 KiB`。从 1 个增加到 32 个 token，只多搬 `31 × 32 = 992 KiB`。

### 2.2 从 Decode 到 Prefill

代入这组维度，算术强度简化为 `I = M / (1 + M / 4096)`。当 `M` 远小于 4096 时，`I` 的数值接近 `M`。这正是权重复用的收益：权重读一次，能给多行输入做乘加。

| M | HBM 流量 | I（FLOP/B） | 计算下界 | 访存下界 |
| ---: | ---: | ---: | ---: | ---: |
| 1 | 128.03 MiB | 1.00 | 0.43 μs | 65.84 μs |
| 32 | 129 MiB | 31.75 | 13.77 μs | 66.34 μs |
| 128 | 132 MiB | 124.12 | 55.06 μs | 67.88 μs |
| 512 | 144 MiB | 455.11 | 220.25 μs | 74.05 μs |

看前两行。逐个生成 token 的 Decode 阶段，如果每条序列贡献一个新 token，把 32 条序列合在一起跑，整批的耗时下界只从 65.84 μs 增至 66.34 μs。合批有机会提高吞吐量，但不保证单个请求更快，凑批本身就可能引入等待。

预处理提示词的 Prefill 阶段，单条序列也可能一次送入 512 个 token。这时即使显存能在 74.05 μs 内搬完数据，计算也至少要 220.25 μs。

把 `M / (1 + M / 4096)` 和 `312 / 2.039` 设为相等，解得 `M ≈ 159`。**153 是每字节的运算次数，159 才是这个例子里跨过拐点的 token 数。** 如果实际内核重复读取权重，跨过拐点需要更多 token。不能把 159 当成所有模型的最佳 batch size。

## 3. Roofline 绘图

两根坐标轴都用对数刻度，就能在一张图里看清 `I = 1` 和 `I = 455`。斜线满足 `log P = log B + log I`，斜率为 1。只要选取左右端点，把拐点插在中间，再连成两段直线即可。

下面用 Matplotlib 复现图中的曲线和点位。空心圆按张量大小估算，实心点用一次调用的读写量和耗时来算。这里假设 `M = 32` 时读写量正好是 129 MiB，耗时 150 μs。换成实测数据时，同时替换 `sample_bytes` 和 `seconds`，横纵坐标都要重算。

```python
import matplotlib.pyplot as plt

peak, bandwidth = 312, 2.039  # TFLOP/s, TB/s
ridge = peak / bandwidth
width = 8192  # K = N

fig, ax = plt.subplots(figsize=(7, 5))
left, right = min(0.5, ridge / 2), max(1000, ridge * 2)
ax.loglog([left, ridge, right],
          [left * bandwidth, peak, peak], color="C0")
ax.axvline(ridge, ls="--", color="gray")

for rows in (1, 32, 512):
    flops = 2 * rows * width**2
    traffic = 2 * (width**2 + 2 * rows * width)
    intensity = flops / traffic
    limit = min(peak, bandwidth * intensity)
    ax.plot(intensity, limit, "o", mfc="white", mec="C0")
    ax.annotate(f"M={rows}", (intensity, limit),
                xytext=(-10, 10), textcoords="offset points",
                ha="center")
    if rows == 32:
        # 假设同一次调用的 HBM 读写总量和耗时
        sample_bytes, seconds = 129 * 2**20, 150e-6
        rate = flops / seconds / 1e12
        ax.plot(flops / sample_bytes, rate, "o", color="C1",
                label=f"M={rows}, {seconds * 1e6:g} us")

ax.set(xlabel="FLOP/B", ylabel="TFLOP/s")
ax.margins(y=0.13)
ax.legend(loc="lower right")
fig.savefig("roofline.png", dpi=200, bbox_inches="tight")
```

换 GPU 时要同时改 `peak` 和 `bandwidth`，重新采集这块卡上的数据再画实心点。同一块卡也有多种算力上限，例如 A100 规格表里 BF16 的 624 TFLOP/s 需要结构化稀疏，不能用来画稠密矩阵乘法的屋顶。分析不用 Tensor Core 的算子，也要按它实际执行的指令选算力上限。

## 4. Decode Attention 的 KV Cache

线性层能靠合批复用权重。把 32 条序列的 Attention 合在一起，能不能也把算术强度提高近 32 倍？

生成新 token 时，Attention 要拿当前的查询向量和历史位置的 Key 算出权重，再按权重对 Value 求和。历史位置的 Key 和 Value 可以缓存起来，这就是 KV Cache。

假设每条序列生成一个 token，查询头数为 `Hq`，KV 头数为 `Hkv`，每个头的维度为 `d`，当前要访问 `L` 个位置。只算主要的两次矩阵乘法和读取 KV 的流量，忽略 Softmax 运算、读取查询向量和写回输出等开销：

- 每个查询头先和 `L` 个 Key 做点积，再把 `L` 个 Value 加权求和，两步各约 `2Ld` FLOP，合计 `F ≈ 4HqLd`。
- 每个 KV 头都要读 Key 和 Value。若它们用 BF16 存储，并且同组查询头能共用一次 HBM 读取，`Q ≈ 2 × 2 × HkvLd` 字节。

两式相除，`I ≈ Hq / Hkv` FLOP/B。普通多头注意力的查询头和 KV 头一一对应，约为 1 FLOP/B。分组查询注意力（GQA）让多个查询头共用一组 KV，强度才有机会提高。

例如 `Hq = 32`、`Hkv = 8`、`d = 128`、`L = 8192`，一条序列在这一层要读 32 MiB 的 KV，做约 1.34 亿次浮点运算，强度约为 4 FLOP/B。若 32 条序列各有独立的 KV，读量就增至 1 GiB。计算量也乘以 32，**强度仍是 4 FLOP/B**。

合批仍可能让 GPU 上有更多线程块并行工作，但它没有减少每条序列要读的 KV。对这个算子，更有用的问题是：同一组的 4 个查询头，到底从 HBM 读了几遍相同的 KV？

## 5. 实际瓶颈的验证

### 5.1 Nsight Compute 计数器

按张量形状算出的 `Q` 是估计值。缓存命中会减少 HBM 流量，重复加载、写出中间结果又会增加流量。要把运行中的算子放到图上，先固定输入形状、精度和实现，预热后在 NVIDIA Nsight Compute 里选中目标 kernel，查看以下指标：

| 指标 | 含义 |
| --- | --- |
| `dram__bytes_read.sum` | 显存读取字节数 |
| `dram__bytes_write.sum` | 显存写入字节数 |
| `gpu__time_duration.sum` | GPU 上的执行时间 |

用 `ncu --query-metrics-mode all` 查询本机支持的完整指标名。采集时用 `--metrics` 指定这三项，名称之间用逗号分隔，用 `--kernel-name` 筛选目标。检查报告里的单位，把读写量换成字节相加得到 `Q`，把时间换成秒得到 `t`。对比两个版本时保持缓存和重放设置一致，尤其要留意分析器重放前清空缓存的影响。

`F`、`Q`、`t` 必须对应同一段工作。若一个线性层拆成多个 kernel，就不能拿整层的 FLOP 去除以其中一个 kernel 的时间。可以合计这几个 kernel 的流量，配上整层的计算量和 GPU 端起止时间。若 kernel 融合了别的运算，也要说明 `F` 包含哪些工作。

### 5.2 吞吐量与屋顶的距离

回到图中的实心点。假设 `M = 32` 的矩阵乘法实际读写量恰好是 129 MiB，耗时 150 μs。将这两个数代入：

- 横坐标 `F / Q ≈ 31.75 FLOP/B`，纵坐标 `F / t ≈ 28.63 TFLOP/s`。
- 该位置的上限是 `2.039 × 31.75 ≈ 64.74 TFLOP/s`。算例中的吞吐量约为上限的 **44%**。直接算带宽也一样：`129 MiB / 150 μs ≈ 0.90 TB/s`，约为 2.039 TB/s 的 44%。

如果只拿 28.63 除以峰值 312，会以为还有近 11 倍的提速空间。可在读写量不变的条件下，即使带宽跑满，也只能从 150 μs 缩到约 66 μs，最多快 **2.26 倍**。

这时还不能断言 HBM 已经饱和。先看线程块是否足够多、访存请求能否合并、有没有长时间等待数据或同步。若点已贴近斜线，优先减少读写，例如融合相邻算子，省掉中间张量的一写一读。

在拐点右侧，用 `P / C` 看算力利用率。若点远低于水平线，检查是否用上了预期的计算单元、矩阵分块是否合适。若点靠近拐点，两项耗时下界相近，可以用同一块卡上实测的持续算力和带宽再画一遍，看看判断是否改变。

验证优化时，固定模型和输入，只改变一个因素。比如让同组的查询头在片上共享 KV，比较改动前后的 `Q` 和 `t`。读量降了，耗时没变，说明省下的流量没有换来加速。耗时缩短，读量没变，就该去查并行度等其他变化。

## 参考资料

- [Williams 等：Roofline 原始技术报告](https://www2.eecs.berkeley.edu/Pubs/TechRpts/2008/EECS-2008-134.html)
- [NVIDIA A100：不同型号的算力与显存带宽](https://www.nvidia.com/en-us/data-center/a100/)
- [NVIDIA：矩阵乘法的算术强度与分块](https://docs.nvidia.com/deeplearning/performance/dl-performance-matrix-multiplication/index.html)
- [How To Scale Your Model：Transformer 推理的计算量与访存量](https://jax-ml.github.io/scaling-book/inference/)
- [Ainslie 等：分组查询注意力 GQA](https://arxiv.org/abs/2305.13245)
- [Nsight Compute：Roofline 图与缓存控制](https://docs.nvidia.com/nsight-compute/ProfilingGuide/index.html)
- [Nsight Compute CLI：指标查询与内核筛选](https://docs.nvidia.com/nsight-compute/NsightComputeCli/index.html)
