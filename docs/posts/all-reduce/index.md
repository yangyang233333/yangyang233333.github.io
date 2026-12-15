---
title: "All-Reduce：四个进程如何沿环求和"
date: 2026-12-15
tags: ["AllReduce", "NCCL", "PyTorch", "分布式训练", "GPU"]
description: "跟踪 Ring All-Reduce 的六轮收发，用 PyTorch 实现环形求和，推导每个参与者的通信量和 nccl-tests 的带宽指标。"
---

用四个进程演示 All-Reduce 如何分片求和、分发结果，以及每个进程要发多少数据。

四张 GPU 各有一份 256 MiB 的梯度，每张卡都需要四份梯度的和。让每张卡把自己的梯度发给另外三张卡，单卡要发 768 MiB。换成 Ring All-Reduce，单卡只需发 384 MiB。少发了一半，怎么还能算出同一个结果？

## 1. All-Reduce 的输入和输出

All-Reduce 是一种集合通信操作。参与通信的进程组成一个组，每个进程在组内有一个编号，叫作 rank。以求和（SUM）为例，所有进程交出形状相同的张量，把对应位置的元素相加，**每个进程都得到一份完整的结果**。

假设每个进程负责一张卡，把它的张量缩成四个数，给每个位置起个名字：A、B、C、D。表中前四行是各进程的输入，沿列求和就得到最后一行。

| 进程 | A | B | C | D |
| --- | ---: | ---: | ---: | ---: |
| Rank 0 | 1 | 2 | 3 | 4 |
| Rank 1 | 5 | 6 | 7 | 8 |
| Rank 2 | 9 | 10 | 11 | 12 |
| Rank 3 | 13 | 14 | 15 | 16 |
| 各进程的输出 | 28 | 32 | 36 | 40 |

如果只有 Rank 0 需要 `[28, 32, 36, 40]`，一次 Reduce 就够了。如果每个进程都要拿到四行原始数据，那是 All-Gather。这里的 All-Reduce 只要四个列和，收到一个部分和，就不必再传构成它的每个原始值。

### 1.1 数据并行的梯度

数据并行训练时，各张卡有相同的模型参数，但处理不同的样本，本地算出的梯度自然不同。假设每张卡的样本数相同，本地 loss 都按样本取平均，那么把梯度相加再除以卡数，就得到了整个批次的平均梯度。

PyTorch 的 `dist.all_reduce` 默认做 SUM，不会自动除以进程数。常规的 `DistributedDataParallel`（DDP）会把梯度分桶，同步后写回平均梯度。用了默认 DDP，就不需要再手动除一次。

### 1.2 张量并行的部分积

再看大模型推理里的线性层 `Y = XW`。把输入沿最后一维拆成 `X₀` 和 `X₁`，把权重沿行拆成对应的 `W₀` 和 `W₁`。两张 GPU 各算一部分，完整输出是：

`Y = X₀W₀ + X₁W₁`

两份部分积形状相同。如果下一层在两张卡上都需要完整的 `Y`，就可以做一次 All-Reduce。这里要的是矩阵乘法的**和**，再除以 2 就把输出算错了。

## 2. Ring All-Reduce 的六轮通信

一种直观的做法是先把数据发给 Rank 0 求和，再由它把结果发回去。按这种直接收发的方式，Rank 0 要接收三份完整输入，再发出三份完整结果。其他进程各发一份、收一份，压力集中在 Rank 0。

Ring 把四列的求和任务分给四个进程。让它们沿 `0 → 1 → 2 → 3 → 0` 排成一个逻辑环，每轮都向下一个进程发一个分片，同时从上一个进程收一个分片。示例里一列只有一个数，实际分片可以是一整段连续的元素。

### 2.1 Reduce-Scatter：分片求和

先只看 A 列。约定 Rank 0 负责得到 A 的最终和，那就从它的下一个邻居 Rank 1 开始传。图中箭头上的数字是发出去的值，算式表示接收方做的加法。

![A 分片从 Rank 1 发出，经过 Rank 2 和 Rank 3，在 Rank 0 得到 28，再沿环把 28 发给另外三个进程。](ring-sum.png)

第 1 轮，Rank 1 把 5 发给 Rank 2。Rank 2 加上自己的 9，得到 14。第 2 轮，Rank 2 只需要转发 14，Rank 3 加上 13 得到 27。第 3 轮，Rank 0 收到 27，加上自己的 1，得到 28。

这三轮里，另外三列也在沿环传递。下面每一格都表示该进程**本轮发出的分片和值**，例如 `C:18` 表示 C 列的部分和 18。

