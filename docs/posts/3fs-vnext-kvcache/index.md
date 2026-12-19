---
title: "3FS vnext 的 KVCache 实现：从前缀查找到纠删码写入"
date: 2026-12-19
tags: ["3FS", "KV Cache", "大模型推理", "纠删码", "源码阅读"]
description: "跟踪一个 128 KiB 的 KV 缓存块，分析 3FS 如何选链、提交分片、修复缺失数据，以及为什么 check 命中后仍可能读不到。"
---

以一个 128 KiB 的 KV 缓存块为例，看 3FS 如何定位、读写和回收数据。

## 1. 推理引擎与 3FS 的分工

两次请求带着同一份长文档，只有最后的问题不同。假设推理引擎把文档前缀对应的注意力 Key、Value 张量分成 A、B、C 三块。第二次请求批量查询这三块，结果是 A 和 C 命中，夹在中间的 B 却没找到。能跳过多少计算？

对于要求从头连续复用的引擎，即便 A 和 C 都能读回来，也只能直接复用 A。**3FS 回答的是每个对象能否找到，推理引擎决定能复用多长的前缀。** 这两个问题的答案，有时只差一次还没完成的写入。

3FS 以前把 KVCache 存成普通文件。`vnext` 新增的专用客户端直接访问存储服务的 chunk 接口。应用用 `createFromMgmtd` 从管理服务取得配置和路由，调用 `open_table` 打开逻辑表。此后客户端可以根据键直接算出目标存储链，不用为每块数据查目录和 inode。

下文摘录自 DeepSeek 3FS 的 `vnext` 提交 `690c46a`。A、B、C 是为了说明调用过程起的名字，单机示例里的编码参数也不代表线上配置。

### 1.1 前缀关系与对象键

推理引擎负责切块、生成键，把每块数据当作一个二进制对象（blob）交给 3FS。假如另一份文档的前三块是 A、B、D，两份文档共享 A 和 B，从 B 开始分叉，C 和 D 就是同一棵前缀树上的两个子节点。

一个 `BlobKey` 有三个字段：当前块的 `key`、整棵树的 `root` 和当前深度 `depth`。写请求还可以带上父节点的完整 `BlobKey`。

| key | root | depth | parentKey (key, root, depth) | 物理键 |
| --- | --- | --- | --- | --- |
| A | A | 0 | 无 | bench_demo:A |
| B | A | 1 | (A, A, 0) | bench_demo:B |
| C | A | 2 | (B, A, 1) | bench_demo:C |

写 C 需要先确认 B 还在吗？`KvCacheClient.h` 里的 `KvBlobUpdate::validate` 对父键的检查到这里就结束了：

```cpp
if (parentKey) {
  RETURN_ON_ERROR(parentKey->validate());
  if (parentKey->root != key.root) {
    return makeError(StorageClientCode::kInvalidArg, "parentKey root mismatch");
  }
  if (key.depth == 0) {
    return makeError(StorageClientCode::kInvalidArg, "root node (depth=0) must not have parentKey");
  }
  if (parentKey->depth != key.depth - 1) {
    return makeError(StorageClientCode::kInvalidArg, "parentKey depth must be depth-1");
  }
}
return Void{};
```

这些判断只用请求里的字段：父子同根，父节点比子节点浅一层，根节点不能再指定父节点。客户端不会为此读一次 B。写入时，C 的元数据记下父键 B；以后即使 B 被单独淘汰，查询 C 也不必经过 B。

### 1.2 四类 chunk

`KvCacheKey.h` 的 `makePhysicalKey` 把 `bench_demo` 和 `B` 拼成 `bench_demo:B`。接着 `blobKeyToChunkId` 在物理键前加上 `0x10`，得到 `blobId`。`KvCacheBlobMeta.h` 的 `getKvChunkId` 复制这串字节，只改第一个字节，就得到了同一对象的其他记录 ID：

```cpp
auto id = blobId.data();
id[0] = chunkType;
return ChunkId(std::move(id));
```

