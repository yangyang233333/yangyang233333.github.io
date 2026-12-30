---
title: "重新审视Rust作为AI Infra的一等公民: cuda-oxide/cutile-rs"
date: 2026-12-30
tags: ["Rust", "CUDA", "GPU", "AI Infra", "大模型推理"]
description: "从一次 softmax 和原地过滤，看 Rust 如何编写两种 CUDA kernel，以及请求取消后谁还持有显存。"
---

从两个共用显存的 CUDA kernel，看 Rust 能接手推理引擎里的哪些工作。

## 1. Rust 和 CUDA 的分界线

假设推理服务用 Rust 写好了请求调度、动态组批和显存池。现在要给每行 logits 做一次 softmax，低于阈值的概率清零，剩下的乘一个系数。这个改动该写在哪儿？

如果 Rust 只负责调用现成的 CUDA 算子，接口里又没有这个选项，想把过滤加进原来的算子，就得去改另一种语言写的 kernel，再把新增参数接回 Rust。哪怕整个服务只有这一处跨语言调用，也恰好落在这次要改的地方。

我对「一等公民」的要求是，写调度的人能在 Rust 里一直改到 GPU 上的计算，还能说清楚这块显存什么时候可以交给下一个请求。

NVIDIA 的 CUDA Rust 仓库里恰好有这样一个例子 `cutile_inter_kernel`。它用 cutile-rs 写逐行 softmax，用 cuda-oxide 写逐元素的过滤和缩放。两边共用 `cuda-core` 的设备内存和 stream，再由 `cuda-async` 把两个操作串起来。过滤和缩放只是演示，结果不再保证加起来等于 1。

![同一条 CUDA stream 先执行 cutile-rs 的逐行 softmax，再执行 cuda-oxide 的原地过滤。两个 kernel 共用一块 4 × 8 的输出显存。](shared-buffer.png)

## 2. 同一份数据的两种分工

### 2.1 cutile-rs：一次处理两整行

输入是一个 4 行 8 列的 `f32` 矩阵。主机端调用 `softmax_out.partition([BM, BN])`，其中 `BM = 2`，`BN = 8`。输出分成两个不重叠的 tile，各管两整行。输入只读，可以共享。

在示例的 `src/main.rs` 里，`row_softmax` 按输出分区加载输入。每个元素减去所在行的最大值，再取指数，得到分子 `numerator`。分母则是这样算的：

```rust
let denom: Tile<f32, { [BM] }> = reduce_sum(numerator, 1i32);
```

`1i32` 指第 1 维，也就是列。一个 `2 × 8` 的 tile 沿列求和，得到两个数，每行一个。把各自的分母广播回 8 列，逐元素相除就得到了概率。至于哪几个线程参与求和、怎么交换中间结果，交给 Tile 编译器。

**这里最容易改错的参数是 `BN`。** 把它从 8 改成 4，看上去只是换了个分块大小，实际上每行变成了两次独立的 softmax。每半行的概率和都是 1，拼起来就成了 2。

拿示例第一行 `[-1.5, -1, -0.5, 0, 0.5, 1, 1.5, 2]`，用它自带的 CPU 参考函数 `softmax_rows` 分别按 8 列和 4 列复算，差别会直接影响下一步的过滤：

| 归一化的范围 | 第 4 个值的概率 | 第 5 个值的概率 | 8 个值里有几个达到 0.08 |
| --- | --- | --- | --- |
| 整行 8 列 | 0.0542 | 0.0894 | 4 |
| 左右各 4 列 | 0.4551 | 0.1015 | 8 |

两个分区完全没有写冲突，算出来的结果还是错的。要让一行跨多个 tile，得合并各块的最大值和指数和，用整行的统计量归一化。Rust 能限制谁写哪块数据，可它不知道业务上哪几个数应该加起来等于 1。

### 2.2 cuda-oxide：一个线程改一个数

后半段用的是 CUDA 的 SIMT 编程模型。`simt/src/main.rs` 里的 `threshold_scale_f32` 用 `thread::index_1d().get()` 取得线程的一维全局下标。只有下标小于元素总数时，线程才执行下面的计算：

```rust
let x = unsafe { *input.add(idx) };
let y = if x >= threshold { x * scale } else { 0.0 };
```

随后线程把 `y` 写回 `output` 的同一下标。示例的阈值是 0.08，系数是 4。整行归一化后，第 4 个值被清零，第 5 个值变成约 0.3577。后者用未舍入的概率计算。

这里的 `unsafe` 来自示例选用的裸指针接口。cuda-oxide 还提供了另一种写法。`cuda-device/src/disjoint.rs` 中，`DisjointSlice` 取可写元素的签名是：

