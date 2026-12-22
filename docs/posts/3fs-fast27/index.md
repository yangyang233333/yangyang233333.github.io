---
title: "[FAST 27] 3FS：面向 AI 基础设施的高带宽分布式文件系统"
date: 2026-12-22
tags: ["3FS", "FAST 27", "分布式文件系统", "RDMA", "KV Cache"]
description: "从共享内存 I/O、只读 open 和副本放置，读懂 3FS 怎样支撑训练检查点和峰值读带宽达 10.8 TiB/s 的 KV Cache 集群。"
---

DeepSeek 的 3FS 用 SSD 和 RDMA 为数据预处理、训练检查点和推理缓存提供共享存储。

## 1. 背景：为什么需要 3FS？

训练时，DeepSeek 每隔 5 到 20 分钟保存一次检查点。V4-Pro 的一份检查点包含模型参数和 FP32 优化器状态，合计约 10 TiB。训练任务还在写新版本，后训练和评测任务可能已经在读几个旧版本。几十个任务一起跑，存储系统要能同时接住大批顺序读写。

推理服务需要的却是随机读写。为了避免重复计算，推理引擎会把已处理过的上下文前缀对应的键和值缓存起来，这就是 KV Cache。一次长上下文请求可能要取回几千个缓存块，下一次用到其中某一块，可能已是半天以后。论文统计了四天内同一块缓存两次使用的间隔：V4-Flash 聊天请求的中位数是 66 秒，P99 达到 80,712 秒，约 22.4 小时。

把缓存放在独立的 SSD 集群里，推理节点缩容时就不用跟着丢掉一部分缓存。数据预处理也需要独立于计算节点的存储：上一步把中间结果写成文件，下一步可以调度到任意空闲节点。任务失败后，从上一个写完的阶段重跑即可。

为什么还需要文件系统语义？Smallpond 先把一个阶段的输出写进临时目录，写完再用原子 `rename` 让下游看到结果。搜索索引每天只更新部分分区，没变的文件用硬链接复用，再用符号链接指向最新快照。DuckDB 则可以直接打开已有的 Parquet 文件。

## 2. 3FS 的设计

3FS 优先满足顺序和随机读写的带宽需求，同时要保证数据一致性，还要兼容不同内核版本的 x86 和 ARM 机器。应用可以攒一批小请求再发，代价是单次 I/O 要多等一会儿。大量创建、删除小文件也不是它的优化重点。

### 2.1 挑战

即使存储节点足够多，读一个文件仍有三个地方可能限制带宽。客户端要把请求送过 FUSE，元数据服务要处理 `open`，存储节点要分摊数据流量。写文件还要更新长度和修改时间。若每次写都提交一个数据库事务，同一个文件的并发写就会争用同一条 inode 记录。

数据放在哪儿也影响带宽。让客户端自己算位置，可以省掉每次读写前的查询。但一台机器下线后，如果它的大部分副本都集中在另一台机器上，剩余机器再多，也很难分担流量。

### 2.2 总体架构

![3FS 的两种客户端接口、FoundationDB 元数据服务和按链放置数据的存储节点](architecture.png)

图 1，出自 DeepSeek-AI 的 3FS 论文。左侧的元数据服务负责把路径解析到文件，右侧的存储节点直接与客户端交换文件数据。

#### 2.2.1 客户端

应用可以像访问本地文件一样访问挂载点。普通程序照常调用 `open`、`read` 和 `write`。需要批量随机读写的程序也用 `open` 打开文件，随后通过共享内存向同一个用户态守护进程提交数据请求。

#### 2.2.2 元数据服务

FoundationDB 里有两类基本记录。以查找目录下的 `part.parquet` 为例，先用父目录的 inode ID 和文件名查目录项，拿到子文件的 inode ID，再查文件属性。