| 前缀 | 记录 | 存放内容 |
| --- | --- | --- |
| `0x10` | DataChunk | 采用链式复制（CR）的非空对象的完整数据 |
| `0x11` | MetaChunk | 长度、存储类型、校验值和树关系等 |
| `0x12` | GcChunk | 进行中的写入、待清理的旧分片 |
| `0x13` | ECFragmentChunk | 纠删码（EC）的数据片或校验片 |

`root` 可以影响数据落在哪条链上，却没有拼进物理键。两棵树如果都用 `B` 代表第二块，一旦落在同一条链上，它们就会指向同一个对象。调用方需要让键能区分不同上下文，单用块序号不够。

## 2. 从根键到存储链

### 2.1 两次哈希

3FS 把保存同一份数据的存储目标按顺序组织成一条复制链，第一个目标叫链头。选链决定数据放在哪组目标上，链内复制决定这些目标怎样保存副本。下面的分区是客户端对多条链的分组，和一条链有几个副本无关。

单机示例 `bench_demo` 选用 `hash_v3`，而表配置的默认算法是 `hash_v1`。读取已有数据要沿用写入时的映射，改配置不会自动搬迁对象。

`KvCacheChainMapping.h` 的 `HashV3ChainMapper::getCRChain` 把 CR 链 ID 数组分成等宽的分区。通过非空和整除检查后，剩下的计算只有几行：

```cpp
auto numPartitions = tableSize / chainsPerTree;
auto physicalRoot = makePhysicalKey(table, key.root);
auto physicalKey = makePhysicalKey(table, key.key);
auto partitionIdx = static_cast<uint32_t>(
    folly::hash::SpookyHashV2::Hash64(physicalRoot.data(), physicalRoot.size(), 0) % numPartitions);
auto blobOffset = static_cast<uint32_t>(
    folly::hash::SpookyHashV2::Hash64(physicalKey.data(), physicalKey.size(), 1) % chainsPerTree);
auto chainIdx = partitionIdx * chainsPerTree + blobOffset;
return CrChainSelection{chainIdx, chains[chainIdx]};
```

`physicalRoot` 决定分区，`physicalKey` 决定区内偏移。`chainIdx` 是下标，`chains[chainIdx]` 才是链 ID。`depth` 没有参与这次计算。同一棵树的节点都在一个分区内，不同分支仍然可以用不同的链。

示例的 CR 链 ID 数组是 `[1, 2, 3, 4]`，`chains_per_tree` 为 4，恰好只有一个分区。把表格里的键代入，A 落在链 3，B 和 C 都落在链 2。后面无论把 B 拆成多少片，客户端都先去链 2 找它的 MetaChunk。

### 2.2 根节点的分布偏斜

两次 `Hash64` 最后一个参数分别是 0 和 1。旧的 `hash_v2` 两次都用 0。对根节点 A，`physicalRoot` 和 `physicalKey` 都是 `bench_demo:A`，用相同种子就会得到同一个数。

假设有 750 条链，每个分区 75 条，共 10 个分区。一个数除以 10 余 3，除以 75 的余数就只能是 3、8、13，依次加 5，直到 73。因为 10 和 75 的最大公约数是 5，选定分区后，根节点只能用其中的 15 条链。

下面两组配置取自 `TestKvCacheChainMapping.cc`。本地实验只运行两个 mapper 的下标计算逻辑和该版本锁定的 Folly 哈希实现。表名为 `test`，输入为 `root_0` 到 `root_999999` 共 100 万个根键，统计至少收到一个根键的链数：

| 总链数 | 分区宽度 | hash_v2 | hash_v3 |
| --- | --- | --- | --- |
| 750 | 75 | 150 | 750 |
| 4500 | 150 | 150 | 4500 |

第二组有 30 个分区，每个分区只有 5 种偏移可选，所以旧算法依旧只用到 150 条链。这个限制针对根键，不能推到任意子节点。实验也只测了落点，没有启动集群测吞吐。换种子能打破两次取余的约束，却不会把同一个热门键分散到多条 CR 链上。

## 3. 写入与提交

`KvCacheClient::write` 给批次里的每个对象分配独立的写入标识 ETag。`KvCacheWrite.cc` 中的 `writeImpl` 先取 MetaChunk 和 GcChunk，检查是否已有版本、是否有其他写者，再按长度选路径：

```cpp
const bool isWriteCr = blob.dataLength == 0 || blob.dataLength < config.direct_write_ec_threshold;
```