| 轮次 | 0 → 1 | 1 → 2 | 2 → 3 | 3 → 0 |
| --- | --- | --- | --- | --- |
| 1 | D:4 | A:5 | B:10 | C:15 |
| 2 | C:18 | D:12 | A:14 | B:24 |
| 3 | B:26 | C:25 | D:24 | A:27 |

比如第 1 轮，Rank 0 发的是 D，收到的却是 C。它把收到的 15 加到本地的 3 上，所以第 2 轮从 Rank 0 发出去的是 `C:18`。

三轮结束，Rank 0 算完 A，Rank 1 算完 B，Rank 2 算完 C，Rank 3 算完 D。四个最终值分别是 **28、32、36、40**，但还没有哪个进程拿到了完整的一行。这正是 Reduce-Scatter 的输出。

### 2.2 All-Gather：分发结果

从第 4 轮开始，每个进程先发出自己算完的那一片，接下来转发上一轮收到的结果。接收方把它写到对应位置，**不再做加法**。

| 轮次 | 0 → 1 | 1 → 2 | 2 → 3 | 3 → 0 |
| --- | --- | --- | --- | --- |
| 4 | A:28 | B:32 | C:36 | D:40 |
| 5 | D:40 | A:28 | B:32 | C:36 |
| 6 | C:36 | D:40 | A:28 | B:32 |

看表格的最后一列，Rank 0 依次收到 D、C、B，连同手里的 A，恰好凑齐整行。其他进程也一样。这就是常说的 `All-Reduce = Reduce-Scatter + All-Gather`。

这个等式描述的是结果，不要求通信库真的发起两次调用。NCCL 的 `runRing` 在算出本地分片最终值时，会通过 `directRecvReduceCopyDirectSend` 把结果留下并继续发送。图里的第 3、4 轮之间不需要额外插入一次全局同步。

## 3. 用 PyTorch 实现环形求和

把 A、B、C、D 编号为 0、1、2、3。对照两张表，Rank 0 前三轮发送的分片下标依次为 3、2、1，后三轮为 0、3、2。例如第一轮发的是下标 3 的 D 分片，里面的值是 4。

上游进程的编号比自己小 1，因此同一轮收到的分片下标也比发出的小 1，减到负数时用取模绕回去。

下面的 `ring_sum.py` 只用 CPU。用 `torchrun` 在一台机器上启动四个进程，通过 Gloo 做点对点收发，最后用 PyTorch 自带的 `all_reduce` 核对结果。

```python
import torch
import torch.distributed as dist


def ring_sum(values):
    rank = dist.get_rank()
    size = dist.get_world_size()
    assert values.ndim == 1 and values.numel() % size == 0
    result = values.clone()
    parts = result.chunk(size)
    incoming = torch.empty_like(parts[0])

    def exchange(index, reduce):
        # 先发起异步发送，避免所有进程都阻塞在发送端。
        request = dist.isend(parts[index], dst=(rank + 1) % size)
        dist.recv(incoming, src=(rank - 1) % size)
        request.wait()
        target = parts[(index - 1) % size]
        if reduce:
            target.add_(incoming)
        else:
            target.copy_(incoming)

    for step in range(1, size):
        exchange((rank - step) % size, reduce=True)
    # 此时本进程持有下标为 rank 的最终分片。
    for step in range(size - 1):
        exchange((rank - step) % size, reduce=False)
    return result


dist.init_process_group("gloo")
try:
    assert dist.get_world_size() == 4
    rank = dist.get_rank()
    values = torch.arange(1, 5) + 4 * rank
    result = ring_sum(values)
    dist.all_reduce(values, op=dist.ReduceOp.SUM)
    assert torch.equal(result, values)
    print(f"Rank {rank}: {result.tolist()}")
finally:
    dist.destroy_process_group()
```

安装带有 Gloo 支持的 PyTorch 后，在脚本所在目录运行 `torchrun --standalone --nproc-per-node=4 ring_sum.py`。在 PyTorch 2.7.1 上运行时，四个进程都通过了断言，输出均为 `[28, 32, 36, 40]`。打印顺序可能不同。

只想让 Rank 0 打印结果时，把条件判断放在 `print` 前面，别把 `all_reduce` 也包进去。同一组的所有进程都要按相同顺序调用匹配的集合通信操作，否则参与的进程可能一直等不到其他进程。

这里有两处容易写错。`result.chunk(size)` 返回的是视图，所以 `add_` 和 `copy_` 会直接更新 `result`。`dist.all_reduce` 同样原地修改输入，因此用来做对照的 `values` 必须保留原始数据。若把手写算法的结果再传进去求和，就会把同一个结果加四遍。