| 键的组成 | 值中有哪些信息 |
| --- | --- |
| `DENT` + 父 inode ID + 名字 | 子 inode ID、类型 |
| `INOD` + inode ID | 权限、时间等属性，以及文件布局、目录默认布局或符号链接目标 |

同一目录下的名字在键空间里连续，列目录只要做范围查询。移动目录时，元数据服务从目标父目录沿 inode 里的父指针向上查，避免把一个目录移入自己的子树。

元数据服务把查找、创建和重命名等操作翻译成 FoundationDB 事务。持久状态留在数据库里，服务实例可以独立扩缩容。文件 inode 还记录块大小、链配置表中的选取范围和随机种子。结合本地缓存的配置表，客户端可以算出访问每个块时首先要找的复制链。若块已转成纠删码，还要从复制链取回分片的位置信息。

#### 2.2.3 数据块服务器

3FS 把文件切成固定大小的块（chunk）。论文给出的范围是 64 KiB 到 64 MiB，默认 512 KiB。客户端按块边界拆分请求，直接发给相应的存储节点。

**应用读文件时，存储节点发起 RDMA WRITE。** 节点先用 Direct I/O 从 SSD 读数据，再把数据写入客户端的内存。应用写文件时，节点反过来用 RDMA READ 拉取数据，再写入 SSD。这里的 READ 和 WRITE 都是从存储节点的角度命名的。

按论文描述，存储节点等相应 I/O 完成后才确认写入。收到确认的数据已经持久化，应用不用再调用 `fdatasync` 才能让这部分数据落盘。

每块 SSD 上有本地文件系统。3FS 为不同大小的 chunk 分别预分配大文件，用位图管理空位。RocksDB 把链 ID、inode ID 和块序号映射到本地文件中的位置。内存缓存这些映射和位图，块数据本身不走页缓存。

覆盖写采用写时复制（CoW）：保留旧块，把新内容写到另一处，再原子切换 RocksDB 中的映射。追加写可以直接写到块尾。下文源码均取自公开的 `vnext` 提交 `a17ef08`，用来说明具体路径，不代表论文生产集群运行的版本。

以 Rust 存储引擎 `engine.rs` 的单块提交 `Engine::commit_chunk` 为例。已有块的映射更新成功后，引擎才发布新的空间占用信息：

```rust
self.meta_store
    .move_chunk(chunk_id, old_chunk.meta(), new_chunk.meta(), sync)?;
self.publish_positions(
    Some(old_chunk.meta()),
    Some(new_chunk.meta()),
    new_chunk.owner(),
);
```

这里处理的是一个副本的本地映射。多个副本什么时候提交，由复制协议决定。

### 2.3 数据路径解耦的 FUSE 客户端

#### 2.3.1 FUSE 为什么不够快？

论文的 FUSE 测试在约 40 万 IOPS 处达到上限。每次只读 4 KiB，带宽约为 1.6 GiB/s，离一张 200 Gbps 网卡的带宽还很远。数据还要在应用、内核和守护进程之间拷贝。修改内核模块可以减少这些开销，却要为不同平台和内核版本维护、调试和升级模块。

#### 2.3.2 数据解耦接口

3FS 保留 FUSE，把批量数据读写移到共享内存接口 USRBIO。应用和守护进程共享两种对象：`Iov` 存数据，由守护进程注册给 RDMA 网卡；`Ior` 包含提交队列和完成队列，传递请求及其结果。

假设从文件偏移 500 KiB 处读 32 KiB，块大小是 512 KiB。应用在 `Ior` 里申请一个槽位，指定读哪个文件、从哪儿读、读多少、结果放进 `Iov` 的哪一段。`FuseIo.cc` 的 `hf3fs_prep_io` 把已注册的文件描述符转换成文件标识，缓冲区也用标识和相对偏移来表示：

```cpp
auto &args = ring.ringSection[*idx];
memcpy(args.bufId, iov->id, sizeof(iov->id));
args.bufOff = p - iov->base;
args.fileIid = regfd->iid.u64();
args.fileOff = off;
args.ioLen = len;
```