默认阈值和示例配置都是 64 KiB。正好 64 KiB 就走 EC。即使把阈值设成 0，零长度对象也走 CR，只保留元数据。**空对象仍然能命中，缺失对象则没有可读的元数据。**

### 3.1 小对象的单链更新

先看一个对照：假如 B 只有 32 KiB，`writeCR` 会把 DataChunk 写入和 MetaChunk 更新放进同一个 `updates` 数组。数据写没有附带旧版本条件，防止两个写者互相覆盖的检查放在了元数据上：

```cpp
auto metaOp = context.createInlineWrite(chainId,
                                        blobId,
                                        KvMetaChunk,
                                        meta,
                                        existingMeta ? UpdateFlags{} : UpdateFlags::FailIfExists,
                                        existingMeta ? existingMeta->etag : "",
                                        newEtag);
CO_RETURN_ON_ERROR(metaOp);
updates.push_back(std::move(*metaOp));
```

不存在旧版本时，`FailIfExists` 要求创建时仍然不存在。已有版本时，`existingMeta->etag` 要求存储端的版本没变才允许更新，这就是比较并交换（CAS）。随后 `writeCR` 在同一条链上提交整批操作：

```cpp
co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeCR);

CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));
```

假设两个写者都读到了 B 的版本 E1，先提交者把它换成 E2。后提交者仍拿 E1 作条件，元数据更新失败，同一批里的数据写也不会单独生效。原子性只覆盖这次单链更新，并不保证一次批量写里的 A、B、C 一起成功。

### 3.2 大对象的跨链提交

回到 128 KiB 的 B。示例把链 1 到 4 映射到由链 5、6、7 组成的 EC 组。按 2+1 编码，客户端把 B 拆成两个 64 KiB 的数据片，再生成一个 64 KiB 的校验片。链 2 的元数据和另外三条链上的分片无法放进同一次单链更新。

![3FS 客户端先在 CR 链登记 GcChunk，再写三个 EC 分片，最后在 CR 链提交 MetaChunk](ec-commit.png)

图里是首次写入。要解释开头为什么只有 B 查不到，关键在 `writeEC` 处理**覆盖**的分支。以下摘录都来自 `KvCacheWrite.cc`。

**先撤下旧版。** 普通覆盖默认要求旧版已创建至少 30 秒，否则返回 `kBlobAlreadyExists`。允许覆盖后，第一批更新中有这样一个选择：

```cpp
if (existingMeta) {
  updates.push_back(context.createRemoveUpdate(chainId, blobId, KvMetaChunk, existingMeta->etag));
} else {
  updates.push_back(context.createCheckNotExists(chainId, blobId, KvMetaChunk));
}
```

覆盖时删掉旧 MetaChunk，首次写入时检查它仍不存在。同一批更新还要登记 GcChunk；从 CR 转 EC 时也删掉旧 DataChunk。第一批更新提交成功后，客户端才开始编码：

```cpp
  co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeEC_start);

  CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));
}
// At this point blob is invisible (MetaChunk deleted or never existed)

// Step 2: EC encode
auto fragments = ecEncode(blob.dataLength, encodingArgs, blob.buffer);
CO_RETURN_ON_ERROR(fragments);
```

**再写分片。** `writeECFragments` 为各条链构造写操作，调用跨链批量写 `batchUpdate`，再逐片处理结果：

```cpp
co_await context.batchUpdate({writes.begin(), writes.end()}, true, context.ioTagCache.writeEC_frags);
```

默认 `max_tolerated_failures` 为 0，因此本例要求三片都写成功。2+1 允许以后读的时候缺一片，不代表默认写入就能少写一片。即使三片都到了，其他客户端也还查不到 B。

**最后提交新版。** `writeEC` 在链 2 上另起一批更新，把新 MetaChunk 加进去。`newEtag` 标识本次数据版本。

```cpp
std::vector<UpdateOp> updates;
auto metaOp = context.createInlineWrite(chainId, blobId, KvMetaChunk, meta, UpdateFlags::FailIfExists, "", newEtag);
CO_RETURN_ON_ERROR(metaOp);
updates.push_back(std::move(*metaOp));
```