这个例子验证了整数求和的结果，不能用来推断 NCCL 的性能。换成浮点数后，不同的加法顺序可能产生舍入差异，此时更适合用 `torch.testing.assert_close` 比较。

## 4. 通信量和带宽

### 4.1 单卡收发量

回到开头的 256 MiB 梯度。四张卡平均分片，每片 64 MiB。每轮发一片，一共六轮，所以每张卡发送 `6 × 64 = 384 MiB`，也接收 384 MiB。

省下的流量来自**途中合并**。拿 A 列来说，若每个进程都把自己的原值直接发给其他三个进程，四个原值一共传 12 次。环上只传 3 次就得到总和，再传 3 次就让其余进程都拿到总和。四个进程仍然都参与计算，但原始数据不必各自传遍全组。

设进程数为 `P`，每个进程的输入大小为 `S` 字节。等分后每片 `S / P` 字节，每个阶段各有 `P - 1` 轮。忽略协议开销，单个进程的发送量为：

`V = 2 × (P - 1) × S / P`

接收量也等于 `V`。单个进程的收发量之和是 `2V`，全组发出的有效载荷是 `P × V`。算全组一共传了多少数据时，不能把接收量再加进去，否则每条消息都会算两遍。

### 4.2 Ring 和 Tree

固定 `S`，从 4 卡扩到 8 卡，单卡发送量从 `1.5S` 增至 `1.75S`，但轮数从 6 增至 14。消息很小时，每轮启动和等待的时间就不能忽略了。

假设每轮固定开销是 `α`，每个方向的有效带宽是 `B`，收发可以同时进行。暂不计本地加法和链路争用，简单环的耗时可以估成：

`T ≈ 2 × (P - 1) × α + V / B`

树形算法把多个分支的归约放在同一层并行做，再沿树向下分发。平衡二叉树的层数只随 `log₂ P` 增长，能缩短小消息的传递路径。大消息则更看重能否持续利用链路带宽。NCCL 也有双二叉树等实现，不能从一次 `all_reduce` 调用就断定底层走的是 Ring。

### 4.3 nccl-tests 的带宽指标

假设四张卡对每卡 256 MiB 的张量做一次 All-Reduce，耗时 4 ms。这个时间只用于演算。`nccl-tests` 用 GB/s 表示带宽，换算时要注意 `1 MiB = 2²⁰` 字节，`1 GB = 10⁹` 字节。

- `algbw` 按输入大小计算：`256 × 2²⁰ / 0.004 / 10⁹ ≈ 67.11 GB/s`。
- `busbw` 用 `algbw` 乘以 `2 × (P - 1) / P`，相当于 `384 MiB / 4 ms ≈ 100.66 GB/s`。

两个数来自同一次操作。`busbw` 是按公式折算的带宽，并非某条物理链路的实测吞吐量。比较两组测试时，先对齐进程数、每个进程的输入字节数和设备拓扑，再看目标消息大小下的耗时。

如果还想省掉后面三轮，先看下一步计算需要什么。比如优化器按分片更新参数，每个进程只负责自己那一片，就可以先用 Reduce-Scatter 交付对应的梯度，等真正需要完整参数时再收集。这样省掉的是完整梯度的分发，后续参数通信仍要单独算。

## 参考资料

- [NVIDIA NCCL：集合通信操作的输入和输出](https://docs.nvidia.com/deeplearning/nccl/user-guide/docs/usage/collectives.html)
- [NCCL 源码：runRing 的收发与归约顺序](https://github.com/NVIDIA/nccl/blob/ff0a14c481bc64dea14f895d1be0be8123a578a4/src/device/all_reduce.h#L14-L81)
- [NVIDIA：双二叉树与环形 All-Reduce 的取舍](https://developer.nvidia.com/blog/massively-scale-deep-learning-training-nccl-2-4/)
- [nccl-tests：算法带宽和总线带宽的计算](https://github.com/NVIDIA/nccl-tests/blob/master/doc/PERFORMANCE.md)
- [PyTorch：分布式通信接口与实现](https://github.com/pytorch/pytorch/blob/v2.7.1/torch/distributed/distributed_c10d.py)
- [PyTorch：DDP 梯度分桶与同步](https://github.com/pytorch/pytorch/blob/v2.7.1/docs/source/notes/ddp.rst)
- [Megatron-LM：Transformer 层内的模型并行](https://arxiv.org/abs/1909.08053)
- [分布式 AI 训练通信原语：AllReduce、AllGather、ReduceScatter 与 AllToAll](https://yangyang233333.github.io/posts/distributed-training-collective-communication/)
