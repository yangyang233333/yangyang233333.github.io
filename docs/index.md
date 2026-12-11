---
title: "Hellokitty's Blog"
description: "Hellokitty's Blog 全部文章归档，聚焦 AI Infra、Storage、Compute、C++ / Rust 技术笔记与顶会论文导读。"
hide_title: true
search:
  exclude: true
hide:
  - toc
  - navigation
---

<div class="hero" markdown>

<p class="hero-subtitle">Compression is intelligence.</p>

</div>

<div class="directions-section directions-cta">
  <a class="directions-cta__button" href="search-keyword/">
    按标签 / 关键词检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-title/">
    按文章标题检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-abstract/">
    按正文摘要检索
    <span aria-hidden="true">→</span>
  </a>
  <a class="directions-cta__button" href="search-custom/">
    按自定义条件检索
    <span aria-hidden="true">→</span>
  </a>
</div>

---

<div class="post-list-wrap" markdown>

| 日期 | 文章标题 | 标签 |
| --- | --- | --- |
| 2026-12-08 | [SPDK 读写裸盘：CPU 和 SSD 控制器如何共用一块内存？](posts/spdk-nvme-dma-ownership.md) | `SPDK` · `NVMe` · `DMA` · `PCIe` |
| 2026-12-08 | [MFlashKV：面向高性能稀疏注意力服务的模型与存储协同设计](posts/mflashkv-model-storage-co-design.md) | `MFlashKV` · `LLM` · `KV Cache` · `SSD` |
| 2026-12-06 | [[arXiv] SwarmIO：面向一亿 IOPS 的 SSD 仿真](posts/swarmio-gpu-ssd-emulation/index.md) | `SwarmIO` · `NVMe` · `GPU` · `Intel DSA` |
| 2026-12-06 | [从零构建大语言模型推理引擎](posts/building-an-llm-inference-engine-from-scratch.md) | `LLM` · `推理引擎` · `KV 缓存` · `GPU` |
| 2026-12-05 | [MiniMax M4 Technical Report](posts/minimax-m4-technical-report/index.md) | `MiniMax` · `稀疏注意力` · `KV Cache` · `强化学习` |
| 2026-12-03 | [[行业调研] CXL.mem vs HBF，谁能更快承接KVCache市场？](posts/cxl-mem-vs-hbf-kv-cache.md) | `CXL.mem` · `HBF` · `KV Cache` · `大模型推理` |
| 2026-12-02 | [[SC 26] Z-SPDK：让有损压缩跟上 NVMe SSD 的读写速度](posts/z-spdk-sc26.md) | `SC 2026` · `SPDK` · `NVMe` · `有损压缩` |
| 2026-12-02 | [[SC 26] DNoF：让 CPU 和 DPU 共用一块 NVMe-oF 远程盘](posts/dnof-sc26.md) | `SC 2026` · `NVMe-oF` · `DPU` · `Linux 块层` |
| 2026-11-29 | [[ATC 26] SymRDMA：让 RDMA 访问可换出的远程虚拟内存](posts/symrdma-atc26.md) | `ATC 2026` · `RDMA` · `虚拟内存` · `IOMMU` |
| 2026-11-29 | [[ATC 26] Octopus：释放 SSD 并行性，加速稀疏 KVCache 检索](posts/octopus-atc26.md) | `ATC 2026` · `LLM` · `KV Cache` · `SSD` |
| 2026-11-29 | [[科普向] Mac的高带宽内存](posts/mac-high-bandwidth-memory.md) | `科普` · `Mac` · `Apple Silicon` · `内存` |
| 2026-11-27 | [[FAST 27] zcIO：让 NVMe/TCP 实现透明零拷贝](posts/fast27-zcio-nvme-tcp-zero-copy/index.md) | `NVMe/TCP` · `零拷贝` · `Linux` · `FAST 27` |
| 2026-11-21 | [恒生科技与 513130：近一年跌了四成，未来 2～3 年靠什么翻身？](posts/hstech-513130-crash-and-outlook-2026.md) | `恒生科技` · `ETF` · `513130` · `港股` |
| 2026-11-19 | [GeminiFS 深入解读：让 GPU 绕过 CPU 直接读写 NVMe 的伴生文件系统](posts/geminifs-companion-file-system-for-gpus.md) | `GeminiFS` · `GPU I/O` · `NVMe` · `文件系统` |
| 2026-11-15 | [SPDK vs IO Uring vs libaio](posts/spdk-vs-io-uring-vs-libaio/index.md) | `SPDK` · `io_uring` · `libaio` · `NVMe` |
| 2026-11-12 | [SSD 的 FTL：一次读写背后的地址映射](posts/ssd-ftl-read-write-path.md) | `SSD` · `FTL` · `NVMe` · `NAND` |
| 2026-11-10 | [DCF 股票估值：把未来现金流折算成今天的价格](posts/dcf-stock-valuation.md) | `DCF` · `股票估值` · `自由现金流` · `投资` |
| 2026-11-09 | [Rust 迭代器：从 next 到零成本抽象](posts/rust-iterators-next-ownership-zero-cost.md) | `Rust` · `Iterator` · `所有权` · `零成本抽象` |
| 2026-11-06 | [看懂 NVMe SSD：从 NAND 布局到写入粒度与垃圾回收](posts/nvme-ssd-performance-granularity-ftl.md) | `NVMe` · `SSD` · `NAND` · `FTL` |
| 2026-10-20 | [DeepInfer 源码拆解：DeepSeek 怎样让 GPU 少干活、少等人](posts/deepinfer-source-code-deep-dive.md) | `DeepInfer` · `DeepSeek` · `推理优化` · `MoE` |
| 2026-10-14 | [RDMA 和 DPDK 都在用户态，差别到底在哪？](posts/rdma-vs-dpdk-user-space-difference.md) | `RDMA` · `DPDK` · `RoCE` · `内核旁路` |
| 2026-10-12 | [Xerxes论文阅读: 用仿真看 CXL 拓扑与设备侧一致性](posts/xerxes-fast26-cxl-simulator.md) | `FAST 2026` · `CXL` · `计算机体系结构` · `系统仿真` |
| 2026-10-12 | [SolidAttention论文阅读: 在小显存电脑上用 SSD 承接长上下文](posts/solidattention-fast26-ssd-kv.md) | `FAST 2026` · `LLM` · `KV Cache` · `SSD` |
| 2026-10-12 | [Cylon论文阅读: 怎样真实模拟 CXL-SSD 的快命中与慢缺失](posts/cylon-fast26-cxl-ssd.md) | `FAST 2026` · `CXL` · `SSD` · `系统仿真` |
| 2026-10-12 | [CacheSlide论文阅读: 位置变了，KV Cache 还能复用吗](posts/cacheslide-fast26-kv-reuse.md) | `FAST 2026` · `LLM` · `KV Cache` · `Agent` |
| 2026-10-12 | [Bidaw论文阅读: 让计算与两级 KV 存储互相感知](posts/bidaw-fast26-kv-cache.md) | `FAST 2026` · `LLM` · `KV Cache` · `SSD` |
| 2026-10-12 | [AITURBO论文阅读: 把 AI 任务的群组 I/O 交给存储层](posts/aiturbo-fast26-grouped-io.md) | `FAST 2026` · `云存储` · `KV Cache` · `AI 基础设施` |
| 2026-10-08 | [DCQCN 论文精读：无损 RDMA 为什么还需要拥塞控制](posts/dcqcn-sigcomm-2015.md) | `RDMA` · `RoCE` · `DCQCN` · `拥塞控制` |
| 2026-10-07 | [CPU 缓存一致性：从 MESI 到 MOESI](posts/cpu-cache-coherence-mesi-moesi.md) | `CPU` · `缓存一致性` · `MESI` · `MOESI` |
| 2026-10-03 | [RoCEv2 拥塞控制详解：ECN、CNP、DCQCN 与 PFC](posts/rocev2-congestion-control.md) | `RoCE` · `RDMA` · `拥塞控制` · `DCQCN` |
| 2026-09-29 | [RoCEv1 与 RoCEv2：从以太网二层交换到三层路由](posts/rocev1-rocev2-ethernet-l2-l3.md) | `RoCE` · `RDMA` · `以太网` · `交换与路由` |
| 2026-09-28 | [SR-IOV RDMA 虚拟化原理：从 VF 直通到内存隔离](posts/sriov-rdma-virtualization.md) | `SR-IOV` · `RDMA` · `虚拟化` · `IOMMU` |
| 2026-09-28 | [线性注意力机制：从矩阵重排到递推记忆](posts/linear-attention-principles.md) | `线性注意力` · `Transformer` · `GLA` · `DeltaNet` |
| 2026-09-27 | [Vistara 论文解读：CXL 扩容的收益、边界与工程代价](posts/vistara-cxl-memory-expansion.md) | `CXL` · `内存管理` · `Linux` · `计算机体系结构` |
| 2026-09-27 | [Rust Send 与 Sync：从所有权理解线程安全](posts/rust-send-sync.md) | `Rust` · `并发` · `Send` · `Sync` |
| 2026-09-27 | [jemalloc 内存分配链路：tcache、bin、arena 与 extent](posts/jemalloc-allocation-chain.md) | `jemalloc` · `内存管理` · `Linux` · `C` |
| 2026-09-26 | [C++20 协程：理解 co_await、promise 与生命周期](posts/cpp20-coroutines-lifetime-and-await.md) | `C++` · `C++20` · `协程` · `RAII` |
| 2026-09-24 | [论文阅读A Performance Characterization of External KV Caching for vLLM with NVMe SSDs](posts/py-kvcache-paper-reading.md) | `论文阅读` · `KV Cache` · `vLLM` · `NVMe` |
| 2026-09-21 | [jemalloc 原理详解：从小对象分配到页面回收](posts/jemalloc-memory-management.md) | `jemalloc` · `内存管理` · `Linux` · `性能优化` |
| 2026-09-13 | [C++ 实现 SPSC 与 MPSC：从所有权交接到内存序](posts/cpp-spsc-mpsc-queues.md) | `C++` · `并发` · `内存模型` · `队列` |
| 2026-09-12 | [从提示词到下一个 token：nano-vLLM 请求生命周期、KV cache 与 batch 时序](posts/nano-vllm-request-lifecycle.md) | `nano-vLLM` · `LLM 推理` · `KV Cache` · `Continuous Batching` |
| 2026-09-12 | [读懂 Linux DMA API：地址映射、内存一致性，以及 Pin 为什么能加速传输](posts/linux-dma-api-and-pinned-memory.md) | `Linux` · `DMA` · `IOMMU` · `CUDA` |
| 2026-09-12 | [BaM 深入解析：GPU 如何自主驱动 NVMe，并把 SSD 变成按需访问的后备内存](posts/bam-gpu-initiated-storage-deep-dive.md) | `BaM` · `GPU I/O` · `NVMe` · `CUDA` |
| 2026-09-10 | [NUMA 是什么？从内存访问距离到 LMCache 的实际用法](posts/numa-principles-and-lmcache.md) | `NUMA` · `LMCache` · `KV Cache` · `内存管理` |
| 2026-09-10 | [LMCache 三种 L1MemoryManager 源码解析：DRAM、Device-DAX 与 GDS](posts/lmcache-l1-memory-managers.md) | `LMCache` · `内存管理` · `Device-DAX` · `GDS` |
| 2026-09-09 | [LMCache RawBlockBackend 源码解析：读写链路与优化边界](posts/lmcache-rust-raw-block-backend.md) | `LMCache` · `Rust` · `io_uring` · `NVMe` |
| 2026-09-07 | [从原理到实战：用 Rust 理解 io_uring 异步 I/O](posts/io-uring-principles-and-rust-random-read.md) | `Linux` · `io_uring` · `Rust` · `异步 I/O` |
| 2026-09-06 | [vLLM 与 LMCache MP 模式如何对接：从调度器到缓存服务的数据链路](posts/vllm-lmcache-mp-integration.md) | `vLLM` · `LMCache` · `KV Cache` · `多进程` |
| 2026-09-06 | [LMCache LazyMemoryAllocator 源码分析：延迟锁页、分配释放与内存碎片](posts/lmcache-lazy-memory-allocator.md) | `LMCache` · `内存管理` · `Pinned Memory` · `大模型推理` |
| 2026-09-05 | [为什么 Rust + Tokio 更适合 Mooncake 这种 I/O 密集型工作](posts/why-rust-tokio-fits-mooncake.md) | `Rust` · `Tokio` · `Mooncake` · `异步 I/O` |
| 2026-09-05 | [Linux FUSE 原理与 I/O 链路：控制面、数据面、复制次数及优化](posts/linux-fuse-io-path-and-copy-optimization.md) | `Linux` · `FUSE` · `文件系统` · `I/O` |
| 2026-09-04 | [PagedAttention 与 RadixCache 原理：从分页 KV 管理到跨请求前缀复用](posts/pagedattention-radixcache-principles.md) | `PagedAttention` · `RadixCache` · `vLLM` · `SGLang` |
| 2026-09-04 | [LMCache MP 模式详解：CUDA IPC、共享内存与 Pickle 如何传输 KV Cache](posts/lmcache-mp-transfer-paths.md) | `LMCache` · `vLLM` · `KV Cache` · `CUDA IPC` |
| 2026-09-03 | [Tutti 源码阅读（二）：GPU 如何直接驱动 NVMe 队列](posts/tutti-snvme-source-reading.md) | `Tutti` · `源码阅读` · `NVMe` · `GPU I/O` |
| 2026-09-03 | [Tutti 源码阅读（一）：StorageRuntime 如何组织 KV Cache I/O](posts/tutti-runtime-source-reading.md) | `Tutti` · `源码阅读` · `StorageRuntime` · `KV Cache` |
| 2026-09-03 | [Tutti 论文阅读：让 SSD KV Cache 真正服务长上下文推理](posts/tutti-paper-reading.md) | `Tutti` · `KV Cache` · `LLM Serving` · `NVMe` |
| 2026-09-03 | [分布式文件系统中的 rename 为什么会冲突：从文件到目录](posts/distributed-filesystem-rename-conflicts.md) | `分布式文件系统` · `GPFS` · `Spectrum Scale` · `rename` |
| 2026-09-02 | [分布式 AI 训练通信原语：AllReduce、AllGather、ReduceScatter 与 AllToAll](posts/distributed-training-collective-communication.md) | `分布式训练` · `PyTorch` · `NCCL` · `AllReduce` |
| 2026-09-01 | [Rust Trait 与 C++ 继承：差异、取舍与选择](posts/rust-trait-vs-cpp-inheritance.md) | `Rust` · `C++` · `Trait` · `继承` |
| 2026-09-01 | [从 Store Buffer 与 Invalidate Queue 理解 C++ 内存序](posts/cpp-memory-order-acquire-release.md) | `C++` · `并发编程` · `内存模型` · `CPU 架构` |
| 2026-08-31 | [CUDA Event：GPU 时间线上的事件、同步原理与实战](posts/cuda-event-principles-demo.md) | `CUDA` · `GPU` · `并行计算` · `性能优化` |
| 2026-08-30 | [SGLang 双 Stream 重叠调度：如何把 CPU 后处理藏到 GPU 计算背后](posts/sglang-overlap-scheduling.md) | `SGLang` · `LLM` · `推理系统` · `CUDA` |
| 2026-08-28 | [SAC：面向稀疏注意力大模型的 CXL 解耦 KV Cache 系统](posts/sac-cxl-sparse-attention.md) | `SAC` · `CXL` · `KV Cache` · `稀疏注意力` |
| 2026-08-28 | [Mooncake 中的协程：从 coro_rpc 到同步接口桥接](posts/mooncake-coroutines.md) | `Mooncake` · `C++` · `协程` · `coro_rpc` |
| 2026-08-27 | [tiny-llm：在 Apple Silicon 上从 Transformer 算子走到推理系统与 Agent](posts/tiny-llm-source-reading.md) | `LLM` · `推理系统` · `MLX` · `Apple Silicon` |
| 2026-08-26 | [NVIDIA Dynamo 源码阅读（二）：分布式运行时如何组织服务与请求](posts/nvidia-dynamo-runtime-source-reading.md) | `NVIDIA Dynamo` · `Rust` · `分布式运行时` · `源码阅读` |
| 2026-08-26 | [NVIDIA Dynamo 源码阅读（三）：KV-aware Router 如何选择 Worker](posts/nvidia-dynamo-kv-aware-router-source-reading.md) | `NVIDIA Dynamo` · `KV Cache` · `路由算法` · `源码阅读` |
| 2026-08-26 | [NVIDIA Dynamo 源码阅读（四）：Prefill/Decode 分离与 KV 传输](posts/nvidia-dynamo-disaggregated-serving-source-reading.md) | `NVIDIA Dynamo` · `Disaggregated Serving` · `NIXL` · `源码阅读` |
| 2026-08-26 | [NVIDIA Dynamo 源码阅读（一）：数据中心级推理栈的整体架构](posts/nvidia-dynamo-architecture-overview.md) | `NVIDIA Dynamo` · `LLM Serving` · `分布式推理` · `源码阅读` |
| 2026-08-26 | [从朴素循环到硬件极限：GEMM / GEMV 高性能算子优化指南](posts/gemm-gemv-optimization.md) | `GEMM` · `GEMV` · `CUDA` · `SIMD` |
| 2026-08-25 | [Rust 异步编程原理：Future、状态机、Waker 与 Executor](posts/rust-async-state-machine.md) | `Rust` · `异步编程` · `Future` · `状态机` |
| 2026-08-25 | [Mini-SGLang 源码阅读（五）：模型层、Tensor Parallel 与自定义 Kernel](posts/mini-sglang-source-reading-tensor-parallel.md) | `Mini-SGLang` · `Tensor Parallel` · `CUDA Kernel` · `源码阅读` |
| 2026-08-25 | [Mini-SGLang 源码阅读（二）：Scheduler、Continuous Batching 与 Chunked Prefill](posts/mini-sglang-source-reading-scheduler.md) | `Mini-SGLang` · `Scheduler` · `Continuous Batching` · `源码阅读` |
| 2026-08-25 | [Mini-SGLang 源码阅读（一）：一次 LLM 请求如何穿过推理引擎](posts/mini-sglang-source-reading-request-lifecycle.md) | `Mini-SGLang` · `LLM Serving` · `推理引擎` · `源码阅读` |
| 2026-08-25 | [Mini-SGLang 源码阅读（三）：Paged KV Cache 与 Radix Prefix Cache](posts/mini-sglang-source-reading-kv-cache.md) | `Mini-SGLang` · `KV Cache` · `Radix Cache` · `源码阅读` |
| 2026-08-25 | [Mini-SGLang 源码阅读（四）：Engine、Attention Backend 与 CUDA Graph](posts/mini-sglang-source-reading-engine.md) | `Mini-SGLang` · `Attention` · `CUDA Graph` · `源码阅读` |
| 2026-08-24 | [vLLM 与 Mooncake 对接源码解读：Prefill/Decode 分离中的 KV Cache 如何跨节点传输](posts/vllm-mooncake-integration.md) | `vLLM` · `Mooncake` · `KV Cache` · `RDMA` |
| 2026-08-24 | [Phoenix 源码解读：把 GPU 显存变成 Linux I/O 可直达的内存](posts/phoenix-source-code-reading.md) | `GPU Direct Storage` · `CUDA` · `Linux 内核` · `io_uring` |
| 2026-08-24 | [Phoenix 论文阅读：一种不使用伪缓冲区的 GPU Direct Storage 重构方案](posts/phoenix-paper-chinese-translation.md) | `GPU Direct Storage` · `P2P-DMA` · `ZONE_DEVICE` · `Linux 内核` |
| 2026-08-24 | [Mooncake Store 源码阅读（二）：Put 写入链路与对象原子性](posts/mooncake-store-source-reading-put-path.md) | `Mooncake` · `KV Cache` · `对象存储` · `源码阅读` |
| 2026-08-24 | [Mooncake Store 源码阅读（四）：Master 持久化、快照与热备恢复](posts/mooncake-store-source-reading-master-ha.md) | `Mooncake` · `高可用` · `元数据` · `源码阅读` |
| 2026-08-24 | [Mooncake Store 源码阅读（三）：Get、副本选择与淘汰回收](posts/mooncake-store-source-reading-get-eviction.md) | `Mooncake` · `KV Cache` · `缓存淘汰` · `源码阅读` |
| 2026-08-24 | [Mooncake Store 源码阅读（一）：从对象存储接口到控制面与数据面](posts/mooncake-store-source-reading-architecture.md) | `Mooncake` · `KV Cache` · `分布式存储` · `源码阅读` |
| 2026-08-24 | [FMS 2026 深度解读：AI 正在重构内存与存储层级](posts/fms-2026-core-trends.md) | `FMS 2026` · `HBM` · `HBF` · `CXL` |
| 2026-08-21 | [Rust Tokio 深入解析：运行时原理、并发模型与最佳实践](posts/rust-tokio-runtime-and-best-practices.md) | `Rust` · `Tokio` · `异步编程` · `并发` |
| 2026-08-21 | [PCIe BAR 深入解析：从设备地址窗口到 DMA 与 GPUDirect Storage](posts/pcie-bar-dma-gds.md) | `PCIe` · `BAR` · `DMA` · `IOMMU` |
| 2026-08-21 | [nvidia-fs 源码阅读（二）：GPU 内存注册、影子页与 DMA 映射](posts/nvidia-fs-source-code-reading-memory-dma.md) | `NVIDIA` · `GPUDirect Storage` · `GDS` · `nvidia-fs` |
| 2026-08-21 | [nvidia-fs 源码阅读（三）：文件 I/O、批处理、完成路径与诊断](posts/nvidia-fs-source-code-reading-io.md) | `NVIDIA` · `GPUDirect Storage` · `GDS` · `nvidia-fs` |
| 2026-08-21 | [nvidia-fs 源码阅读（一）：模块初始化、设备接口与整体架构](posts/nvidia-fs-source-code-reading-architecture.md) | `NVIDIA` · `GPUDirect Storage` · `GDS` · `nvidia-fs` |
| 2026-08-21 | [Mooncake Transfer Engine 源码阅读（四）：TENT 下一代架构如何重构传输引擎](posts/mooncake-transfer-engine-source-reading-tent.md) | `Mooncake` · `TENT` · `Transfer Engine` · `QoS` |
| 2026-08-21 | [Mooncake Transfer Engine 源码阅读（二）：Segment、内存注册与元数据服务](posts/mooncake-transfer-engine-source-reading-segment-metadata.md) | `Mooncake` · `Transfer Engine` · `Segment` · `Metadata` |
| 2026-08-21 | [Mooncake Transfer Engine 源码阅读（三）：RDMA、TCP 与请求完成状态机](posts/mooncake-transfer-engine-source-reading-rdma-tcp.md) | `Mooncake` · `Transfer Engine` · `RDMA` · `TCP` |
| 2026-08-21 | [Mooncake Transfer Engine 源码阅读（一）：统一传输 API 与整体架构](posts/mooncake-transfer-engine-source-reading-architecture.md) | `Mooncake` · `Transfer Engine` · `KV Cache` · `RDMA` |
| 2026-08-20 | [uGDS 原理解析：在用户态打通 NVMe SSD 与 GPU 显存](posts/ugds-userspace-gpu-direct-storage.md) | `uGDS` · `GPU Direct Storage` · `NVMe` · `CUDA` |
| 2026-08-20 | [GDS、GIDS 与 uGDS 有什么区别：从数据直达、GPU 发起到用户态 NVMe](posts/gds-gids-ugds-comparison.md) | `GDS` · `GIDS` · `uGDS` · `GPUDirect Storage` |
| 2026-08-19 | [NVIDIA GPUDirect Storage（GDS）详解：让存储数据绕过 CPU 直达 GPU](posts/nvidia-gpudirect-storage-gds.md) | `NVIDIA` · `GPUDirect Storage` · `GDS` · `GPU` |
| 2026-08-19 | [NVIDIA GPU-Initiated Data Storage（GIDS）详解：让 GPU Kernel 主动访问存储](posts/nvidia-gpu-initiated-data-storage-gids.md) | `NVIDIA` · `GIDS` · `GPU-Initiated Data Storage` · `GPU` |
| 2026-08-14 | [FoundationDB 中有 Undo 和 Redo 吗？从 TLog、MVCC 到故障恢复](posts/foundationdb-undo-redo.md) | `FoundationDB` · `数据库` · `事务` · `Undo` |
| 2026-08-14 | [FoundationDB 事务如何实现？从源码看 GRV、Resolver、TLog 与 Storage Server](posts/foundationdb-transaction-implementation.md) | `FoundationDB` · `数据库` · `事务` · `MVCC` |
| 2026-08-14 | [数据库 MVCC 原理与实现：版本链、事务快照和可见性判断](posts/database-mvcc-principles-and-implementation.md) | `数据库` · `MVCC` · `事务` · `并发控制` |
| 2026-08-14 | [3FS 如何使用 FoundationDB：元数据模型、事务与并发控制](posts/3fs-foundationdb-metadata-design.md) | `3FS` · `FoundationDB` · `分布式文件系统` · `元数据` |
| 2026-08-11 | [哈希碰撞概率与生日界：从公式到 SHA-256 / XXH128 实测](posts/hash-collision-birthday-bound.md) | `哈希` · `密码学` · `性能` · `生日界` |

</div>