同一批还要处理 GcChunk。若没有旧分片待清理，就按登记时的 `gcEtag` 删除它：

```cpp
if (residual.isFullyCleaned()) {
  // Nothing else to clean — delete the GcChunk.
  updates.push_back(context.createRemoveUpdate(chainId, blobId, KvGcChunk, gcInfo.gcEtag));
```

若还有旧分片，客户端会带着同样的版本条件，把 GcChunk 改成只记录清理任务的残留记录。这也是已提交的 MetaChunk 可以和 GcChunk 共存的原因。两个操作最终一起提交：

```cpp
co_await context.multiUpdate({updates.begin(), updates.end()}, false, context.ioTagCache.writeEC_commit);
CO_RETURN_ON_ERROR(findBatchRootError({updates.begin(), updates.end()}));
```

**从第一批删除旧元数据，到最后一批提交新元数据，中间有一段查询缺失的窗口。** 此时新来的查询既看不到旧 B，也看不到新 B。之前已取得旧元数据的读请求，则要看后续拿到的分片是否匹配旧版本。

### 3.3 超时与重试

同样是客户端超时，发生在最后一次提交之前和之后，处理方式不同。

**已经提交，响应丢了。** 同一次 `write` 的内部重试复用原来的 `newEtag`。`writeImpl` 读回相同 ETag 后，还要核对长度和校验值：

```cpp
if (crResult->meta && crResult->meta->etag == newEtag) {
  auto &checksum = writeCtx.ensureChecksum(blob.buffer.ptr(), blob.dataLength);
  if (crResult->meta->checksum == checksum.value && crResult->meta->length == blob.dataLength) {
    XLOGF(INFO,
          "writeImpl: blob key={} chain={} already committed with matching etag and checksum, skipping",
          blob.key,
          crChainId);
    co_return KvWriteRsp{.meta = std::move(*crResult->meta), .overwrittenMeta = std::nullopt};
  }
```

三者相符才直接返回成功。应用重新发起一次 `write` 会生成新的 ETag，不能靠这段逻辑把两次独立调用合成一次。

**只写了一部分分片，迟迟没有提交。** 写进程可能已经退出，也可能只是暂停了。垃圾回收（GC）不能凭一条 GcChunk 区分这两种情况。`KvCacheGC.cc` 的 `processGcChunk` 默认跳过登记不足 300 秒的活跃写入记录。超过宽限期后，扫描线程尝试用另一次 CAS 接管：

```cpp
KvCacheGcInfo promoted = gcInfo.promotedForCleanup();

auto casOpResult =
    context.createInlineWrite(chainId, blobId, KvGcChunk, promoted, UpdateFlags{}, gcInfo.gcEtag, promoted.gcEtag);
CO_RETURN_ON_ERROR(casOpResult);
auto casOp = std::move(*casOpResult);
co_await context.multiUpdate({&casOp, 1}, false, context.ioTagCache.scanGC_markStarted);
```

这里比较的是 GcChunk 自己的版本 `gcInfo.gcEtag`，成功后换成 `promoted.gcEtag`。如果清理者先成功，旧写者再拿原来的 `gcEtag` 提交，删除或改写 GcChunk 的条件就不成立，同一批里的新 MetaChunk 也无法生效。反过来，写者先提交，清理者就无法再按旧版本接管。

### 3.4 纠删码的数学原理与 Python 实现

把 128 KiB 的 B 拆成两个 64 KiB 的数据片。取相同偏移的两个字节 `D0` 和 `D1`，校验片在这个位置存一条方程的结果 `P`。丢掉一个数据片，方程就只剩一个未知数。

最简单的方程是 `P = D0 ⊕ D1`。但单机示例的 `add-cr-ec-mapping` 命令在 `CrEcMapping.cc` 中选用的是 Cauchy 型 Reed–Solomon 码：

```cpp
info.encodingArgs.encodingType = erasure_coding::EncodingType::ISA_L_RS_CAUCHY;
info.encodingArgs.wordSize = 8;
```

在有限域 `GF(2⁸)` 中，一个字节代表一个元素，加减法都是按位异或 `⊕`。乘法把每一位当作多项式系数，相乘后对 `x⁸ + x⁴ + x³ + x² + 1`（`0x11d`）取余。除以非零元素就是乘以它的逆元。