守护进程取出一批请求，把这次读拆成前一块末尾的 12 KiB 和后一块开头的 20 KiB，再把同一批里发往同一存储节点的请求合并成一个 RPC。网卡直接把数据写到共享缓冲区，应用从原来的 `Ior` 收取完成通知。这样省掉的是应用和守护进程之间的数据拷贝。

**如果应用在读到一半时崩溃，谁来回收这块内存？** 首次注册时，用户库会打开挂载点下的虚拟目录 `3fs-virt/iovs`，一直持有目录描述符。进程退出后，内核关闭描述符，FUSE 向守护进程发送 `FUSE_RELEASEDIR`，不必另设应用心跳。

进程也可能只是列了一次目录。`IovsNode.cc` 的 `releasedir` 按 PID 和进程启动时间统计打开的目录句柄，最后一个句柄释放时才扫描注册表。这样，迟到的通知也不会误删复用了同一 PID 的新进程的缓冲区。

```cpp
auto n = lastOpen ? iovs.slots.nextAvail.load() : 0;
for (int i = 0; i < n; ++i) {
  auto iov = iovs.table[i].load();
  if (iov && iov->pid == dh.pid && iov->pidStartTime == dh.pidStartTime) {
```

守护进程从表中移除匹配的注册项，但还在执行的请求持有自己的引用。`FuseClients.cc` 的 `ioRingWorker` 将缓冲区交给本批次的 `ShmBufForIO`：

```cpp
bufs.emplace_back(lib::ShmBufForIO(std::move(shm), arg.bufOff));
```

`Shm.h` 中的构造函数接收的是共享指针。注册表放掉自己的引用后，正在使用这段内存的请求仍能完成，最后一个引用释放后才会销毁对象。

```cpp
ShmBufForIO(std::shared_ptr<ShmBuf> buf, off_t off)
    : buf_(std::move(buf)),
      off_(off) {}
```

### 2.4 针对工作负载优化元数据操作

**只读打开。** 按 POSIX 语义，只要文件还开着，即使有人删了文件名，原来的描述符也应继续可用。分布式文件系统为此要跟踪打开的文件，还得清理故障客户端留下的记录。

训练集和检查点一般会保留到任务结束。3FS 利用这一点，不在 FoundationDB 中持久化只读打开的会话。`MetaClientImpl.cc` 的 `open` 先去掉会话 ID：

```cpp
if ((flags & O_ACCMODE) == O_RDONLY) sessionId = std::nullopt;
```

服务端 `Open.cc` 的 `OpenOp::isReadOnly` 还要排除创建和截断文件的情况：

```cpp
return !req_.session.has_value() && req_.flags.accessType() == AccessType::READ && !req_.flags.contains(O_TRUNC) &&
       !req_.flags.contains(O_CREAT);
```

于是普通只读 `open` 只需一次类似 `stat` 的查询。代价是并发 `unlink` 后，原有的只读描述符不再保证能继续读。论文中的写会话仍受跟踪，文件删除后要等所有写描述符关闭或失效才回收数据块。

**合并文件属性。** 客户端在本地记下写入的最远位置和最近的修改时间，按论文默认设置每 5 秒上报一次。即使某次写已经落盘，数据库里的文件长度也可能暂时偏小。

如果文件从 1 GiB 截短到 1 MiB，再收到截断前的写入结果，直接取最大值就会把旧长度带回来。元数据服务给长度配了一个截断版本。例如 `BatchOperation.cc` 的 `BatchedOp::queryLength` 完整查询文件长度后，如果本次是截断操作，或查到的长度比原来短，就把版本号加一：

```cpp
queriedLength_ = VersionedLength{*length, current.truncateVer + (truncate || *length < current.length ? 1 : 0)};
```

客户端 `FuseClients.h` 的 `DynamicAttr::finishWrite` 合并已确认的写入终点时也带上这个版本：