```rust
pub fn get_mut<'kernel>(&mut self, idx: ThreadIndex<'kernel, IndexSpace>) -> Option<&mut T> {
```

只看 `idx` 的类型就够了。它接收的是 `thread::index_1d()` 返回的 `ThreadIndex`，不能随手传个整数 `0` 让所有线程都写第一个元素。在满足启动约束的一维网格里，各线程拿到不同的下标，越界时 `get_mut` 返回 `None`。换成裸指针，这份责任就回到了调用方。

所以选哪种写法，要看你需要控制什么。写行归约，关心的是沿哪一维求和。要按页表追踪离散的 KV 缓存页面，或者安排一个 warp 里的线程如何协作，cuda-oxide 提供的线程索引、共享内存和同步原语就更直接。

## 3. 两个 kernel 之间的交接

### 3.1 执行顺序

主机端用 `.then(...)` 把第二个操作接到 `row_softmax` 后面。很容易把这个闭包理解成「等 GPU 算完 softmax，再通知 CPU」。看 `cuda-async/src/device_operation.rs` 里的 `AndThen::execute`：

```rust
let input: I = self.op.execute(context)?;
let output_device_op: DO = (self.closure)(input);
output_device_op.execute(context)
```

前后两次 `execute` 拿的是同一个 `ExecutionContext`，里面有同一条 CUDA stream。主机提交第一个 kernel 后，就能用返回的张量句柄准备第二次提交。**闭包执行时，GPU 可能还没写完第一个结果。** 闭包能取设备地址，却不能把这个地址里的数值当成已就绪的 CPU 数据。

GPU 上的先后顺序由这条 stream 保证。换成两条独立的 stream，单靠 CPU 先后调用两次 launch 就不够了。在示例用的普通提交路径上，如果前一条 stream 的写访问还没结束，`cuda-core` 会拒绝另一条 stream 对同一块分配的读写请求，不会自动替你排好顺序。

### 3.2 原地读写

闭包用 `softmax_part.unpartition().into_buffer()` 取回底层的 `DeviceBuffer<f32>`。这里没有重新分配显存，`into_buffer()` 要求张量独占底层存储且布局连续。示例在转换前后都核对了分配 ID 和设备地址。

`src/main.rs` 里真正值得看的是第二次 launch 的最后两个参数：

```rust
builder.retain_buffer(buffer.storage().clone(), true);
builder.push_args((N as u32, threshold, scale, address, address));
```

输入和输出传了两次同一个 `address`。第一行的 `true` 则告诉运行时，这次会写这块显存。两步之间省掉了中间张量的拷贝，最后为了和 CPU 对答案，才把结果拷回主机。

这里仍然有 `unsafe`。调用方用 `finalize_unchecked` 组装启动参数，要保证参数顺序、类型和设备函数一致，还要保证每个线程都只读写自己的位置。假如改成每个线程读左邻居、写自己，原来的原地写法就可能覆盖另一个线程还没读的数据。两个 kernel 在同一条 stream 上，也管不了第二个 kernel 内部的这种竞争。

## 4. 请求取消后的显存

推理服务里还有一个比算子写法更麻烦的问题。假设第二个 kernel 已经提交，客户端这时断开，服务丢弃了正在等待 `pipeline` 的 Future。显存池能立刻把这块内存借给下一个请求吗？

不能。`pipeline.await` 等的是一个 `DeviceFuture`。丢弃它会释放主机侧保存的结果，但不会撤回已提交的 GPU 工作，也不会等它跑完。

前面那句 `retain_buffer` 在这里起了作用。`DeviceFuture` 持有执行上下文，上下文又持有本次提交的记录 `Submission`。在 kernel 入队前，运行时把一份写访问凭据放进这份记录。只要凭据还在，底层分配就还在，其他 stream 也不能通过这套接口拿到与之冲突的访问权限。

最后一个持有 `Submission` 的引用释放时，如果还有资源待回收，`cuda-async/src/submission.rs` 会检查 stream。空闲就释放；还忙就调用 `retain_until_complete`。后者在 `cuda-core/src/completion.rs` 里先记录一个事件：

```rust
let event = match stream.record_event(None) {
    Ok(event) => event,
    Err(error) => {
        std::mem::forget(owner);
        return Err(error);
    }
};
```

这里的 `owner` 包含待释放的资源和 stream 引用。正常情况下，等事件完成再释放它们。记录事件失败，代码宁可泄漏 `owner`，也不冒险把 GPU 可能还在写的地址交出去。