ISA-L 的 `gf_gen_cauchy1_matrix` 生成的前两行是 `(1, 0)` 和 `(0, 1)`，原样保留两个数据片。校验系数取行号和列号异或后的逆元。行列从 0 开始，第三行的两个系数就是 2 和 3 的逆元 `0x8e` 和 `0xf4`：

**P = 0x8e · D0 ⊕ 0xf4 · D1**

丢了 `D0`，两边异或 `0xf4 · D1` 抵消第二项，再乘以 2，得到 `D0 = 2 · (P ⊕ 0xf4 · D1)`。同理，`D1 = 3 · (P ⊕ 0x8e · D0)`。只丢校验片则直接重算。

一般地，`k` 个数据片加 `m` 个校验片，编码矩阵任选 `k` 行组成的方阵都可逆，所以最多能丢 `m` 片。`IsalErasureCodeHelper.cc` 的 `reconstruct` 按可用分片的编号选出 `k` 行，调用 ISA-L 求逆。用逆矩阵乘以同序的分片向量，就能还原数据：

```cpp
if (gf_invert_matrix(decodeMatrix.get(), invertMatrix.get(), k_) < 0) {
  return makeError(StatusCode::kInvalidArg, "failed to invert decode matrix");
}
```

下面用 Python 3.10+ 实现 2+1。`mix` 对等长分片逐字节加权异或，恢复时把括号外的乘数分配到两项即可。

```python
def mul(value, factor):
    product = 0
    while factor:
        if factor & 1:
            product ^= value
        factor >>= 1
        value <<= 1
        if value & 0x100:  # 出现八次项，消去它
            value ^= 0x11d
    return product


def mix(left, right, alpha, beta):
    return bytes(
        mul(first, alpha) ^ mul(second, beta)
        for first, second in zip(left, right, strict=True)
    )


data0 = bytes.fromhex("01 53")
data1 = bytes.fromhex("02 ca")
parity = mix(data0, data1, 0x8e, 0xf4)
print(parity.hex(" "))  # 7b e1

# 分别假设第一个、第二个数据片丢失
assert mix(parity, data1, 2, mul(2, 0xf4)) == data0
assert mix(parity, data0, 3, mul(3, 0x8e)) == data1
```

首字节算出 `0x8e ⊕ 0xf5 = 0x7b`，直接异或原始字节却是 `0x03`。用全部 65,536 种字节对测试，Python 算出的 64 KiB 校验片与 ISA-L 逐字节一致。恢复的前提是知道缺哪片，且剩余分片有效、版本一致。

## 4. 从查询命中到数据可用

### 4.1 批量探测

假设 B 已提交，`check` 报告它有 128 KiB。这个数字从哪儿来？`lib/KvCacheLib.cc` 的 `KvCacheLibImplClient::check` 复用读接口，只把 `metaOnly` 设为真：

```cpp
auto results = kvClient->read(table, {kvReqs.data(), kvReqs.size()}, /*metaOnly=*/true, toTimeoutUs(timeout_us))
                   .scheduleOn(&exec)
                   .start()
                   .get();
```

默认开启 `checkFastPath`。在 `KvCacheCheck.cc` 中，`appendMetaReadIO` 只为 MetaChunk 创建读操作，既没读 DataChunk，也没去三条 EC 链上验证分片：

```cpp
auto metaChunkId = getKvChunkId(blobId, KvMetaChunk);
auto readIO = txnClient_->createReadIO(chainId, metaChunkId, 0, maxMetaSize, nullptr, nullptr);
readIO.readFlags = readFlags;
ios.push_back(std::move(readIO));
```

每个结果写回原来的请求下标。某一项没找到，SDK 就为这一项返回 `kChunkNotFound`，其余项照常处理。`lib/Conv.h` 的 `toLibType` 则解释了为什么没读数据也能返回长度：

```cpp
inline ReadResponse toLibType(hf3fs::kvcache::KvBlobReadRsp &&rsp) {
  auto dataLength = rsp.meta.length;
  return ReadResponse{
      .meta = toLibType(std::move(rsp.meta)),
      .dataLength = dataLength,
  };
}
```