```cpp
if (end) {
  ackedEnd = joinVersionedLength(ackedEnd, *end);
}
```

`DirectRead.h` 里的 `joinVersionedLength` 优先保留较新的截断版本，只有同一版本才取较大的长度：

```cpp
if (a.truncateVer != b.truncateVer) {
  return a.truncateVer > b.truncateVer ? a : b;
}
a.length = std::max(a.length, b.length);
return a;
```

`fsync`、`close` 等操作需要准确长度时，若没有活跃写者，就用最后上报的长度。还有写者时，元数据服务按链 ID 和块 ID 前缀向各相关存储节点查询文件在本地的最后一块，综合这些结果算出文件末尾。

**按 inode 分配更新。** 3FS 用最高随机权重哈希（rendezvous hashing）把同一 inode 的长度和修改时间更新发给同一个元数据服务，由它合并后串行提交，减少不同服务在 FoundationDB 中的写冲突。

### 2.5 基于 BIBD 的均衡数据放置

**从文件偏移找到链。** 一组共同保存一个块的节点称为一条链（chain）。三副本链中的每个节点各存完整的一份；4+2 纠删码链则用四个节点存数据分片，另两个节点存校验分片。3FS 离线生成链配置表（chain table），每一行列出一条链的成员。副本和不同的纠删码配置各有自己的表，客户端在本地缓存这些表。

创建文件时选定一组链。客户端用 inode 中的范围和种子重现选链顺序，文件里不必为每一块保存一个位置。`Schema.cc` 的 `File::getChainId` 先用文件偏移除以块大小得到块序号，再由本地路由表解析链引用：

```cpp
auto ref = currentLayout.getChainOfChunk(inode, offset / currentLayout.chunkSize);
auto cid = routingInfo.getChainId(ref);
```

`Layout::getChainOfChunk` 用块序号选出条带中的槽位，再从打乱顺序的链索引里取值：

```cpp
auto stripe = chainSlot(chunkIndex);
return ChainRef{tableId, tableVersion, chains[stripe]};
```

有些布局会随文件增长逐步增加参与条带化的链数。这里看宽度固定的情况，`Layout::chainSlot` 用块序号对条带宽度取余：

```cpp
if (!progressiveStripe()) return chunkIndex % stripeSize;
```

比如条带宽度为 3，选中的链依次为 5、1、7，那么第 0、1、2、3 号块依次落到链 5、1、7、5。前面那次跨块读会同时用到链 5 和链 1。

**为什么单个节点故障后，流量还能摊开？** 只保证每台机器出现的次数一样还不够。平衡不完全区组设计（BIBD）还要求任意两台机器在同一条链里相遇的次数一样。论文表 4 给出了七台机器、三副本的例子：

| 链号 | 链头 → 中间副本 → 链尾 |
| --- | --- |
| 1 | A → B → C |
| 2 | E → A → D |
| 3 | F → G → A |
| 4 | B → D → F |
| 5 | G → E → B |
| 6 | D → C → G |
| 7 | C → F → E |

每台机器出现三次，任意一对机器恰好同链一次。拿掉 A，受影响的是链 1、2、3，剩下的副本分别在 B/C、E/D、F/G 上。其余六台机器恰好各参与一次。这个均衡指的是分担故障流量的机会，单个热门块的读请求仍只能发给有它的节点。

**任意副本读。** 传统链式复制只从链尾读。3FS 采用简化的 CRAQ 协议，让其他副本也能分担读请求。以链 1 为例，A 串行处理同一块的更新，数据从 A 传到 B，再到 C。覆盖写时每个副本保留旧的已提交版本，最多再留一个待提交版本。C 提交后，确认沿 B、A 返回。

`StorageOperator.cc` 的 `handleUpdate` 先等下游转发结果：

```cpp
auto forwardResult = co_await components_.reliableForwarding.forwardWithRetry(requestCtx, req, target, commitCtx);
```

