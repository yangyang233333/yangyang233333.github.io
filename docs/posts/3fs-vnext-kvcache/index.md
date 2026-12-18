---
title: "3FS vnext 的 KVCache 实现：从前缀查找到纠删码写入"
date: 2026-12-19
tags: ["3FS", "KV Cache", "大模型推理", "纠删码", "源码阅读"]
description: "跟踪一个 128 KiB 的 KV 缓存块，分析 3FS 如何选链、提交分片、修复缺失数据，以及为什么 check 命中后仍可能读不到。"
---

以一个 128 KiB 的 KV 缓存块为例，看 3FS 如何定位、读写和回收数据。

## 1. 推理引擎与 3FS 的分工

假设两次请求带着同一份长文档，只在最后问了不同的问题。推理引擎把文档对应的注意力 Key、Value 张量分成 A、B、C 三块。第二次请求到来时，如果三块都能读回来，就可以复用这段前缀的计算结果。

假如只查到 A 和 C 呢？

3FS 会逐项返回结果。对于要求从头连续复用的推理引擎，能直接复用的前缀只到 A。**哪些 token 属于同一块、怎样生成键、遇到缺口从哪里重算，都由推理引擎决定。** 3FS 接收的是已经生成的键和一段字节，称为一个 blob。下文的 A、B、C 是示意键，不是 DeepSeek 线上使用的哈希格式。

3FS 以前把 KVCache 存成普通文件。`vnext` 分支增加了专用客户端，直接调用存储服务的 chunk 接口。以提交 `690c46a` 为准，应用调用 `createFromMgmtd` 取得运行配置，客户端从管理服务 `mgmtd` 获取路由，再用 `open_table` 打开一张逻辑表。读写单个块时，客户端自己算出目标存储链，不必按文件路径查目录和 inode。

### 1.1 前缀关系与对象键

`BlobKey` 包含当前块的 `key`、整棵树的 `root` 和当前深度 `depth`。写请求还可以带上 `parentKey`，它也是一个完整的 `BlobKey`。在单机示例的 `bench_demo` 表里，三块可以这样表示：

| key | root | depth | parentKey (key, root, depth) | 物理键 |
| --- | --- | --- | --- | --- |
| A | A | 0 | 无 | bench_demo:A |
| B | A | 1 | (A, A, 0) | bench_demo:B |
| C | A | 2 | (B, A, 1) | bench_demo:C |

根节点要求 `key` 等于 `root`。写 C 时，客户端直接用请求中的两组字段检查父子节点是否同根、父节点是否浅一层，然后把父节点的键值 B 存入 C 的元数据。它无需先读 B 来证明父节点存在，读 C 也不会沿着父键找回 B。

物理键只拼接表名、冒号和当前键。`root` 可以影响路由，但不会拼进物理键。若两棵树都用字符串 `B` 表示各自的第二块，一旦落到同一条链，就会指向同一个对象。因此调用方要让键能区分不同上下文，不能只用块序号。

### 1.2 四类 chunk

客户端在物理键前加一个类型字节，区分同一对象的几类记录。CR 指链式复制，EC 指纠删码。无论数据走哪条路径，客户端都先通过 CR 链上的元数据判断对象是否可见。

| 前缀 | 记录 | 存放内容 |
| --- | --- | --- |
| `0x10` | DataChunk | 非空 CR 对象的完整数据 |
| `0x11` | MetaChunk | 长度、存储类型、校验值、树关系等 |
| `0x12` | GcChunk | 进行中的 EC 写入、待清理的旧分片 |
| `0x13` | ECFragmentChunk | 各条 EC 链上的数据片或校验片 |

这里有两个容易混淆的状态。长度为零的对象可以只有 MetaChunk，查询仍然命中。反过来，哪怕所有 EC 分片都写完了，只要还没提交 MetaChunk，查询就会报缺失。

## 2. 从根键到存储链

### 2.1 两次哈希

单机示例选用 `hash_v3`，表配置的默认值则是 `hash_v1`。两者不能混用。映射算法决定了去哪里找已有对象，改配置并不会搬走旧数据。

`HashV3ChainMapper` 把按顺序排列的 CR 链 ID 数组切成若干个分区，每个分区包含 `chains_per_tree` 条链。数组长度必须是分区宽度的整数倍。客户端用 SpookyHashV2 算两次哈希：