把这个问题搬到推理引擎的 KV 缓存池里，回收单位就变了。示例交接的是整个输出缓冲区，缓存池却可能从一大块显存里切出上千个逻辑页。**运行时保住了整块分配，不等于它知道第 7 页何时可以复用。**

比如请求 A 取消，池子随即把第 7 页分给 B。如果两次写入走的是没有先后依赖的裸指针路径，A 的 kernel 可能在 B 写完后又覆盖它。整个过程中，底层显存一次都没释放过。池子要么等最后一次 GPU 访问完成再归还页号，要么保证下一次使用一定排在它之后。

## 5. 推理引擎里的取舍

真要上线这个算子，我反而会先试只写一个 cutile-rs kernel。既然 softmax 的结果还在 tile 里，直接做过滤和缩放再存出去就行。拆成两个 kernel，虽然没有中间拷贝，第二个仍要把结果读出来再写回去。对 `N` 个 `f32`，这一步多出 `8N` 字节的逻辑读写量，实际显存流量还要看缓存命中情况。

这个小例子的价值在于，哪天后处理变成按索引访问离散页面，确实需要手排线程时，可以只把那一段换成 cuda-oxide，前面的张量计算和主机调度都能留下来。

在这个意义上，我愿意把 Rust 当作开发新算子的一等公民。至于把已有的 CUDA C++ 或 Triton 算子整批重写，我看不到理由。NVIDIA 仍把 CUDA Rust 标为早期研究项目，接口可能变化，已有算子的正确性用例和调优结果也不会随着换语言自动继承。

尤其得分开看首次调用和预热后的延迟。cuda-oxide 用定制的 `rustc` 后端在构建时生成 PTX，驱动加载时还可能即时编译。cutile-rs 的常规启动路径按目标 GPU 和 tile 形状等信息选择特化版本。没有命中缓存时，需要生成 Tile IR，再由 `tileiras` 编成 cubin。只拿第一轮耗时对比，很可能把编译时间也算进了算子耗时。

拿同一张卡、同一批输入跟现有实现对照，先核对输出，再分别量冷启动和预热后的端到端延迟。

显存池还值得单独测一次：故意延迟 A 的 GPU 写入，取消 A，马上让 B 申请第 7 页。检查池子是推迟了分配，还是让 B 的写入等到 A 完成。等 A、B 两次写入都完成后，再读回第 7 页，确认留下的是 B 的数据。

## 参考资料

源码节选自 NVIDIA CUDA Rust 的 `bf327fe5` 提交，采用 Apache-2.0 许可。表中数值由示例的 CPU 参考函数复算，不是 GPU 实测结果。

- [NVIDIA CUDA Rust：两种编程模型、运行时与项目状态](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/README.md#L8-L61)
- [cutile_inter_kernel：构建、运行与校验](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-oxide/crates/rustc-codegen-cuda/examples/cutile_inter_kernel/README.md#L44-L97)
- [row_softmax、CPU 参考函数与主机端参数](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-oxide/crates/rustc-codegen-cuda/examples/cutile_inter_kernel/src/main.rs#L27-L116)
- [threshold_scale_f32：逐线程原地更新](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-oxide/crates/rustc-codegen-cuda/examples/cutile_inter_kernel/simt/src/main.rs#L20-L36)
- [DisjointSlice::get_mut 的下标和边界检查](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-oxide/crates/cuda-device/src/disjoint.rs#L487-L500)
- [cutile-rs：JIT 编译与形状特化](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cutile-rs/cutile-book/guide/jit-compilation.md#L1-L80)
- [主机端：两个 kernel 的交接和地址校验](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-oxide/crates/rustc-codegen-cuda/examples/cutile_inter_kernel/src/main.rs#L118-L165)
- [Tensor::into_buffer 的前提条件](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cutile-rs/cutile/src/tensor.rs#L1078-L1105)
- [AndThen::execute 的提交顺序](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-async/src/device_operation.rs#L1039-L1055)
- [启动前登记资源和访问模式](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-async/src/launch.rs#L584-L590)
- [执行上下文与访问凭据](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-async/src/device_operation.rs#L109-L176)
- [底层分配的跨 stream 冲突检查](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-core/src/allocation.rs#L43-L76)
- [DeviceFuture 的取消语义](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-async/src/device_future.rs#L17-L23)
- [Submission::drop 的回收分支](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-async/src/submission.rs#L145-L177)
- [retain_until_complete 的事件与清理逻辑](https://github.com/NVIDIA/cuda-rust/blob/bf327fe521ac842f74e8539505a279bd4593f1cb/cuda-core/src/completion.rs#L79-L100)