链尾没有后继属于正常情况。转发或校验出错时会中止这一批，成功路径才执行本地提交：

```cpp
auto commitResult = co_await doCommit(requestCtx, commitCtx, req.options, req.featureFlags, target->storageTarget);
```

按论文描述，没有待提交版本时，A、B、C 都能直接读。遇到待提交版本，原版 CRAQ 要向链尾询问最新提交版本，3FS 则让客户端稍后重试。论文还描述了允许放宽一致性的应用显式读取待提交版本的选项。

**何时转为纠删码（EC）。** 未写满的尾块和频繁覆盖的块保留副本。存储节点可以把写满且一段时间没有覆盖的块转成 EC，论文举例为 30 分钟。一个 512 KiB 块按 8+2 编码，会得到八个 64 KiB 数据分片和两个同样大小的校验分片。

转码后，**原复制链仍是这个块的查询入口**。读请求先到复制链。若块仍是副本，节点直接返回数据；若已转成 EC，节点只返回块元数据，客户端据此定位分片。多出来的这次往返会增加延迟，传输的元数据却很少。

以公开实现的 Blob 读路径为例，`ECRead.cc` 的 `StorageClientBlobImpl::readEC` 从块元数据和当前路由中解析出分片所在的链：

```cpp
auto ecChains = blobMeta.ecChains(routing);
CO_RETURN_ON_ERROR(ecChains);
ecRead.ecChains = std::move(*ecChains);
```

`Blob.h` 的 `BlobMeta::ecChains` 指定 EC 配置表及版本、起始位置、分片总数和种子。`getECChains` 从起点连续取出相应数量的链 ID，到表尾就绕回开头，再根据种子确定顺序。

```cpp
return getECChains(*routingInfo->raw(),
                   ecTableId,
                   ecTableVersion,
                   ecChainStart,
                   dataFragments + parityFragments,
                   shuffleSeed);
```

这里的「链」有两种粒度。论文把存放同一组分片的节点统称为一条 EC 链。公开实现给每个分片分配一个链 ID，在添加复制链到 EC 链的映射时，`AddCrEcMappingOperation.cc` 的 `handle` 要求每条 EC 链恰好有一个存储目标（target）：

```cpp
for (const auto &chain : ecvit->second.chains) {
  const auto &ci = ri.getChain(chain);
  if (ci.targets.size() != 1) {
    CO_RETURN_AND_LOG_OP_ERR(*this,
                             MgmtdCode::kInvalidChainTableVersion,
                             "ec chain {} on table {} has {} targets",
                             ci.chainId,
                             mappingInfo.crChainTableId,
                             ci.targets.size());
  }
}
```

按论文的读策略，需要 k 片才能解码时，客户端同时请求 k 个数据分片和一个校验分片。以 8+2 为例，发出 9 个请求，最先收到的 8 片就够了。

写入也看覆盖范围。完整覆盖一个块时，客户端可以直接编码写入，再原子更新这个块的元数据完成切换。只改块内一小段时，3FS 先把 EC 块转回副本再更新，避免为一处改动跨多台机器原子更新数据分片和校验分片。

## 3. 故障恢复

**固定的是块到链的映射，链上哪些节点能服务则会变。** 集群管理器把状态保存在 FoundationDB 中。主实例根据心跳标记不可用节点；服务若持续联系不上主实例，也会停止处理请求。故障节点移到复制链末尾，拓扑每变更一次，链版本号随之递增。

客户端可能在故障前就打开了文件。论文中的处理是请求携带链版本，版本不匹配就刷新路由后重试。公开实现还区分了操作。`StorageOperator.cc` 的 `getHeadForWrite` 允许请求的版本比本地旧：

```cpp
auto result = map->getByChainId(requested, TargetMap::VersionCheck::AllowOlderRequest, &needsRefresh);
```

这不表示旧链头可以继续写。函数随后检查本地目标是否仍是链头，以及重新检查时是否换了存储目标：