1. 对带表名前缀的根键做哈希，种子为 0，除以分区数取余，得到分区号。
2. 对带表名前缀的当前键做哈希，种子为 1，除以分区宽度取余，得到区内偏移。

分区号乘以分区宽度，再加上区内偏移，就得到数组下标。`depth` 不参与这个映射。同一棵树只用一个分区，分支上不同的键仍能分散到多条链。

示例的 CR 链 ID 数组是 `[1, 2, 3, 4]`，每棵树用 4 条链，恰好只有一个分区。代入前面的键，A 落在链 3，B 和 C 都落在链 2。它们共用一条链，但物理键不同。

### 2.2 根节点的分布偏斜

为什么两次哈希要用不同的种子？旧的 `hash_v2` 两次都用 0。对根节点来说，当前键就是根键，两次哈希会得到同一个数。

假设有 750 条链，每个分区 75 条，共 10 个分区。一个哈希值除以 10 余 3，除以 75 的余数就只能是 3、8、13，依次加 5，直到 73。因为 10 和 75 的最大公约数是 5，选定分区后，根节点只能用其中的 15 条链。

按仓库的分布测试构造了 100 万个根键，表名为 `test`，键从 `root_0` 到 `root_999999`。本地单独编译两个 mapper 的下标计算逻辑，使用该提交锁定的 Folly 哈希实现，统计至少收到一个根键的链数。

| 总链数 | 分区宽度 | hash_v2 | hash_v3 |
| --- | --- | --- | --- |
| 750 | 75 | 150 | 750 |
| 4500 | 150 | 150 | 4500 |

第二组的链数是第一组的 6 倍，旧算法分配给根键的链数却没变。这个实验只统计根键的落点，没有启动 3FS 集群，也没有测吞吐量。不同种子消除了取余带来的约束，但同一个热门键仍会反复落到同一条 CR 链上。

## 3. 写入与提交

`KvCacheClient::write` 给批次里的每个对象生成独立的写入标识 ETag。`writeImpl` 先读目标 CR 链上的 MetaChunk 和 GcChunk，判断是否已有版本、是否有其他写入正在进行，再按数据长度选路径。默认阈值是 64 KiB，单机示例也用这个值。

### 3.1 小对象的单链更新

假设 B 只有 32 KiB，`writeCR` 把 DataChunk 和 MetaChunk 放进同一条 CR 链上的一次原子更新 `multiUpdate`。新建时要求元数据不存在；覆盖时要求它的 ETag 仍等于之前读到的值。这种先比较版本、再更新的方式称为 CAS。

虽然数据写本身没有版本条件，但元数据的条件一旦失败，整批更新都会失败。两个写者同时创建 B，输掉竞争的一方不会单独覆盖胜者的数据。这个原子性只覆盖本次单链更新，不保证 A、B、C 一起成功。

长度为零时也走 `writeCR`，即使 EC 阈值设成了 0。此时客户端把删除旧 DataChunk 和写入新 MetaChunk 放在同一批里。

### 3.2 大对象的跨链提交

现在把 B 换成 128 KiB。非空对象达到阈值就走 `writeEC`。示例把 4 条 CR 链映射到由链 5、6、7 组成的 EC 组，采用 2 个数据片加 1 个校验片。B 的元数据仍在链 2，数据则拆成两个 64 KiB 的片，再生成一个同样大小的校验片。

![3FS 客户端先在 CR 链登记 GcChunk，再写三个 EC 分片，最后在 CR 链提交 MetaChunk](ec-commit.png)

分片和元数据分布在不同链上，没法在同一次单链更新里一起提交。客户端用写入 ETag 标识这批数据的版本，另用 `gcEtag` 标识 GcChunk 的版本，判断写入期间有没有人接管清理工作。`writeEC` 分三步处理：

1. **登记写入。** 在 CR 链上创建或更新 GcChunk。首次写入要求 MetaChunk 不存在；覆盖时按旧 ETag 移除 MetaChunk。如果旧版本是 CR 对象，同时移除旧 DataChunk。
2. **写入分片。** 客户端编码后并行写各条 EC 链。默认 `max_tolerated_failures` 为 0，示例要等三个分片都写成功。读时允许缺一片，不代表写时可以少写一片。
3. **提交元数据。** 在 CR 链上创建新 MetaChunk，并用登记时的 `gcEtag` 有条件地删除或更新 GcChunk。两个动作必须一起成功。若还有旧分片要删，保留一份清理记录，所以已提交的 MetaChunk 也能和 GcChunk 共存。