`dataLength` 取自 `rsp.meta.length`，不代表已经传输了这么多字节。`check` 也没锁住这个版本，真正的 `read` 还会重新取元数据。

### 4.2 读缓冲区与版本校验

即使 B 从未被修改，照着 `check` 返回的 128 KiB 注册 RDMA 缓冲区，读它还是会失败。`KvCacheRead.cc` 的 `readEC` 在发出分片读之前做了这次检查：

```cpp
auto requiredSize = (uint64_t)fragmentLen * ecChains.size();
if (buffer.size() < requiredSize) {
  co_return MAKE_ERROR_F(StorageClientCode::kInvalidArg,
                         "EC read buffer too small: {} < {}",
                         buffer.size(),
                         requiredSize);
}
```

`fragmentLen` 是原始长度除以数据片数 `k` 后向上取整，`ecChains.size()` 包括 `k` 个数据片和 `m` 个校验片。**B 的有效数据是 128 KiB，读缓冲区却至少要有 64 × 3 = 192 KiB。** 如果应用用 `register_io_buf` 只注册了 128 KiB，这次读会返回 `kInvalidArg`。多出的空间供恢复使用，正常读不必传三片。

CR 对象没有校验片。完整的 `read` 可以在取元数据时顺便预读一小段 DataChunk，这和单独调用 `check` 不同。若没有预读或只读到一部分，`readAndValidateCRData` 会单独读取完整的 DataChunk，再拿它的 ETag 和刚才的元数据比较：

```cpp
auto reRead = co_await readCR(context, chainId, blobId, blobKey, kReadData, buffer);
CO_RETURN_ON_ERROR(reRead);

const bool dataOk = reRead->dataResult && reRead->dataResult->etag == meta.etag;
```

缺数据或版本不符时，客户端才再读一次 MetaChunk。元数据变了，说明可能撞上了并发覆盖或删除，按冲突重试；元数据没变，数据却对不上，就报错。这样正常读不必反复确认元数据。

### 4.3 分片恢复与修复

对于 B，客户端通过映射表找到 EC 组；若对象配置了独立的分片组，则从 MetaChunk 的 `ec_groups` 解析。默认从可用链中挑 `k` 条并行读取，优先选数据片。路由里不足 `k` 条可用链时直接报链不可用。

发出请求后，收到两个成功响应就能解码吗？`KvCacheRead.cc` 的 `classifyFragmentRead` 还要检查每片的版本：

```cpp
ECFragmentReadStatus classifyFragmentRead(const ReadIO &read, const ETag &expectedEtag) {
  auto statusCode = read.statusCode();
  if (statusCode == StatusCode::kOK && read.result.etag == expectedEtag) return ECFragmentReadStatus::kSuccess;
  if (statusCode == StatusCode::kOK) return ECFragmentReadStatus::kDefinitiveFailure;  // etag mismatch
  if (statusCode == StorageClientCode::kChunkNotFound) return ECFragmentReadStatus::kDefinitiveFailure;
  return ECFragmentReadStatus::kTransientError;
}
```

读到了旧分片和明确读不到分片，都算 `kDefinitiveFailure`。超时则只代表暂时不知道结果。首轮凑不够 `k` 个匹配分片时，`readECWithFullScan` 保留确定的结果，补读没查过或临时失败的分片。补读结束后，决定能否清理对象的是两个不同的计数：

```cpp
if (matchedIndices.size() < k) {
  if (permanentlyBadCount > m) {
    num_ec_cannot_reconstruct.addSample(1, context.ioTagCache.opTagSet);
```

| 2+1 编码下的分片结果 | 客户端的处理 |
| --- | --- |
| 两个数据片都匹配 | 直接取数据，默认校验完整对象 |
| 一个数据片缺失，另一个数据片和校验片匹配 | 解码还原缺片，校验后可返回数据 |
| 一片匹配，另外两片超时 | 只有一片可用，但没有确认坏片，按临时错误处理 |
| 两片确定缺失或版本不符 | 坏片数超过 1，尝试有条件地清理对象并报不可恢复 |