```cpp
if (!target.isHead || (admitted && target.storageTarget != admitted->storageTarget)) {
  const auto code =
      target.vChainId == requested ? StorageClientCode::kRoutingError : StorageClientCode::kRoutingVersionMismatch;
```

**副本恢复。** 假设链 1 的链尾 C 更换了 SSD。它先接收新写入，待旧数据追平后才重新提供读服务。此时 B 是同步基准。若应用只改了某个块的 4 KiB，B 会把更新后的整块发给 C，因为 C 未必有其余字节的正确副本。

与此同时，C 把本地块元数据交给 B 对比，B 只需补发缺失或过期的块。同一条链一次只恢复一个节点，等前驱追平后下一个节点才能开始；不同链可以并行恢复。

**普通文件的 EC 恢复。** 恢复中的节点从其他节点取数据和校验分片，在本地重建缺失分片。客户端降级读时也可以顺手修复并写回，3FS 对每个客户端的恢复 IOPS 限速。推理缓存另有一套恢复策略。

## 4. 生产部署与性能

### 4.1 集群配置

论文报告的约 1 EiB 是多个 3FS 实例的合计存储量。本节测试的是存放检查点、训练集和临时数据的 **240 节点实例**，双副本可用容量约 64 PiB。每台存储节点配一颗 96 核 AMD EPYC 9A85、12 条 96 GB 内存、20 块 30.72 TB SSD 和两张 400 Gbps 网卡，使用 RoCE 网络。测试与观测都在生产环境完成。

### 4.2 数据路径带宽

![单客户端以不同线程数、批大小和 I/O 大小比较 POSIX 同步、POSIX AIO 与 USRBIO](client.png)

图 2，出自 DeepSeek-AI 的 3FS 论文。左侧两列是批大小为 1 时的延迟，右列是 8 线程、批大小为 32 时的带宽。上排读，下排写。

监控服务每小时测一次随机读写，图中取一天的中位数。低并发下，读 4 KiB 约需 350 µs，读 2 MiB 约需 1 ms。并发足够、请求较大时，POSIX AIO 和 USRBIO 都能达到约 23 GiB/s，接近客户端 200 Gbps 网卡的带宽上限。4 KiB 随机读则远未达到这一带宽。

整个实例一天内平均读带宽 0.96 TiB/s，峰值 4.67 TiB/s；平均写带宽 0.25 TiB/s，峰值 3.23 TiB/s。检查点在写入曲线上留下了明显的周期：每隔 20 分钟，写带宽升到约 3 TiB/s，持续约 6 秒。

### 4.3 元数据操作

只读打开达到每秒 97 万次，对应的关闭不需要清理数据库会话。创建文件每秒 6.9 万个，删除文件每秒 4.65 万个。删除大文件时，瓶颈转到数据回收，每秒可回收 78 万个块。作者建议把训练样本合并成大文件，清理时先移入回收目录，让后台线程异步删除。

### 4.4 故障恢复

一次真实换盘涉及约 25 TiB 副本数据。新盘一边承接约 2.5 GiB/s 的前台 I/O，一边接收约 4 GiB/s 的恢复流量，约 108 分钟完成同步。盘上 I/O 延迟从约 2 ms 升至 4 ms，但同时观测的四个客户端带宽和延迟变化很小。文件分散在几十到上百条链上，只有小部分请求经过这块盘。

## 5. 3FS 在 AI 基础设施中的应用

### 5.1 用 Smallpond 预处理数据

Smallpond 基于 DuckDB，通过普通 FUSE 接口读写 Parquet 中间结果。在 GraySort 测试中，50 台计算节点生成数据，按前缀重分布到 8,192 个分区，再在分区内排序。端到端处理 110.5 TiB 用了 30 分 14 秒，吞吐为 3.66 TiB/min。

客户端合计峰值读带宽为 1,105.3 GiB/s，峰值写带宽为 230.05 GiB/s。双副本意味着同一份数据要写两次，服务端相应的写流量为 460.1 GiB/s。