**EC 覆盖写有一段查不到 B 的窗口。** 第一步已移除旧元数据，第三步才提交新元数据。另一个客户端如果恰好在这期间查 B 的 MetaChunk，既查不到旧版，也查不到新版。开头的 A、C 命中而 B 缺失，就可能发生在这里。已经取到旧元数据的在途读取，还要看它读到的分片是否匹配旧版本。

默认配置下，已有版本创建不足 30 秒时，普通覆盖请求会收到 `kBlobAlreadyExists`，不会进入上述流程。

### 3.3 超时与重试

如果第三步已成功，客户端却没收到响应，怎么判断要不要重写？同一次 `write` 的内部重试会复用写入 ETag。重新读取 MetaChunk 后，若 ETag、长度和校验值都匹配，客户端就认定上次已经提交。应用重新调用一次 `write` 会生成新的 ETag，不能套用这个判断。

如果写进程在第二步崩溃，GC 扫描发现 GcChunk 可能仍有活跃写者，会先给它留出宽限期，默认 300 秒。超时后，`processGcChunk` 通过 CAS 把记录改成可清理状态，换掉 `gcEtag`，再清理分片。即使原写者此时恢复，它拿着旧 `gcEtag` 也无法完成第三步。

## 4. 从查询命中到数据可用

### 4.1 批量探测

`KvCacheLibImplClient::check` 把一批键交给 `KvCacheClient::read`，设置 `metaOnly=true`。默认开启的 `checkFastPath` 直接批量读取 MetaChunk，跳过常规的逐对象事务流程，按输入下标填回结果。SDK 把空结果转换成 `kChunkNotFound`，其他错误则保留各自的状态码。

命中时，SDK 从元数据返回对象长度、父键和用户属性。它没有取回任何 KV 张量，也没有锁住这个版本。真正调用 `read` 时，客户端会重新读元数据。两次调用之间，B 可能已经被覆盖或淘汰。

### 4.2 读缓冲区与版本校验

即使没人修改 B，按 `check` 返回的 128 KiB 分配缓冲区，读示例中的 EC 对象仍会失败。

应用通过 `register_io_buf` 注册 RDMA 缓冲区。对于有 `k` 个数据片、`m` 个校验片的对象，单片长度是原始长度除以 `k` 后向上取整。`readEC` 要求缓冲区能容纳全部 `k + m` 个分片，供恢复时使用。**B 的有效数据是 128 KiB，缓冲区至少要有 192 KiB。** 只有 128 KiB 时，客户端在发出分片读之前就返回 `kInvalidArg`。预留三片空间不等于每次都要传输三片。

CR 对象没有这笔校验片开销。默认配置下，客户端先取元数据，再单独读 DataChunk。如果数据缺失或 ETag 对不上，`readAndValidateCRData` 会再查一次元数据。版本已变，就按并发冲突重试；版本没变而数据仍对不上，就报错。这样正常读取不用为了排除并发覆盖再读一遍元数据。

### 4.3 分片恢复与修复

读 EC 对象时，客户端从映射表推导分片位置。若对象单独记录了 EC 组，客户端则从 MetaChunk 里的 `ec_groups` 解析位置。

默认配置下，客户端从可用链中选出 `k` 条并行读取，优先选数据片。若路由中连 `k` 条可用链都没有，直接报链不可用。发出读取后，只有读成功且 ETag 匹配的分片才算数。首轮凑不够 `k` 片，才转入 `readECWithFullScan`，补查未读和临时失败的分片。

仍以 B 的 2+1 编码为例，假设元数据版本没有变化：

| 分片结果 | 客户端的处理 |
| --- | --- |
| 两个数据片都可用 | 直接取数据，默认校验完整对象 |
| 一个数据片缺失，另一个数据片和校验片可用 | 解码还原缺片，校验后可返回数据 |
| 一片可用，另外两片超时 | 数量不足，但不能断定数据丢失，按临时错误处理 |
| 两片确定缺失或版本不符 | 超过一个校验片的恢复能力，尝试有条件地清理对象并报不可恢复 |