内存中成功还原 B 之后，存储端可能仍少一片。读修复只针对确定失败的分片，还受抽样概率、带宽和请求剩余时间限制。`KvCacheReconstruct.cc` 的 `reconstructOnRead` 会先重读 MetaChunk，确认版本没变，再根据读到的分片版本选择写回条件：

```cpp
auto expectedTag = fragmentStates[i].currentEtag;
auto flags = expectedTag.empty() ? UpdateFlags::FailIfExists : UpdateFlags{};
```

原先缺片时用 `FailIfExists`，防止覆盖刚刚补上的分片；原先读到了旧片，就用旧片的 ETag 作比较条件。修复可以跳过，已经解码并校验通过的数据仍能返回给引擎。

## 5. 缓存淘汰与并发访问

单机示例中的 `gc_worker` 开了 `enable_gc`，却关了 `enable_evict`。清理写到一半的分片，与为腾空间删掉一个仍能读的对象，走的是两条路径。要在示例中观察容量淘汰，需要另外启用后者。

### 5.1 两个访问时间

查 A、B、C 之后，引擎可能只读 A。如果每次探测都和实际读取一样刷新热度，C 从未被复用，也可能长期显得很热。`KvCacheRead.cc` 的 `read` 给两种操作设置了不同的标记：

```cpp
auto metaReadFlags = ReadFlags{};
if (!skipUpdateAccessTs) {
  metaReadFlags = metaOnly ? ReadFlags::UPDATE_ACCESS_TS_SECONDARY : ReadFlags::UPDATE_ACCESS_TS_PRIMARY;
}
```

普通读更新主时间，探测更新次时间。默认快速探测会提前进入 `checkFastPath`，该分支也设置 `UPDATE_ACCESS_TS_SECONDARY`。离线任务可以选 `WITHOUT_TOUCH`，不更新访问时间和次数。

`GcWorkerTypes.h` 的 `latestAccessTime` 只在次时间有效时才取两者中较晚的一个：

```cpp
if (secondary > 0 && now <= secondaryTime + secondaryValidDuration) {
  return UtcTime::fromSeconds(std::max(primary, secondary));
}
return UtcTime::fromSeconds(primary);
```

假设 B 最后一次读取在 09:00，最后一次探测在 09:58。采用默认的 10 分钟有效期，10:00 扫描看到的是 09:58。到 10:09，若没人再访问，计算依据就退回 09:00。过期的是探测的影响，B 不会在第 10 分钟自动删除。单机示例把这个窗口改成了 60 分钟。

### 5.2 逐链筛选与条件删除

`GcChainProcessor.cc` 先从链头列出对象，再合并其他副本的访问时间。用扫描时间减去上一节算出的有效访问时间，就得到对象的年龄。配置了大对象优待策略时，还会从年龄里扣去一段时间。`evictByRules` 按优先级从高到低尝试保留对象，优先级相同则先保留年龄较小的对象，再按深度从浅到深排。

链上能用多少容量、一组表能占多少空间、同一个热门根键最多能占多少字节，都可以限制保留结果。只要一条适用规则拒绝，当前对象就会进入删除候选集：

```cpp
bool canRetain = true;
for (const auto &rule : applicableRules) {
  if (!rule->canRetain(entry)) {
    canRetain = false;
    break;
  }
}
```

入选淘汰名单后，B 还可能被再次读取。假设扫描从 10:00:00 开始，10:00:03 又有人读了 B。`flushEvictBatch` 构造删除请求时，把版本和访问时间分开处理：

```cpp
kvcache::KvCacheBlobMeta meta;
meta.etag = e->etag;
meta.storageType = e->storageType;
meta.ec_groups = e->ecGroups;
meta.accessTimestamp = scanAccessTimestamp_;
```

`etag` 是扫描读到的对象版本，`scanAccessTimestamp_` 却是扫描开始的秒数，主、次时间的上限都设为这个值。`KvCacheRemove.cc` 的 `removeConditionalImpl` 把两项条件一起传给存储端。Rust 存储引擎 `engine.rs` 的 `update_chunk` 在检查 ETag 之后，还会比较这两个时间：

```rust
if access_timestamp.primary_ts() > max.primary_ts()
    || access_timestamp.secondary_ts() > max.secondary_ts()
{
    return Err(Error::ChunkAccessTimestampMismatch(format!(
        "access_timestamp {} exceeds max {}",
        access_timestamp, max
    )));
}
```