### 5.2 大模型推理的 KV Cache

**一个缓存块里有什么？** DeepSeek-V4 把历史上下文和最近窗口分开存。历史上下文有两种压缩方式，CSA 每 4 个 token 生成一个 KV 向量，HCA 每 128 个 token 生成一个。每处理 128 个 token，所有层对应的 CSA 和 HCA 缓存合成一个块。滑动窗口注意力（SWA）保留最近 128 个 token，和各层还没压缩的 CSA 尾部另存一块。

| 模型 | 每 128 个 token 的压缩缓存 | SWA 和未压缩尾部 |
| --- | --- | --- |
| V4-Flash | 约 440 KiB | 约 5.64 MiB |
| V4-Pro | 约 630 KiB | 约 8.59 MiB |
| V4.1-Flash | 112 KiB，只存 CSA | 不持久化 SWA |

每个缓存块对应一个 chunk。论文中的存储节点用链 ID 和 128 位前缀哈希在 RocksDB 中查本地文件和偏移，另用两字节类型前缀区分缓存块和普通文件块。两者共用空间分配器和批量读写 RPC。空间用满时按 LRU 淘汰，删除索引，再用 `fallocate` 打洞释放数据空间。

**既然缓存可以重算，为什么还要纠删码？** 一个长前缀跨越多块 SSD。坏一块盘就可能使许多前缀无法完整复用，连带降低其他盘上缓存的利用率。论文中的 V4 使用 10+2 EC，V4.1-Flash 使用 4+2 EC。

**读出数据和写回缺失分片是两件事。** 凑够分片就能还原本次请求的数据。存储节点不主动重建 KV Cache，客户端在降级读成功后按概率尝试写回。热门前缀反复被读，修复机会也多；冷块可能一直处于降级状态，直到被淘汰。

公开客户端 `KvCacheRead.cc` 的 `maybeReconstructOnRead` 只对已确认有问题的分片考虑修复。超时本身不足以判定分片丢失。概率检查没通过时，函数直接返回：

```cpp
if (!folly::Random::randBool(config.enable_reconstruct_on_read)) {
  num_reconstruct_skipped_disabled.addSample(1, context.ioTagCache.opTagSet);
  co_return;
}
```

通过这一步后，还要检查写回带宽和请求剩余时间。论文没有给出线上使用的修复概率。

**带宽和延迟。** KV Cache 单独部署在 300 台存储节点上，存了约 100 PiB。一天内，集群平均读带宽为 6.3 TiB/s，峰值 10.8 TiB/s；平均写带宽为 530 GiB/s，峰值 858 GiB/s。

![KV Cache 专用集群一天的读写带宽，以及每个请求的读写延迟分位数](kv-cache.png)

图 7，出自 DeepSeek-AI 的 3FS 论文。上图是整个集群的合计带宽，下图的读延迟是一次推理请求取齐所需 KV Cache 的时间，中位数为 14.7 ms，不是读取单个块的延迟。

另一组持续一周的观测中，V4-Flash 和 V4-Pro 的平均命中率分别约为 95.0% 和 97.6%。3FS 没有给缓存配置固定过期时间。作者统计每个被淘汰的块从最后一次访问到淘汰间隔多久，再取所有存储节点上观测到的最短间隔。一周里，这个下界对 API 请求至少是 2.7 天，对聊天请求至少是 7.7 天。

## 6. 讨论

**机械盘集群。** 最大的 HDD 实例保存约 500 PiB 网页和备份数据。为避免把大段顺序访问拆得太碎，块大小从 SSD 上的数百 KiB 增到数十 MiB。考虑到故障频率更高，HDD 集群使用三副本和 8+3 EC。

**元数据局部性。** 每个用户有自己的共享目录和私有目录，跨用户目录的操作很少。作者把按用户子树划分元数据列为后续工作，论文中的元数据仍由全局 FoundationDB 管理。