客户端在内存中还原出 B 后，存储端可能仍然少一片。只有确认分片缺失或版本不符时，客户端才考虑写回。`maybeReconstructOnRead` 会检查抽样概率、带宽额度和剩余时间。写回前还要重读 MetaChunk，发现元数据已消失或版本已变就放弃修复，以免把旧数据写回去。即使跳过写回，本次读取也能成功。

## 5. 缓存淘汰与并发访问

清理中断写入留下的分片，和为了腾空间淘汰可读的对象，是两项独立的工作。单机示例里的 `gc_worker` 打开了 `enable_gc`，却关闭了 `enable_evict`。照着示例运行能看到残留记录的清理，不能据此验证容量淘汰。

### 5.1 两个访问时间

探测 A、B、C 之后，引擎可能只读 A。如果每次探测都等同于实际读取，C 即使从未被复用，也会因为反复出现在候选列表里而显得很热。

3FS 为 MetaChunk 维护两种访问时间。普通 `read` 更新主时间，`check` 更新次时间。离线任务还可以用 `WITHOUT_TOUCH` 读取，不更新访问时间和访问次数。

GC 只在次时间还有效时取两者中较晚的一个，过期后只看主时间。假设采用默认的 10 分钟有效期，B 最后一次读取在 09:00，最后一次探测在 09:58。10:00 扫描时，B 的有效访问时间是 09:58；到 10:09，如果没人再访问，计算依据就退回 09:00。**过期的是探测的影响，B 本身并不在第 10 分钟自动删除。**

### 5.2 逐链筛选与条件删除

`GcChainProcessor` 先从链头列出对象，再合并其他服务副本的访问时间。它优先保留高优先级的对象，同优先级先保留有效年龄较小的对象，再按深度从浅到深排。扫描按这个顺序尝试保留对象，检查容量水位、表预算和热点根键限额等适用规则。任一规则不允许保留，才把对象列为删除候选。

扫描和删除之间还有一段时间。假设 10:00:00 开始扫描，B 被选中，10:00:03 又有人读了 B。GC 请求携带扫描到的元数据 ETag，并把主、次访问时间的上限都设为扫描开始的秒数。存储引擎发现版本不符，或任一时间超过上限，就拒绝这次删除。这个判断精确到秒，同一秒内的先后不能靠它区分。

排查前缀复用率时，可以把三项计数分开：`check` 命中了几块，`read` 真正读回了几块，引擎最终复用了多少连续前缀 token。开头的例子里，A 和 C 算两次命中，但只有 A 里的 token 能直接省去前缀计算。

## 参考资料

- [3FS vnext：专用 KVCache 客户端与生产部署说明](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/README.md)
- [单机示例：CR 与 2+1 EC 的映射配置](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/deploy/demo/kvcache/README.md#L152-L198)
- [KvCacheLib.h：应用层接口与缓冲区约定](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/lib/KvCacheLib.h#L20-L134)
- [KvCacheBlobMeta.h：chunk 类型与对象布局](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheBlobMeta.h#L43-L98)
- [KvCacheChainMapping.h：两级哈希与选链算法](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheChainMapping.h#L207-L290)
- [TestKvCacheChainMapping.cc：根节点分布用例](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/tests/kvcache/TestKvCacheChainMapping.cc#L631-L694)
- [KvCacheWrite.cc：写入决策、覆盖与提交](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheWrite.cc#L138-L735)
- [KvCacheCheck.cc：元数据批量探测](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheCheck.cc#L197-L378)
- [KvCacheRead.cc：版本检查、分片恢复与读修复](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheRead.cc#L715-L1057)
- [KvCacheReconstruct.cc：写回前的版本复查](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheReconstruct.cc#L64-L148)
- [TestKvCacheClient.cc：分片丢失与读修复测试](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/tests/kvcache/TestKvCacheClient.cc#L2326-L2463)
- [KvCacheGC.cc：中断写入的接管与清理](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheGC.cc#L287-L397)
- [GcChainProcessor.cc：保留顺序与条件淘汰](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/gc_worker/service/GcChainProcessor.cc#L747-L829)
- [engine.rs：存储端 ETag 与访问时间检查](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/storage/chunk_engine/src/core/engine.rs#L742-L773)