只要存储端记录的任一时间晚于 10:00:00，这次删除就会失败。代码用的是严格大于，时间只精确到秒；若读取也发生在 10:00:00，就不能靠这个条件区分先后。

因此排查前缀复用率时，最好分开记录 `check` 命中的块数、`read` 成功的块数和引擎实际复用的连续前缀 token 数。开头的 A 和 C 算两次查询命中，能直接省掉的却只有 A 的计算。

## 参考资料

3FS 源码摘自 DeepSeek 3FS 提交 `690c46a`，按 MIT 许可证引用，只去掉了共同的外层缩进。第 3.4 节的 Python 代码是独立示例。

- [README.md：专用 KVCache 客户端与文件接口的区别](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/README.md#L5-L32)
- [README.md：单机示例与 2+1 编码配置](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/deploy/demo/kvcache/README.md#L152-L198)
- [KvCacheClient.h：父键校验](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheClient.h#L112-L136)
- [KvCacheBlobMeta.h：类型前缀与 chunk ID](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheBlobMeta.h#L46-L98)
- [KvCacheChainMapping.h：根键偏斜与分区选链](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheChainMapping.h#L239-L289)
- [TestKvCacheChainMapping.cc：两组分布用例](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/tests/kvcache/TestKvCacheChainMapping.cc#L631-L694)
- [KvCacheWrite.cc：重试判定与写入阈值](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheWrite.cc#L138-L188)
- [KvCacheWrite.cc：CR 的条件写与原子提交](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheWrite.cc#L303-L364)
- [KvCacheWrite.cc：EC 登记、编码与元数据提交](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheWrite.cc#L620-L723)
- [KvCacheWrite.cc：分片的跨链批量写](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheWrite.cc#L797-L813)
- [KvCacheGC.cc：过期写入的接管与清理](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheGC.cc#L287-L345)
- [CrEcMapping.cc：示例命令选用的编码类型](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/cli/admin/CrEcMapping.cc#L53-L56)
- [IsalErasureCodeHelper.cc：编码矩阵与缺片恢复](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/erasure_coding/IsalErasureCodeHelper.cc#L56-L262)
- [ISA-L ec_base.c：Cauchy 系数与有限域乘法](https://github.com/intel/isa-l/blob/7c3479e0a9dac17f448603ec1ad64c7c625f530c/erasure_code/ec_base.c#L99-L180)
- [KvCacheLib.cc：批量查询入口](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/lib/KvCacheLib.cc#L782-L813)
- [KvCacheCheck.cc：探测请求与逐项结果](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheCheck.cc#L89-L150)
- [Conv.h：查询长度的来源](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/lib/Conv.h#L66-L72)
- [KvCacheRead.cc：主、次访问时间标记](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheRead.cc#L216-L244)
- [KvCacheRead.cc：CR 数据版本复查](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheRead.cc#L447-L516)
- [KvCacheRead.cc：分片状态分类](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheRead.cc#L29-L36)
- [KvCacheRead.cc：缓冲区、补读和不可恢复判定](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheRead.cc#L715-L980)
- [KvCacheReconstruct.cc：修复前的版本复查与条件写](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/client/kvcache/KvCacheReconstruct.cc#L64-L148)
- [TestKvCacheClient.cc：丢片与读修复用例](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/tests/kvcache/TestKvCacheClient.cc#L2326-L2463)
- [GcWorkerTypes.h：探测有效期](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/gc_worker/service/GcWorkerTypes.h#L181-L201)
- [GcChainProcessor.cc：保留规则与候选集](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/gc_worker/service/GcChainProcessor.cc#L747-L829)
- [GcChainProcessor.cc：删除时的版本与时间上限](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/gc_worker/service/GcChainProcessor.cc#L1050-L1068)
- [engine.rs：存储端拒绝过期删除](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/src/storage/chunk_engine/src/core/engine.rs#L742-L773)
- [DeepSeek 3FS 源码许可证（MIT）](https://github.com/deepseek-ai/3FS/blob/690c46a99e692b3ed167db959214253db160feb0/LICENSE)