**接收端拥塞。** 读文件时，多个存储节点可能同时向一个客户端发起 RDMA WRITE。节点先向客户端申请许可，客户端最多允许 32 个接收请求同时在途。发往同一节点的一批读可以合成一个 RPC，只占一个名额；逐条流水发送则每个 RPC 都要占一个。写文件时由存储节点发起 RDMA READ，并在节点侧限制并发数。

## 7. 相关工作

Lustre、BeeGFS 等系统也通过条带化并行访问文件。与修改内核通信路径的 FUSE 优化方案不同，3FS 保留原有接口，另设批量数据通道。元数据管理与 HopsFS、Tectonic 类似，依赖分布式数据库。数据放置方面，FDS 同样要在单节点故障后分摊流量，3FS 用 BIBD 把多对节点的共现关系编码进同一条链。

## 8. 结论

3FS 让预处理任务继续使用普通文件接口，让训练任务并行读写检查点，也让推理服务按前缀批量读取缓存。三类工作负载共用同一套存储设计，但可以分别选择访问接口、冗余方式和故障恢复策略。

## 参考资料

- [DeepSeek-AI：3FS 论文全文，含图 1、图 2、图 7 和表 4](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/docs/3fs_paper.pdf)
- [USENIX FAST ’27：论文与完整作者名单](https://www.usenix.org/conference/fast27/presentation/zhou)
- [3FS 代码及随附文档的 MIT 许可，Copyright (c) 2025-2026 DeepSeek](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/LICENSE)
- [engine.rs：单块提交与空间映射更新](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/storage/chunk_engine/src/core/engine.rs#L1131-L1177)
- [FuseIo.cc：填写共享内存请求](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/lib/api/FuseIo.cc#L1229-L1290)
- [IovsNode.cc：目录句柄计数与退出清理](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fuse/virt/IovsNode.cc#L264-L315)
- [FuseClients.cc：批量请求持有缓冲区](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fuse/FuseClients.cc#L411-L447)
- [Shm.h：共享缓冲区引用](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/lib/common/Shm.h#L99-L121)
- [MetaClientImpl.cc：只读打开不带会话](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/client/meta/MetaClientImpl.cc#L1339-L1355)
- [Open.cc：只读操作的判定条件](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/meta/store/ops/Open.cc#L41-L44)
- [BatchOperation.cc：查询长度和更新截断版本](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/meta/store/ops/BatchOperation.cc#L728-L772)
- [FuseClients.h：记录已确认的写入终点](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fuse/FuseClients.h#L197-L226)
- [DirectRead.h：合并不同截断版本的长度](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fuse/DirectRead.h#L14-L22)
- [Schema.cc：从偏移到链 ID](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fbs/meta/Schema.cc#L76-L97)
- [Schema.cc：选链顺序与条带槽位](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/fbs/meta/Schema.cc#L165-L252)
- [StorageOperator.cc：转发与本地提交](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/storage/service/StorageOperator.cc#L1880-L1982)
- [ECRead.cc：读请求解析 EC 分片位置](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/client/storage/blob/ECRead.cc#L388-L400)
- [Blob.h：根据元数据重建 EC 链 ID 列表](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/client/storage/blob/Blob.h#L69-L195)
- [AddCrEcMappingOperation.cc：检查每条 EC 链的目标数量](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/mgmtd/ops/AddCrEcMappingOperation.cc#L60-L70)
- [StorageOperator.cc：重新检查链头身份](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/storage/service/StorageOperator.cc#L364-L386)
- [TargetMap.cc：不同链版本检查策略](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/storage/service/TargetMap.cc#L174-L195)
- [KvCacheRead.cc：降级读后的修复条件](https://github.com/deepseek-ai/3FS/blob/a17ef08a098acd5427c9179dbed7c3d82335e3f7/src/client/kvcache/KvCacheRead.cc#L994-L1053)
