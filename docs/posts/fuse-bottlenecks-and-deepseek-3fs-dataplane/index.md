---
title: "从FUSE的瓶颈看DeepSeek 3FS的数据面设计"
date: 2026-12-27
tags: ["FUSE", "3FS", "Linux 内核", "RDMA", "源码阅读"]
description: "结合 Linux v7.4 fs/fuse 与 DeepSeek 3FS 源码，拆解 FUSE 数据面的队列锁、拆片限流与跨进程拷贝瓶颈，并追踪 3FS USRBIO 如何通过共享内存与 RDMA 解耦数据路径。"
---

Linux FUSE 的队列锁、拆片与跨进程拷贝把小块随机读压在约 40 万 IOPS，DeepSeek 3FS 用共享内存和 RDMA 重做了数据面。

## 1. AI 存储负载与 FUSE 的吞吐天花板

大模型训练与推理对共享文件系统提出了一组相互制衡的约束。按 DeepSeek 3FS 论文披露的生产负载特征，训练侧每 5 到 20 分钟要写出约 10 TiB 的检查点，同时后训练与评测任务会并发读取旧版本；推理侧把约 100 PiB 的 KV Cache 放在独立 SSD 集群里，聚合读带宽超过 10 TiB/s，单次访问粒度落在 112 KiB 到 440 KiB 的随机块上。数据预处理框架 Smallpond 又依赖原子 `rename`、硬链接、符号链接，以及 DuckDB 直接打开 Parquet 文件的 POSIX 语义。

如果只在乎带宽，把客户端做成内核模块（类似 Lustre）或直接换对象存储接口就能跑满网卡。问题在于生产集群同时混跑着不同内核版本的 x86 和 ARM 机器：维护跨内核版本的内核态文件系统模块，调试、升级和防宕机成本都很高；放弃 POSIX 接口，又会失去现有工具链和原子目录语义。

FUSE（Filesystem in Userspace）是兼顾兼容性与开发隔离的现成入口，但它扛不住高速 RDMA 网卡和高并发中小块随机读。3FS 论文给出了实测天花板：**标准 FUSE 客户端在约 40 万 IOPS 处见顶**。以 4 KiB 随机读换算，对应约 1.6 GiB/s 带宽，而单台客户端节点配的是一张 200 Gbps（约 23.3 GiB/s）RDMA 网卡，连一成链路带宽都打不满。

这个上限不是某一个参数没调大，而是 Linux FUSE 协议与内核实现叠加出的四重结构性瓶颈。它们在 Linux `v7.4`（提交 `bff023e2`）中的根因与 DeepSeek 3FS（提交 `e23f2af4`）USRBIO 的对应解法如下：

| 瓶颈维度 | Linux `fs/fuse` 源码根因 | DeepSeek 3FS 数据面解法 |
| --- | --- | --- |
| 队列锁与调度往返 | 前后台请求都经同一把 `fiq->lock` 入 `fiq->pending`，每笔同步 I/O 触发应用与守护进程往返唤醒 | `Ior` 共享内存 SQ/CQ 环，批量推进原子游标，整批只触发一次信号量或管道门铃 |
| 拆片与并发限流 | `fuse_do_direct_io` 按 `max_pages` 拆片，异步 I/O 受 `max_background` 限流，越过 EOF 写退回独占 `inode_lock` | 守护进程按文件 `chunkSize` 本地拆块并由 `batch_io_coros` 协程并发驱动，写路径仅持共享 `InodeIoGate` 并延迟同步 `i_size` |
| 跨地址空间拷贝 | `fuse_copy_do` 在应用页与守护进程缓冲区之间 `memcpy`，且 `libfuse` 与 RDMA MR 地址空间隔离 | `Iov` 共享内存由双方 `MAP_SHARED` 映射并直接注册 `ibv_reg_mr`，存储节点 RDMA 直达共享区 |
| 协议缺少跨文件合批 | FUSE 按单请求独立递送，无法在提交边界把跨文件离散随机读打包成一个批次 | 单个 `IoRingJob` 可混装多文件多缓冲区请求，`PioV` 与 `StorageClient` 按存储节点合成为单次 Batch RPC |

## 2. Linux FUSE 数据面瓶颈的源码拆解

把一次普通 `pread` 或 `pwrite` 从应用进程追到 3FS 守护进程和远端存储节点，数据与控制流要跨越三次边界：应用态到内核 VFS、内核 `fuse.ko` 到 `/dev/fuse` 守护进程、守护进程再通过 RDMA 访问远端存储节点。

![Linux FUSE 数据面链路与核心瓶颈：请求经 VFS 拆片与单入口队列 fiq 唤醒 libfuse 线程，回复与写入数据必须经过 fuse_copy_do 跨地址空间拷贝并经 Daemon 缓冲池中转才能进入 RDMA](fuse-dataplane-bottlenecks.png)

图 1 标出了标准 FUSE 数据面上最重的两处关口：`fiq` 单入口队列锁和 `fuse_copy_do` 跨地址空间拷贝。

### 2.1 单入口队列锁与调度往返

在 Linux `v7.4` 的 `fs/fuse` 里，一个 FUSE 挂载连接对应一个 `struct fuse_conn`（`fc`），其下挂着唯一一个通道对象 `struct fuse_chan`（`fch`），`fch` 内嵌唯一的请求输入队列 `struct fuse_iqueue`（`fiq`，即 `&fch->iq`）。守护进程打开的每个 `/dev/fuse` 文件描述符对应一个 `struct fuse_dev`（`fud`），`fud` 指向同一个 `fch`，但各自携带一份处理中请求哈希表 `struct fuse_pqueue`（`fpq`，即 `&fud->pq`）。

应用线程发起同步读写时，`fs/fuse/dev.c` 的 `__fuse_request_send()` 标记同步唤醒，调用 `fuse_send_one(fiq, req)` 把请求送入输入队列，随后直接在 `request_wait_answer()` 睡眠等待回复。对于传统的 `/dev/fuse` 通道，`fiq->ops->send_req` 指向同文件的 `fuse_dev_queue_req()`：

```c
static void fuse_dev_queue_req(struct fuse_iqueue *fiq, struct fuse_req *req)
{
	bool sync = test_and_clear_bit(FR_SYNC_WAKEUP, &req->flags);

	spin_lock(&fiq->lock);
	if (fiq->connected) {
		fuse_request_assign_unique_locked(fiq, req);
		list_add_tail(&req->list, &fiq->pending);
		fuse_dev_wake_and_unlock(fiq, sync);
	} else {
		spin_unlock(&fiq->lock);
		req->out.h.error = -ENOTCONN;
		clear_bit(FR_PENDING, &req->flags);
		fuse_request_end(req);
	}
}
```

另一边，守护进程的 `libfuse` 工作线程阻塞在 `read(/dev/fuse)`，进入 `fs/fuse/dev.c` 的 `fuse_dev_do_read()`。它通过 `fud->chan` 拿到同一个 `fiq`，被唤醒后抢占同一把 `fiq->lock`，从 `fiq->pending` 头部摘下**一条**请求，随后还要锁住 `fpq->lock` 将该请求登记到 `fpq->io` 和 `fpq->processing` 哈希桶：

```c
struct fuse_chan *fch = fud->chan;
struct fuse_iqueue *fiq = &fch->iq;
struct fuse_pqueue *fpq = &fud->pq;
```

```c
req = list_entry(fiq->pending.next, struct fuse_req, list);
clear_bit(FR_PENDING, &req->flags);
list_del_init(&req->list);
spin_unlock(&fiq->lock);
```

```c
spin_lock(&fpq->lock);
/*
 *  Must not put request on fpq->io queue after having been shut down by
 *  fuse_chan_abort()
 */
if (!fpq->connected) {
	req->out.h.error = err = -ECONNABORTED;
	goto out_end;
}
list_add(&req->list, &fpq->io);
spin_unlock(&fpq->lock);
```

守护进程完成远端 I/O 后调用 `write(/dev/fuse)` 回复，进入 `fuse_dev_do_write()`：先锁 `fpq->lock` 按 `unique` 查找并移出 `processing`，拷贝完回包后再次锁 `fpq->lock` 摘链，最后调用 `fuse_request_end()` 执行 `wake_up(&req->waitq)` 唤醒原应用线程。

很多部署都会开启 `libfuse` 的 `clone_fd` 选项（3FS 在 `configs/hf3fs_fuse_main.toml` 里也默认开启 `clone_fd = true`），试图消除设备锁争用。在 `fs/fuse/dev.c` 的 `fuse_dev_ioctl_clone()` 中，它实际上只拆了一半：

```c
pq = fuse_pqueue_alloc();
if (!pq)
	return -ENOMEM;

new_fud = fuse_file_to_fud(file);
if (!fuse_dev_install_with_pq(new_fud, fud->chan, pq))
	return -EINVAL;
```

`clone_fd` 确实给每个 `libfuse` 工作线程分配了独立的 `fuse_pqueue`（拆开了在 `fuse_dev_do_read` 和 `fuse_dev_do_write` 中争用的 `fpq->lock`），但所有克隆出来的 `new_fud` 依然绑定到同一个 `fud->chan`。因此**整个挂载点的全部前台与后台请求（后台路径见 2.2 节）仍要挤过同一把 `fch->iq.lock`（即 `fiq->lock`）**。高并发小 I/O 下，几十个应用线程与几十个守护进程线程在同一把自旋锁上反复弹跳，叠加每笔同步请求必经的两次系统调用和两次线程切换，单挂载点 IOPS 很快被锁争用和调度延迟卡死。

### 2.2 请求拆片、后台并发上限与写锁串行化

除了入口队列锁，大块读写与高并发写还会在 `fs/fuse/file.c` 里撞上三道限制：单请求页数上限、后台队列流控和 inode 写锁。

在 Direct I/O 路径下，`fuse_do_direct_io()` 用一个 `while (count)` 循环把一次大读写切成多个 FUSE 请求，每片受 `nmax`（即 `fc->max_read` 或 `fc->max_write`）和 `fc->max_pages` 双重约束：

```c
while (count) {
	ssize_t nres;
	fl_owner_t owner = current->files;
	size_t nbytes = min(count, nmax);

	err = fuse_get_user_pages(&ia->ap, iter, &nbytes, write,
				  max_pages, fc->use_pages_for_kvec_io);
	if (err && !nbytes)
		break;

	if (write) {
		if (!capable(CAP_FSETID))
			ia->write.in.write_flags |= FUSE_WRITE_KILL_SUIDGID;

		nres = fuse_send_write(ia, pos, nbytes, owner);
	} else {
		nres = fuse_send_read(ia, pos, nbytes, owner);
	}
```

Linux `v7.4` 里，`fs/fuse/fuse_i.h` 定义的默认单请求页数 `FUSE_DEFAULT_MAX_PAGES_PER_REQ` 是 32 页（128 KiB）；即便守护进程在 `FUSE_INIT` 握手时声明 `FUSE_MAX_PAGES`，`fs/fuse/inode.c` 里的全局上限 `fuse_max_pages_limit` 默认也只有 256 页（1 MiB），必须额外调整内核 `sysctl`（`fs.fuse.max_pages_limit`）才能放宽。3FS 默认配置 `io_bufs.max_buf_size = '1MB'` 正好卡在这个 1 MiB 边界上。一次 16 MiB 的读写默认会被劈成 16 个 FUSE 请求，走同步路径时还要逐片串行等待回复。

如果应用改用异步 I/O（如 `io_uring` 或 `libaio` 发 `O_DIRECT`）且内核开启了 `FUSE_ASYNC_DIO`，`fuse_send_read()` 会转入 `fuse_async_req_send()` -> `fuse_simple_background()` -> `fuse_request_queue_background()`。在 `fs/fuse/dev.c` 里，所有后台请求先过通道级自旋锁 `fch->bg_lock` 和 `fch->max_background` 限流，再经 `flush_bg_queue()` 调用 `fuse_send_one(fiq, req)` 回到同一把 `fiq->lock`：

```c
spin_lock(&fch->bg_lock);
if (likely(fch->connected)) {
	fch->num_background++;
	if (fch->num_background == fch->max_background)
		fch->blocked = 1;
	list_add_tail(&req->list, &fch->bg_queue);
	flush_bg_queue(fch);
	queued = true;
}
spin_unlock(&fch->bg_lock);
```

```c
static void flush_bg_queue(struct fuse_chan *fch)
{
	struct fuse_iqueue *fiq = &fch->iq;

	while (fch->active_background < fch->max_background &&
	       !list_empty(&fch->bg_queue)) {
		struct fuse_req *req;

		req = list_first_entry(&fch->bg_queue, struct fuse_req, list);
		list_del(&req->list);
		fch->active_background++;
		fuse_send_one(fiq, req);
	}
}
```

`fs/fuse/dev.h` 中 `FUSE_DEFAULT_MAX_BACKGROUND` 默认是 12（3FS 的 `AsyncFuse::handleInit()` 并未修改这一默认值，除非在启动参数 `extra_args` 中另行配置）；在途后台请求数达到 `max_background` 时 `fch->blocked` 置 1，后续提交线程在 `fuse_get_req()` 里直接挂入 `fch->blocked_waitq` 休眠。即使在 `FUSE_INIT` 调大该值，非 `CAP_SYS_ADMIN` 进程仍会被 `max_user_bgreq` 截断，且后台调度依然串行经过 `bg_lock` 和 `fiq->lock`。

写路径上的锁限制更硬。对于缓冲写，`fuse_cache_write_iter()` 无条件持独占 `inode_lock(inode)`。即便 3FS 在 `src/fuse/AsyncFuse.cc` 打开文件时显式启用了 `fi->parallel_direct_writes = true`（并在传入 `O_DIRECT` 或关闭 `enable_read_cache` 时置位 `fi->direct_io`），`fs/fuse/file.c` 的 `fuse_dio_wr_exclusive_lock()` 仍把四个条件打回独占锁：

```c
if (!(ff->open_flags & FOPEN_PARALLEL_DIRECT_WRITES))
	return true;

/*
 * Append will need to know the eventual EOF - always needs an
 * exclusive lock.
 */
if (iocb->ki_flags & IOCB_APPEND)
	return true;

/* shared locks are not allowed with parallel page cache IO */
if (test_bit(FUSE_I_CACHE_IO_MODE, &fi->state))
	return true;

/* Parallel dio beyond EOF is not supported, at least for now. */
if (fuse_io_past_eof(iocb, from))
	return true;
```

对训练检查点这种“多协程往同一个大文件不同偏移追加写”的场景，只要写入越过当前 `i_size`（`fuse_io_past_eof`），`fuse_dio_lock()` 仍会退回独占 `inode_lock(inode)`，同文件的并发直写在 VFS 入口排成单列。

### 2.3 跨地址空间拷贝与 RDMA 零拷贝断裂

即使绕开锁和并发上限，FUSE 在数据搬运上仍有一道硬墙：**应用进程和 FUSE 守护进程分处两个独立虚拟地址空间，内核模块必须在两者之间来回拷贝载荷。**

在 `fs/fuse/dev.c` 里，`struct fuse_copy_state` 的 `cs->write` 标志表示拷贝方向：`cs->write == true` 代表写入守护进程的读缓冲区（即 `/dev/fuse` `read()`，对应 FUSE WRITE 请求）；`cs->write == false` 代表从守护进程的回复缓冲区读出（即 `/dev/fuse` `write()`，对应 FUSE READ 回复）。两个方向的拷贝核心都落到 `fuse_copy_do()`：

```c
static int fuse_copy_do(struct fuse_copy_state *cs, void **val, unsigned *size)
{
	unsigned ncpy = min(*size, cs->len);
	if (val) {
		void *pgaddr = kmap_local_page(cs->pg);
		void *buf = pgaddr + cs->offset;

		if (cs->write)
			memcpy(buf, *val, ncpy);
		else
			memcpy(*val, buf, ncpy);

		kunmap_local(pgaddr);
		*val += ncpy;
	}
	*size -= ncpy;
	cs->len -= ncpy;
	cs->offset += ncpy;
	if (cs->is_uring)
		cs->ring.copied_sz += ncpy;

	return ncpy;
}
```

即便开启 FUSE `splice`（`FUSE_CAP_SPLICE_READ` / `FUSE_CAP_SPLICE_WRITE`），Direct I/O 场景下也省不掉这次拷贝。在 `fs/fuse/file.c` 中，`fuse_get_user_pages()` 提取 Direct I/O 用户页后会置位 `ap->args.user_pages = true`；进入 `fs/fuse/dev.c` 的 `fuse_copy_folio()` 后，只有非 Direct I/O 的内核页缓存 folio（`!args->user_pages`）在 `/dev/fuse` `splice_read`（`cs->write == true`）方向上能走 `fuse_ref_folio()` 零拷贝引用页，Direct I/O 用户页会直接退回 `fuse_copy_fill()` + `fuse_copy_do()` 做 `memcpy`：

```c
while (!cs->skip_folio_copy && count) {
	if (cs->write && cs->pipebufs && folio) {
		/*
		 * Can't control lifetime of pipe buffers, so always
		 * copy user pages.
		 */
		if (cs->req->args->user_pages) {
			err = fuse_copy_fill(cs);
			if (err)
				return err;
		} else {
			return fuse_ref_folio(cs, folio, offset, count);
		}
	} else if (!cs->len) {
		err = fuse_copy_fill(cs);
		if (err)
			return err;
	}
	if (folio) {
		void *mapaddr = kmap_local_folio(folio, offset);
		void *buf = mapaddr;
		unsigned int copy = count;
		unsigned int bytes_copied;

		if (folio_test_partial_kmap(folio) &&
		    count > PAGE_SIZE - offset_in_page(offset))
			copy = PAGE_SIZE - offset_in_page(offset);

		bytes_copied = fuse_copy_do(cs, &buf, &copy);
		kunmap_local(mapaddr);
		offset += bytes_copied;
		count -= bytes_copied;
	} else
		offset += fuse_copy_do(cs, NULL, &count);
}
```

原因是生命周期不匹配：管道里的页引用可能滞留在用户态管道中，活得比单次 FUSE 请求更久，而 Direct I/O 在系统调用返回后会立刻释放对应用用户页的 pin，如果把用户页直接引用进管道，守护进程可能读到已被应用回收或复用的内存；页缓存 folio 由内核统一引用计数管理，才允许 `fuse_ref_folio()`。而在读回复侧（`fuse_dev_splice_write()`），`cs->write` 为 `false`，同样跳过 `fuse_ref_folio()` 进入 `fuse_copy_do()`。因此 3FS 在 `src/fuse/FuseConfig.h` 中直接默认关闭 `enable_splice = false`，避免多一层管道分配与拷贝开销。

在 3FS 的标准 FUSE 数据面上，RDMA 内存注册要求会把这种拷贝进一步放大。

读路径（`src/fuse/AsyncFuse.cc` `AsyncFuse::handleRead`）里，因为应用读缓冲区不在守护进程地址空间，3FS 无法把应用地址注册成 RDMA Memory Region（MR），只能从预注册池 `d.bufPool` 租一块 RDMA 内存，让存储节点 RDMA WRITE 到池内存，再调用 `fuse_reply_buf()` 写入 `/dev/fuse`：

```cpp
auto rdmabuf = co_await d.bufPool->allocate();
if (!rdmabuf) {
  XLOGF(CRITICAL, "Failed to allocate RDMA buffer");
  handle_error(req, Result<Void>(makeError(StatusCode::kNotEnoughMemory)));
  co_return false;
}
memh.emplace(rdmabuf);
```

```cpp
fuse_reply_buf(req, (char *)memh->data(), res[0]);
```

每读 1 字节，数据先由网卡 DMA 到守护进程的 `bufPool`，再由 `fuse_dev_do_write()` -> `fuse_copy_do()` 拷进应用直读页（`O_DIRECT`）或内核页缓存；3FS 默认开启 `enable_read_cache = true`，未带 `O_DIRECT` 的普通缓冲读还要再从页缓存拷一次到应用缓冲区。

写路径（`src/fuse/FuseOps.cc` `hf3fs_write`、`src/fuse/WritePayload.h` `WritePayload::copy` 与 `src/fuse/AsyncFuse.cc` `registeredPayload`）代价更高：`libfuse` 读完 `/dev/fuse` 调进 `hf3fs_write()` 时，参数 `buf` 是线程私有接收缓冲区，回调返回即被复用，而 3FS 的 `handleWrite()` 交由异步协程执行，因此回调里必须立刻把载荷再拷一份出来：

```cpp
// libfuse reuses buf once this returns. A large payload may wait here for a registered buffer
// (io_bufs.write_pool_wait_when_full), but only while fewer than half of the libfuse threads are waiting.
auto &clients = AsyncFuse::getFuseClientsInstance();
const auto &bufs = clients.config->io_bufs();
auto payload = WritePayload::copy(*clients.writeBufPool,
                                  bufs.write_pool_threshold().toInt(),
                                  buf,
                                  size,
                                  bufs.write_pool_wait_when_full(),
                                  clients.writePoolWaitLimit.get());
```

在 `WritePayload::copy()` 中，小于阈值 `write_pool_threshold`（默认 `2 MiB`）的写入直接走 `heapCopy()` 拷进普通堆内存；进入 `registeredPayload()` 时，凡不是已注册池缓冲区的载荷还要再拷一次进 `d.bufPool` 才能给存储节点做 RDMA READ：

```cpp
if (size < threshold) {
  return heapCopy(data, size);
}
```

```cpp
static CoTask<Result<IOBuffer>> registeredPayload(const WritePayload &payload) {
  if (const auto *registered = payload.registered()) {
    co_return IOBuffer(*registered);
  }
  auto rdmabuf = co_await d.bufPool->allocate();
  if (!rdmabuf) {
    co_return makeError(StatusCode::kNotEnoughMemory, "cannot allocate a registered buffer for the write payload");
  }
  IOBuffer memh(rdmabuf);
  memcpy(memh.data(), payload.data(), payload.size());
  co_return memh;
}
```

把整条写入链路的 CPU `memcpy` 算清楚：

- **Direct I/O 写（`O_DIRECT` 或关闭 `enable_read_cache`）**：至少经过 2 次拷贝（大块挂载且单次写 `>= 2 MiB` 且命中 `writeBufPool` 时：应用页 -> `libfuse` 接收缓冲区 -> `writeBufPool`）；在默认 `1 MiB` 挂载下所有单次写都低于 `2 MiB`（或 `writeBufPool` 耗尽回退堆拷贝时），会经过 **3 次**拷贝（多出 `heapCopy` -> `d.bufPool` 这一步）。
- **普通缓冲写（默认开启 `enable_read_cache`，未传 `O_DIRECT`）**：在 `fuse_copy_do()` 之前还要多一次“应用缓冲区 -> 内核页缓存”拷贝，合计 **3 到 4 次**。

当单机尝试逼近 200 Gbps 双向带宽时，这些反复读写主存的 CPU 拷贝会直接打满内存控制器带宽和核数。

### 2.4 Passthrough 与 FUSE over io_uring 的适用边界

Linux 6.14 到 `v7.4` 已经合入了 `FUSE_PASSTHROUGH` 和 `FUSE over io_uring`（`fs/fuse/dev_uring.c`），但对照 `v7.4` 源码，它们都满足不了分布式 RDMA 文件系统的要求。

先看 `fs/fuse/passthrough.c` 的 `fuse_passthrough_read_iter()`：

```c
if (!backing_file)
	return fuse_ext_map_read_iter(iocb, iter);

return backing_file_read_iter(backing_file, iter, iocb, iocb->ki_flags, &ctx);
```

Passthrough 要求每个 FUSE 文件背后存在本机内核可直达的 `backing_file`（本地文件系统文件），或者通过 `fuse_ext_map_read_iter()` 映射到本地块设备/DAX 区间。分布式 RDMA 存储客户端的数据在几百台远端存储节点的 SSD 上，本机没有对应的内核文件或本地块映射，无法走直通。

再看 `FUSE over io_uring`。它确实用按 CPU 拆分的环形队列（`fuse_ring_queue`）替换了 `/dev/fuse` 读写系统调用，并且在 Linux `v7.4` 里通过 `fuse_uring_set_up_zero_copy()` 提供了内核态零拷贝支持。但在 `fs/fuse/dev_uring.c` 和 `fs/fuse/dev.c` 里仍存在三个限制：

```c
void fuse_uring_queue_fuse_req(struct fuse_iqueue *fiq, struct fuse_req *req)
{
	struct fuse_ring *ring = req->chan->ring;
	struct fuse_ring_queue *queue;
	struct fuse_ring_ent *ent = NULL;
	int err;

	err = -EINVAL;
	queue = fuse_uring_task_to_queue(ring);
	if (!queue)
		goto err;

	fuse_request_assign_unique(fiq, req);
```

```c
inline void fuse_request_assign_unique(struct fuse_iqueue *fiq,
				       struct fuse_req *req)
{
	if (req->in.h.opcode != FUSE_NOTIFY_REPLY)
		req->in.h.unique = fuse_get_unique(fiq);

	/* tracepoint captures in.h.unique and in.h.len */
	trace_fuse_request_send(req);
}
```

```c
u64 fuse_get_unique(struct fuse_iqueue *fiq)
{
	u64 ret;

	spin_lock(&fiq->lock);
	ret = fuse_get_unique_locked(fiq);
	spin_unlock(&fiq->lock);

	return ret;
}
```

```c
err = io_buffer_register_bvec(ent->cmd, bvs, ap->num_folios,
			      fuse_zero_copy_release, zc_bvs,
			      ddir, ent->zero_copy_index,
			      issue_flags);
```

1. **零拷贝不对接用户态 RDMA Verbs**：`io_buffer_register_bvec()` 把请求对应的内核页数组（`bio_vec`）注册成 `io_uring` 内部的固定缓冲区槽位，供内核态 `IORING_OP_READ_FIXED` 或 `IORING_OP_SEND_ZC` 使用。用户态 RDMA 驱动（`libibverbs`）需要的是长期稳定映射、提前注册好 `lkey`/`rkey` 的内存区域，无法拿一次性的内核 `io_uring` bvec 槽位直接让远端网卡发起单边 RDMA WRITE/READ。
2. **协议递送模型仍按单请求解耦，且未能彻底摆脱全局锁**：在 Linux `v7.4` 中，`fuse_uring_queue_fuse_req()` 调用 `fuse_request_assign_unique()` 时仍会经 `fuse_get_unique()` 抢占全局 `fiq->lock` 递增请求号；更关键的是，即便应用侧用 `io_uring` 或 `libaio` 异步提交多个 fd 的读请求，内核 FUSE 协议层仍按单文件单段 `fuse_req` 逐条递送，缺乏把 KV Cache 跨文件随机读显式打包成同一批次交给存储客户端合并的语义。
3. **跨内核版本兼容性约束**：`FUSE over io_uring` 依赖 6.14+ 新内核，而在混部多版本内核、兼顾 x86 与 ARM 的生产 AI 集群里，无法要求全集群统一升级内核。

要同时保住跨内核兼容性、POSIX 语义与 200 Gbps 级 RDMA 吞吐，只能把**控制面和通用兼容读写留在 FUSE**，把**高频批量数据面彻底搬出内核路径**。

## 3. DeepSeek 3FS 的数据面解耦与 USRBIO 实现

DeepSeek 3FS 采用数据路径解耦（Data-Decoupled FUSE Client）架构，对外提供用户态共享内存数据面接口 **USRBIO**。应用仍把 3FS 当作普通 FUSE 目录挂载，继续用标准 `open()`、`stat()`、`rename()` 完成路径解析、权限检查与文件描述符获取；进入高频随机读写时，客户端库 `libhf3fs_api_shared` 绕开 `pread`/`pwrite`，通过两块与 3FS 守护进程共享的内存对象 **Iov** 和 **Ior** 直接交换数据与请求。

![DeepSeek 3FS 控制面与 USRBIO 数据面解耦：控制面继续走 Linux fuse.ko 完成元数据、缓冲区注册与进程退出清理；数据面通过共享请求环 Ior、批量聚合模块 PioV 与注册为 RDMA MR 的共享数据区 Iov 实现零拷贝直达存储节点](3fs-usrbio-dataplane.png)

图 2 展示了控制面与数据面的分工。控制面借用虚拟目录 `<mount>/3fs-virt/iovs` 建立共享内存绑定并监听进程退出，数据面则把应用批量提交、守护进程本地拆块聚合与网卡 RDMA 直达连成一条无内核介入的通道。

### 3.1 共享数据区 Iov 与分段 RDMA 注册

消除跨地址空间拷贝的前提，是让应用进程与 3FS 守护进程映射同一批物理页，并由守护进程提前完成 RDMA 注册。

应用初始化时调用 `hf3fs_iovcreate()`（`src/lib/api/FuseIo.cc`）。默认路径下，它创建一个 `ShmBuf`（经 `shm_open` 在 `/dev/shm` 建文件并以 `MAP_SHARED` 映射，按 `numa` 参数绑定 NUMA 节点），随后在 FUSE 虚拟目录 `<mount>/3fs-virt/iovs/` 下创建符号链接，把共享内存路径和属性编码进链接名：

```cpp
auto link = fmt::format("{}/3fs-virt/iovs/{}{}{}{}{}",
                        hf3fs_mount_point,
                        shm->id.toHexString(),
                        block_size ? fmt::format(".b{}", block_size) : std::string(),
                        is_io_ring ? fmt::format(".{}{}", for_read ? 'r' : 'w', io_depth) : std::string(),
                        is_io_ring ? fmt::format(".t{}", timeout) : std::string(),
                        is_io_ring && flags != 0 ? fmt::format(".f{:b}", flags) : std::string());
auto lres = symlink(target.c_str(), link.c_str());
```

用标准 `symlink()` 充当注册通道有一个直接收益：内核 VFS 与 FUSE 会自动把经过内核校验的 `uid`、`gid`、`pid` 带进 `fuse_req_ctx`，守护进程无需另建一条 Unix Socket 鉴权协议。

守护进程收到 `FUSE_SYMLINK` 后进入 `IovsNode::symlink()` -> `IovTable::addIov()`（`src/fuse/IovTable.cc`），以 `MAP_SHARED` 映射同一份共享内存，登记进全局表 `iovs->table` 与 `shmsById`，随后对数据缓冲区触发 RDMA 注册：

```cpp
if (!iovaRes->isIoRing) {  // io ring bufs don't need to be registered for ib io
  folly::coro::blockingWait(shm->registerForIO(exec, sc, recordMetrics));
}
```

外层虽然写了 `blockingWait(shm->registerForIO(...))`，但它并**不会阻塞等待 `ibv_reg_mr()` 全部跑完**：`registerForIO()` 做成协程只是为了重入时等待上一次注册结束；对于新建的 `ShmBuf`，`IovsNode::symlink()` 传入的是非空后台线程池（`&d.client->tpg().bgThreadPool().randomPick()`），`registerForIO()` 把逐段注册闭包投递给 `exec` 后立即返回，应用马上就能发起 I/O。

AI 进程经常一次性申请几 GiB `Iov` 池，整块同步 `ibv_reg_mr()` 可能卡住数百毫秒。在 `src/lib/common/Shm.cc` 的 `ShmBuf::registerForIO()` 中，大缓冲区按 `blockSize` 切成若干段，后台线程逐段调用 `sc.registerIOBuffer()` -> `RDMABuf::Inner::registerMemory()` -> `IBDevice::regMemory()`，为本机每张 IB/RoCE 网卡的 Protection Domain（`pd_`）执行 `ibv_reg_mr()` 并缓存 `rkey`，每段注册完成即唤醒对应的 Folly 协程同步原语 `memhBatons_[i]`：

```cpp
auto f = [this, &sc, recordMetrics = std::move(recordMetrics)]() {
  for (size_t i = 0; i < memhs_.size(); ++i) {
    auto res = sc.registerIOBuffer(bufStart + blockSize * i, std::min(size - blockSize * i, blockSize));
    if (!res) {
      XLOGF(ERR,
            "failed to register buffer @{} seg #{} with bytes {} block size {} code {} msg {}",
            (void *)bufStart,
            i,
            size,
            blockSize,
            res.error().code(),
            res.error().message());
    } else {
      memhs_[i].store(std::make_shared<storage::client::IOBuffer>(std::move(*res)));
      recordMetrics();
      memhBatons_[i].post();
    }
  }

  memhBaton_.post();
};
if (exec) {
  exec.get()->add(std::move(f));
} else {
  f();
}
```

真正发起 I/O 获取该段内存句柄时，`ShmBuf::memh()` 只等待落点所属那一段的 baton，不必等整块多 GiB 缓冲全部注册完成：

```cpp
CoTask<std::shared_ptr<storage::client::IOBuffer>> ShmBuf::memh(size_t off) {
  auto idx = off / blockSize;
  if (regging_ && !memhs_[idx].load()) {
    co_await memhBatons_[idx];
  }

  co_return memhs_[idx].load();
}
```

另一个边界在 `blockSize` 参数：`ShmBuf` 构造函数初始化列表写了 `blockSize(bsz ? bsz : sz)`，传入 `0` 会被归一化为整块 `size`（1 个段），不会发生除零。但如果启用了多段切分（`0 < blockSize < size`），`src/lib/common/Shm.h` 的 `ShmBufForIO::memh()` 会拒绝任何跨段边界的单笔 I/O：

```cpp
CoTryTask<storage::client::IOBuffer *> memh(size_t len) const {
  XLOGF(DBG, "shm buf for io off {} buf ptr {}", off_, (void *)buf_.get());
  XLOGF(DBG, "shm block size {}", buf_->blockSize);
  if (len && off_ / buf_->blockSize != (off_ + len - 1) / buf_->blockSize) {
    co_return makeError(StatusCode::kInvalidArg);
  }
  co_return (co_await buf_->memh(off_)).get();
}
```

业务切分 `Iov` 内存池时必须确保单笔读写落在同一 `blockSize` 段内，否则会直接收到 `kInvalidArg`。

### 3.2 共享请求环 Ior 与异步批量收发

请求通道 `Ior` 是一块由应用与守护进程共同映射的共享内存环形队列。设计上有两点需提前明确：一是每个 `Ior` 在创建时就固定了单向读写属性（`for_read` 为真仅用于读，为假仅用于写，不能混发）；二是它的游标命名与 Linux `io_uring` 恰好相反，生产者推进 `sqeHead`/`cqeHead`，消费者推进 `sqeTail`/`cqeTail`。

`src/fuse/IoRing.h` 定义了这块共享内存的完整布局：

```cpp
sqeHead_((int32_t *)buf),
sqeTail_((int32_t *)(buf + ringMarkerSize())),
cqeHead_((int32_t *)(buf + ringMarkerSize() * 2)),
cqeTail_((int32_t *)(buf + ringMarkerSize() * 3)),
sqeHead(*sqeHead_),
sqeTail(*sqeTail_),
cqeHead(*cqeHead_),
cqeTail(*cqeTail_),
ringSection((IoArgs *)(buf + ringMarkerSize() * 4)),
cqeSection((IoCqe *)(ringSection + entries)),
sqeSection((IoSqe *)(cqeSection + entries)),
slots(entries - 1),
```

四个游标按 `std::atomic_ref<int32_t>::required_alignment` 对齐后依次排列，随后是参数槽 `ringSection`、完成队列 `cqeSection`、提交队列 `sqeSection`，末尾紧跟着一个跨进程共享信号量 `sem_t cqeSem`（`sem_init(sem, 1, 0)`），专门用于唤醒等待该环完成结果的应用线程。

使用一个已打开的 3FS 文件前，应用须调用一次 `hf3fs_reg_fd()`（`src/lib/api/FuseIo.cc`）：它通过 `ioctl(fd, HF3FS_IOC_GET_MAGIC_NUM)` 验证挂载类型，再用 `statx(fd, "", AT_EMPTY_PATH | AT_STATX_DONT_SYNC, STATX_INO, &stx)` 取出 64 位 inode ID，缓存在进程内按整数 `fd` 索引的原子数组 `regfds[fd]` 中。调用方关闭 `fd` 前必须先调用 `hf3fs_dereg_fd(fd)` 清掉对应槽位；如果直接 `close(fd)` 而未注销，槽位里仍残留旧 inode 映射，之后系统把同一整数 fd 复用给新文件时，再次调用 `hf3fs_reg_fd()` 会因槽位非空返回 `EINVAL`（若未重新注册就发 I/O，还会指向旧 inode）。

热路径上，应用连续调用 `hf3fs_prep_io()` 填充多笔请求，全程不陷入内核：

```cpp
auto idx = ring.slots.alloc();
if (!idx) {  // ring is full
  return -EAGAIN;
}

auto &args = ring.ringSection[*idx];
memcpy(args.bufId, iov->id, sizeof(iov->id));
args.bufOff = p - iov->base;
args.fileIid = regfd->iid.u64();
args.fileOff = off;
args.ioLen = len;
args.userdata = userdata;
args.setSubmit(false);
```

随后将槽位下标写入 `sqeSection`。在非严格批处理模式下，`ring.addSqe()` 立刻推进原子游标 `sqeHead`；在严格批处理模式（`HF3FS_IOR_STRICT_BATCH`）下，`addSqeOnly()` 只填槽不推进游标，等应用填完一整批后调用 `hf3fs_submit_ios()`，由 `ring.submit()` 把最后一条 `IoArgs.ioLen` 的第 63 位置 1 作为批次边界、一次性更新 `sqeHead`，最后只触发一次 `ringDoorbell(iorh)`：

```cpp
if (ring.flags & HF3FS_IOR_STRICT_BATCH) {
  // submit(0) would re-mark a stale sqe whose slot may have been reused
  if (iorh.submitted > 0) {
    ring.submit(iorh.submitted);
  }
  // only strict batches count their IOs, other rings may be submitted from several threads
  iorh.submitted = 0;
}
ringDoorbell(iorh);
```

提交唤醒默认走挂载点全局的 `/dev/shm` 命名信号量（路径暴露在 `<mount>/3fs-virt/iovs/submit-ios` 符号链接中），因为守护进程侧只有专职的 `FuseClients::watch()` 线程统一扫描所有活跃 `IoRing`；而完成通知按环独立挂在各自的 `cqeSem` 上，只唤醒对应的应用消费线程。发 64 笔随机 4 KiB 读，FUSE 需要 64 次系统调用与 64 次 `fiq->lock` 争用，USRBIO 只需在共享内存里填 64 个结构体并按一次门铃。

守护进程侧由 `FuseClients::watch()`（fd 注册模式下由 `watchDoorbells()` 配合 `epoll`）扫描各环，并把认领出的 `IoRingJob` 投递进有界任务队列 `iojq`，由 `batch_io_coros`（默认 128 个）协程工人并发执行。`watch()` 还支持短时自旋（`io_watch_spin_us`）：只要刚扫到过任务，就在配置微秒窗口内忙轮询 `scanIoRings()`，省掉 `sem_timedwait` 的唤醒延迟。

认领批次的策略写在 `src/fuse/IoRingQueue.cc` 的 `IoRing::jobsToProc()` 与 `IoRing::startJob()`：

- **`HF3FS_IOR_STRICT_BATCH`**：扫描 `sqeSection` 直到遇到 `args.getSubmit()` 为真的边界，严格按应用提交的批次切出 `IoRingJob`。
- **`ioDepth > 0`**：攒够 `ioDepth` 条 SQE 且 CQ 空位充足才认领，适合固定 batch 大小的数据加载。
- **`ioDepth < 0`**：单次最多认领 `-ioDepth` 条，不足时等待 `timeout` 超时后再发。
- **`ioDepth == 0`**：有任务即认领；当工作协程从 `iojq` 取出任务准备执行前，`startJob()` 还会把排队期间新到达同一环的 SQE 直接折叠进当前 `IoRingJob`（受 `io_job_extend_cap` 与 `io_job_extend_max_bytes` 约束），在繁忙时自动拉大批次：

```cpp
auto tail = sqeTail.load();

auto cqeAvail = entries - 1 - processing_ - cqeCount();
auto ext = std::min({sqeCount(), cqeAvail, maxIos - toProc});
if (maxBytes) {
  size_t bytes = 0;
  for (int i = 0; i < toProc; ++i) {
    bytes += ringSection[job.sqes[i].index].getIoLen();
  }
  int n = 0;
  for (; n < ext; ++n) {
    bytes += ringSection[sqeSection[(tail + n) % entries].index].getIoLen();
    if (bytes > maxBytes) {
      break;
    }
  }
  ext = n;
}
if (ext <= 0) {
  return;
}

appendSqes(job, tail, ext);
```

批次完成后，`IoRing::completeSqes()` 一次性写入全部 `IoCqe`、推进 `cqeHead` 并执行一次 `sem_post(cqeSem.get())`。应用在 `hf3fs_wait_for_ios()` 中先纯用户态轮询 `cqeHead != cqeTail`，通过 `cqeTail.compare_exchange_strong()` 取出完成项并归还槽位，仅在尚未凑齐 `min_results` 时进入 1 ms 步长的 `sem_timedwait`。

### 3.3 跨文件按节点聚合与直达 Iov 的 RDMA 传输

3FS 把每个文件按固定 `chunkSize`（默认 512 KiB）切块，采用静态数据放置策略：文件创建时在 inode 中记录块大小、所选链集合和随机种子，客户端本地缓存集群链配置表（`RoutingInfo`）后，无需再问元数据服务，就能直接把任意 `(inode, offset)` 映射到对应的复制链 `ChainId` 和块标识 `ChunkId`；在链式复制（CRAQ）架构下，无在途写入时读请求可分摊到链上任意副本节点。

在 `src/fuse/IoRing.cc` 的 `IoRing::process()` 中，一个 `IoRingJob` 允许混装来自多个不同文件 `fileIid` 和多个不同 `Iov` 缓冲区 `bufId` 的请求。工作协程批量查出全部缓存的 inode 对象（`RcInode`）和共享缓冲区句柄 `ShmBufForIO`，交给同一个 `PioV` 执行器拆块并打包。`PioV::addRead()`（`src/fuse/PioV.cc`）沿 `chunkSize` 切分每个文件请求，把应用 `Iov` 的目标指针 `(uint8_t *)buf + bufOff` 和预注册的 RDMA 句柄 `&memh` 直接绑定进 `ReadIO`：

```cpp
RETURN_ON_ERROR(chunkIo(inode,
                        off,
                        len,
                        [this, &memh, &bufOff, idx, buf](storage::ChainId chain,
                                                         storage::ChunkId chunk,
                                                         uint32_t,
                                                         uint32_t chunkOff,
                                                         uint32_t chunkLen) {
                          XLOGF(DBG, "chunked read into buf {} buff off {}", buf, bufOff);
                          rios_.emplace_back(storageClient_.createReadIO(chain,
                                                                         chunk,
                                                                         chunkOff,
                                                                         chunkLen,
                                                                         (uint8_t *)buf + bufOff,
                                                                         &memh,
                                                                         reinterpret_cast<void *>(idx)));
                          bufOff += chunkLen;
                        }));
```

随后 `ioExec.executeRead()` 进入 `StorageClientImpl::batchRead()`（`src/client/storage/StorageClientImpl.cc`）。`selectRoutingTargetForOps()` 为每个块选定目标存储节点 `NodeId` 后，`buildBatchesFromOps()` 将来自不同文件、不同偏移的块请求**按目标 `NodeId` 归并**：

```cpp
std::unordered_map<GroupKey, std::vector<Op *>, GroupKeyHash> groupedOps;

for (auto op : ops) {
  auto nodeId = op->routingTarget.targetInfo.nodeId;
  auto chainId = groupByChain ? ChainId(op->routingTarget.chainId) : ChainId(0);
  groupedOps[{nodeId, chainId}].push_back(op);
}
```

开启 `merge_pending_read_batches()` 时，并发协程发往同一存储节点、正在排队等待并发信号量配额的多个批次还会在 `perServer.reads` 队列中继续合并。组装 RPC 时，`buildReadRequest()` 把每笔非内联传输（`!op->inlineXmit`）的 `Iov` 地址、长度与 `rkey` 编码进 `RDMARemoteBuf`：

```cpp
if (op->inlineXmit) {
  numInlineXmitOps++;
} else {
  size_t offset = op->data - op->buffer->data();
  rdmabuf = op->buffer->toRemoteBuf(offset, op->length);
}
```

数据落地由存储节点单边发起批量 RDMA 完成。读路径上，`StorageOperator::batchRead()` 用 Direct I/O 把本批 chunk 从 NVMe SSD 读入本地缓冲区，再通过 `src/storage/aio/BatchReadJob.cc` 的 `BatchReadJob::addBufferToBatch()` 将整批远端 `rdmabuf`（即客户端应用映射的 `Iov` 物理内存）聚合成一次批量 **RDMA WRITE**：

```cpp
for (auto &job : jobs_) {
  if (job.result().lengthInfo && job.state().localbuf.valid() && job.readIO().rdmabuf.valid()) {
    auto length = *job.result().lengthInfo;
    auto localbuf = job.rdmaBuffer(length);

    auto result = batch.add(job.readIO().rdmabuf, localbuf);
```

写路径对称：`src/storage/service/StorageOperator.cc` 用 `ibSocket->rdmaReadBatch()` 组装一次批量 **RDMA READ**，直接从客户端共享 `Iov` 拉取整批写入数据并持久化到 SSD：

```cpp
if (auto ibSocket = tr ? tr->ibSocket() : nullptr) {
  auto readBatch = ibSocket->rdmaReadBatch();
  readBatch.reserve(numOps, numOps);
  size_t rdmaBatchSize = 0;
  for (auto &ctx : opCtxs) {
    if (!ctx.needsRdmaRead) {
      continue;
    }
    // Use the span overload to borrow ctx.rdmaBuf without consuming it;
    // ownership is transferred to doUpdate in Phase C.
    auto batchAddResult = readBatch.add(ctx.payload->rdmabuf, std::span(&ctx.rdmaBuf, 1));
```

整条数据通路上，主机端既没有 `fuse.ko` 介入，也没有一次 CPU `memcpy`。

对于 2.2 节提到的同文件并发越过 EOF 写入，USRBIO 同样绕开了 VFS 独占 `inode_lock`。在 `IoRing::process()` 写分支中，`InodeIoGate::lockWrites()`（`src/fuse/InodeIoGate.h`）按 inode ID 排序后只获取**共享锁**（`co_scoped_lock_shared()`），仅与 `truncate` 互斥，允许多个写批次并行落盘：

```cpp
static CoTask<WriteLocks> lockWrites(Gates gates) {
  std::sort(gates.begin(), gates.end(), [](const auto &lhs, const auto &rhs) { return lhs.first < rhs.first; });
  WriteLocks locks;
  locks.reserve(gates.size());
  // One lock per inode and a stable order avoid recursive reader acquisition
  // behind a waiting writer and cycles between multi-inode IO Ring batches.
  for (auto &[id, gate] : gates) locks.push_back(co_await gate->mutex.co_scoped_lock_shared());
  co_return locks;
}
```

存储节点确认落盘后，`IoRing::process()` 调用 `RcInode::finishWrite()`（`src/fuse/AsyncFuse.cc`）在客户端本地 `dynamicAttr` 里记录最新的长度提示 `offset + ret` 并把 `pinode.id` 放进 `d.dirtyInodes`，由后台 `periodicSyncScan`（默认 30 秒周期）、`fsync`/`flush`/`close` 延迟同步到元数据服务，或在 `stat` 时直接本地合并（`merge_on_stat`），避免每次写入都触发 FoundationDB 事务竞争：

```cpp
} else if (ret >= 0) {
  end = meta::VersionedLength{ret ? offset + ret : 0, version};
}
// Under the lock, so the write time kept for this inode is its latest. A failed write may have
// changed data; a zero-byte write did not.
finishWriteLocked(*guard,
                  userInfo,
                  std::move(ticket),
                  end,
                  dropped,
                  finishedTails,
                  ret != 0 ? std::optional(UtcClock::now()) : std::nullopt);
(co_await d.dirtyInodes.coLock())->insert(pinode.id);
```

### 3.4 绕过内核后的权限校验、崩溃回收与 fd 注册

绕过内核 VFS 后，守护进程必须自己接管内核原本承担的两项职责：访问权限校验和进程崩溃后的资源回收。

**用户态权限校验。** 在 `IoRing` 里，应用直接填入 `fileIid` 和 `bufId`，内核无从校验这笔请求是否合法。守护进程在 `FUSE_OPEN`/`FUSE_RELEASE` 时按 `uid` 维护每个 inode 的打开计数 `userOpens`，并在 `FUSE_SYMLINK` 注册 `Ior`/`Iov` 时绑定内核传入的属主 `uid`。执行每条 SQE 前，`src/fuse/IoRing.cc` 都会核对这两项归属（其中 `isBlob` 为 3FS 虚拟 blob 控制文件，由 `processBlobUsrbio` 单独校验目录 ACL）：

```cpp
// The ring names the file and the buffer by id, the kernel has checked neither: the ring's
// user must hold the file open for this IO and have registered the buffer itself.
// A blob control file stands for its directory: processBlobUsrbio checks the user's
// opens of it and the directory ACL per record.
auto opened = isBlob || inodes[i]->userOpens.allows(userInfo_.uid, forRead_);
if (!opened || bufs[i]->user() != userInfo_.uid) {
  unauthorizedCount.addSample(1, ioTags);
  XLOGF_EVERY_MS(
      WARN,
      1000,
      "usrbio ring {} of uid {}: unauthorized {} of inode {}, file open for it: {}, buffer of uid {}{}",
      name,
      userInfo_.uid,
      ioType,
      InodeId(args.fileIid),
      opened,
      bufs[i]->user(),
      config.usrbio_enforce_access() ? "" : " (not enforced)");
  if (config.usrbio_enforce_access()) {
    res[i] = -static_cast<ssize_t>(MetaCode::kNoPermission);
    continue;
  }
}
```

只要 `usrbio_enforce_access` 开启（`FuseConfig.h` 默认 `true`），跨用户伪造 `fileIid` 或 `bufId` 会直接返回 `-MetaCode::kNoPermission`。这套隔离边界按 `uid` 划分而非单个进程，同机以同一 `uid` 运行的多个进程仍处于同一信任域内。

**免心跳的进程崩溃回收。** 应用进程注册了数十 GiB 锁页 RDMA 内存后若被 `SIGKILL` 强杀，守护进程既要及时反注册 MR 释放内存，又不能把正在执行的在途 RDMA 写崩。

3FS 复用了 FUSE 自己的文件描述符生命周期：客户端库在首次注册 `Iov` 或 `Ior` 时调用 `rememberIovDir()` 打开 `<mount>/3fs-virt/iovs` 目录并一直持有该目录 fd 直到进程退出。进程终止后，内核自动关闭所有 fd 并向守护进程发送 `FUSE_RELEASEDIR`。

为了防止应用自己 `ls` 该目录触发误清，以及防止迟到的 `RELEASEDIR` 误杀复用同一 PID 的新进程，`src/fuse/virt/IovsNode.cc` 在 `opendir()` 中先把 FUSE 传入的线程 TID 转换成进程组 TGID（`proc_tgid`），再结合 `/proc` 进程启动时间构造 `(tgid, pidStartTime)` 二元组并维护打开计数；在 `releasedir()` 里，只有通过前置守卫 `if (dh.knownIovOwner())` 的已认领句柄才会进入下面的计数递减与清扫分支（隔离 PID 命名空间下未认领的句柄直接跳过，不会落入 `it == end()`），并且等到最后一个目录句柄释放（`lastOpen == true`）才按二元组精确清扫：

```cpp
CoTask<void> IovsNode::opendir(DirHandle &dh) {
  dh.iovDir = true;
  dh.pid = proc_tgid(dh.pid);
  dh.pidStartTime = proc_starttime(dh.pid);
  // if the owner can't be identified (pid from an unmappable pid ns, or gone from /proc
  // already), leave the handle unowned so its release never sweeps iovs of other processes
  if (dh.knownIovOwner()) {
    std::lock_guard lock(d.iovDirOpensMutex);
    ++d.iovDirOpens[{dh.pid, dh.pidStartTime}];
  }
  co_return;
}
```

```cpp
bool lastOpen = false;
{
  std::lock_guard lock(d.iovDirOpensMutex);
  auto it = d.iovDirOpens.find({dh.pid, dh.pidStartTime});
  if (it == d.iovDirOpens.end() || --it->second <= 0) {
    if (it != d.iovDirOpens.end()) {
      d.iovDirOpens.erase(it);
    }
    lastOpen = true;
  }
}
auto &iovs = *d.iovs.iovs;
auto n = lastOpen ? iovs.slots.nextAvail.load() : 0;
for (int i = 0; i < n; ++i) {
  auto iov = iovs.table[i].load();
  if (iov && iov->pid == dh.pid && iov->pidStartTime == dh.pidStartTime) {
    XLOGF(INFO, "unlinking iov {} symlink from dead pid {}", iov->key, dh.pid);
    auto res = d.iovs.rmIov(iov->key.c_str(), meta::UserInfo{iov->user, meta::Gid{iov->user.toUnderType()}});
    if (!res || !*res) {
      continue;
    }
    if ((*res)->isIoRing) {
      d.iors.rmIoRing((*res)->iorIndex);
    } else if (!(*res)->isShared && !(*res)->fdRegistered && ::unlink((*res)->path.c_str()) == 0) {
      XLOGF(INFO, "unlinked shm file {} left by dead pid {}", (*res)->path, dh.pid);
    }
  }
}
```

在途请求的内存安全由引用计数兜底。当 `rmIov()` 和 `rmIoRing()` 把条目从全局表摘除时，每条正在执行的 `IoRingJob` 各自握着 `std::shared_ptr<IoRing> ior`（而 `IoRing` 成员 `shm_` 持有其环共享内存的 `std::shared_ptr<lib::ShmBuf>`），每条数据 I/O 在 `ShmBufForIO`（`src/lib/common/Shm.h`）中也握着数据区自己的 `std::shared_ptr<ShmBuf>`：

```cpp
class ShmBufForIO {
 public:
  ShmBufForIO(std::shared_ptr<ShmBuf> buf, off_t off)
      : buf_(std::move(buf)),
        off_(off) {}
```

直到最后一个在途 RDMA 请求与 `completeSqes()` 完成并释放全部共享指针，`~ShmBuf()` 才会调用 `deregisterForIO()` 反注册 MR 并执行 `munmap`，既不会让远端网卡写到已释放页，也不会让 `completeSqes()` 踩到已卸载的 `Ior` 环。

**面向容器隔离的 `fd-reg` 注册协议。** 传统的 `/dev/shm` 注册要求应用容器与 3FS 守护进程共享同一份 `/dev/shm` 挂载点。较新的 3FS 代码（`src/fuse/IovFdRegister.cc` 与 `src/fuse/IoRingDoorbell.cc`）提供了 `iov_fd_register` 选项（`FuseConfig.h` 中默认 `false`，客户端通过读取 `<mount>/3fs-virt/iovs/features` 探测 `"fd-reg"`）：客户端改用 `memfd_create()` 创建匿名内存，并加 `F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL` 密封（防止客户端事后 `ftruncate` 缩容导致守护进程触发 `SIGBUS`），同时为 `Ior` 创建一条匿名管道作门铃，在 `symlink` 目标中传入 `"fd:<memfd>[,<doorbell>]"`。

守护进程收到后通过 `/proc/<tgid>/task/<tid>/fd/<fd>` 打开对方描述符，校验内存文件系统属于 `TMPFS_MAGIC` 或 `HUGETLBFS_MAGIC`（防止传入普通文件或 FUSE 自身文件引发递归死锁）、门铃属于匿名管道（`PIPEFS_MAGIC`）且属主与注册 `uid` 一致；若守护进程拒绝（例如无法跨 PID namespace 访问 `/proc`），客户端库会自动回退到 `/dev/shm` 路径。这也引出一条部署前提：无论自动崩溃清扫还是 `fd-reg`，都需要应用进程在守护进程的 PID 命名空间内可见；若容器跑在不可映射的隔离 PID 命名空间内，`opendir()` 会主动放弃认领属主以避免误杀，异常退出后的内存回收也就不再自动触发。

## 4. 实测数据与工程取舍

DeepSeek 3FS 论文（第 3.3.1 节与第 5.2 节图 2）在生产环境对比了标准 FUSE 与 USRBIO 的表现。单客户端节点配一张 200 Gbps（约 23.3 GiB/s）RDMA 网卡，测试固定 3 种随机读写块大小（`4 KiB`、`512 KiB`、`2 MiB`）与 3 组并发配置（`BS` 为 Batch Size，即单线程最大在途 I/O 数）：

| 对比维度（单客户端 · 200 Gbps 网卡） | POSIX Sync | POSIX AIO | USRBIO |
| --- | --- | --- | --- |
| 4 KiB 读中位延迟（1 线程, BS=1） | 约 0.35 ms | 约 0.35 ms | 约 0.35 ms |
| 2 MiB 写中位延迟（1 线程, BS=1） | 约 2.7 ms | 约 2.6 ms | 约 1.5 ms |
| 2 MiB 写中位延迟（8 线程, BS=1） | 约 2.9 ms | 约 2.8 ms | 约 1.9 ms |
| 512 KiB 随机读带宽（8 线程, BS=32） | 约 2 GiB/s | 约 7 GiB/s | **约 23 GiB/s** |
| 512 KiB 随机写带宽（8 线程, BS=32） | 约 2 GiB/s | 约 11 GiB/s | **约 18 GiB/s** |
| 2 MiB 随机读带宽（8 线程, BS=32） | 约 14 GiB/s | 约 23 GiB/s | **约 23 GiB/s** |
| 2 MiB 随机写带宽（8 线程, BS=32） | 约 5 GiB/s | 约 23 GiB/s | **约 23 GiB/s** |

表中数字（读数取自论文图 2 柱状图，精确基准值以原文描述为准）直接解释了大块与中小块的分水岭：

- **为什么 2 MiB 下 POSIX AIO 也能打到约 23 GiB/s**：按利特尔法则（`吞吐 = 在途总字节 / 平均单次延迟`），`8 线程 × BS=32` 固定了最多 256 个在途请求。在 `2 MiB` 粒度下，256 个并发请求能铺开 512 MiB 在途字节，打满 23 GiB/s 也只需要约 1.15 万 IOPS，大块把每次内核往返、队列锁与拷贝的固定开销摊薄了。即便如此，USRBIO 在 2 MiB 写路径上因省去多层 CPU 拷贝，仍把中位延迟从约 2.7–2.9 ms 压到约 1.5–1.9 ms。
- **为什么 512 KiB 及更小块必须靠 USRBIO**：块缩小到 `512 KiB`（3FS 默认 chunk 大小，贴近 440 KiB 的 KV Cache 块）时，同样 256 个在途请求的总在途字节降为 128 MiB，只有 `2 MiB` 的四分之一。在 `AsyncFuse::handleRead()` 中，标准 FUSE 路径按单笔请求独立驱动（`std::vector<ssize_t> res(1)`），每 512 KiB 都要承担一次完整的 VFS/`/dev/fuse` 调度往返、`d.bufPool` 中转与 `fuse_copy_do()` 拷贝（若挂载参数未大幅放宽 `max_background`，还会进一步受内核后台配额挤压），单次延迟拉长后按利特尔法则吞吐直接掉到约 7 GiB/s；而 USRBIO 消除了内核与拷贝往返，并把同批多笔请求按节点合并进 Batch RPC，同并发下仍能稳稳打满约 23 GiB/s（超过 POSIX AIO 的 3 倍）。块再降到 4 KiB 时，标准 FUSE 更是直接撞上约 40 万 IOPS（约 1.6 GiB/s）的队列与调度天花板。

在集群规模上，一套 240 台存储节点的生产 3FS（每台配 20 块 30.72 TB PCIe 5.0 SSD 与 2 张 400 Gbps ConnectX-7 RoCE 网卡）日常混跑后训练与评测，平均读带宽 0.96 TiB/s、峰值 4.67 TiB/s，平均写带宽 0.25 TiB/s、峰值 3.23 TiB/s（每 20 分钟约 6 秒的检查点写尖峰）；独立的 100 PiB KV Cache 集群聚合读带宽超过 10 TiB/s。

但 USRBIO 并不适合所有负载，它带来了四项明确的工程代价：

1. **应用侧侵入与生命周期纪律**：业务程序必须链接 `libhf3fs_api_shared`，显式管理 `Iov`/`Ior` 生命周期、在 `close(fd)` 前先调用 `hf3fs_dereg_fd()`，并确保单笔 I/O 不跨越 `Iov` 的 `blockSize` 分段边界。
2. **锁页内存与网卡 MR 资源消耗**：每注册一块 `Iov`，守护进程都会对全部 IB/RoCE 设备调用 `ibv_reg_mr()` 锁住物理页。如果集群里大量短生命周期进程各自申请几 GiB `Iov`，会迅速吃紧主机不可换出内存和网卡 MTT/MPT 表项（网卡内存地址转换与保护表项）。
3. **以单次尾延迟换聚合带宽**：USRBIO 的吞吐优势依赖攒批（`io_depth`、`timeout`、`startJob` 折叠与 `StorageClient` 按节点合并队列）。论文也把“极致单次 I/O 延迟”列为非目标，单线程同步逐条读 4 KiB 时强行攒批反而增加等待。
4. **失去内核页缓存**：USRBIO 绕过 VFS 和 Page Cache，热块重复读不会自动命中本机内核缓存，需要由应用自己在 `Iov` 或业务缓存层管理复用。

落地 3FS 或设计同类用户态文件系统时，数据路径可以直接按访问特征切分：

- **留在标准 FUSE POSIX**：元数据操作、DuckDB/Parquet 顺序分析、Smallpond 临时目录切换，以及块大小在数 MiB 以上、高并发 POSIX AIO 就能打满网卡的通用顺序读写任务，零代码改造即可使用。
- **接入 USRBIO 数据面**：KV Cache 批量随机读写、大模型训练数据加载器，以及在 4 KiB 到 512 KiB 粒度下需要突破 FUSE 几十万 IOPS 墙或压低跨进程拷贝 CPU 占用的带宽敏感服务。优先复用长生命周期的 `Iov` 池与 `Ior` 环，再按目标网卡带宽调整 `io_depth` 与 `blockSize`。

## 参考资料

- [DeepSeek-AI：3FS: A High-Bandwidth Distributed File System for AI Infrastructure（USENIX FAST '27 论文，仓库内 `docs/3fs_paper.pdf`）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/docs/3fs_paper.pdf)
- [Bharath Kumar Reddy Vangoor, Vasily Tarasov, Erez Zadok：To FUSE or not to FUSE: Performance of User-Space File Systems（USENIX FAST '17）](https://www.usenix.org/conference/fast17/technical-sessions/presentation/vangoor)
- [Linux v7.4 `fs/fuse/dev.c`：`fuse_get_unique`、`fuse_request_assign_unique`、`fuse_dev_queue_req`、`flush_bg_queue`、`__fuse_request_send`、`fuse_request_queue_background`、`fuse_copy_do`、`fuse_copy_folio`、`fuse_dev_do_read`、`fuse_dev_do_write` 与 `fuse_dev_ioctl_clone`（第 203–212、286–312、598–611、763–782、900–909、1086–1108、1152–1186、1429–1513、1848–1864、2188–2194 行）](https://github.com/torvalds/linux/blob/v7.4/fs/fuse/dev.c#L297-L312)
- [Linux v7.4 `fs/fuse/file.c`：`fuse_async_req_send`、`fuse_dio_wr_exclusive_lock` 与 `fuse_do_direct_io`（第 793–811、1470–1486、1760–1777 行）](https://github.com/torvalds/linux/blob/v7.4/fs/fuse/file.c#L1760-L1777)
- [Linux v7.4 `fs/fuse/fuse_i.h`、`fs/fuse/dev.h` 与 `fs/fuse/inode.c`：`FUSE_DEFAULT_MAX_PAGES_PER_REQ`、`FUSE_DEFAULT_MAX_BACKGROUND` 与 `fuse_max_pages_limit`（`fuse_i.h` 第 38 行；`dev.h` 第 9 行；`inode.c` 第 38、1331–1356 行）](https://github.com/torvalds/linux/blob/v7.4/fs/fuse/inode.c#L38)
- [Linux v7.4 `fs/fuse/passthrough.c`：`fuse_passthrough_read_iter` 本地 `backing_file` 与 `ext_map` 直通路径（第 32–54 行）](https://github.com/torvalds/linux/blob/v7.4/fs/fuse/passthrough.c#L32-L54)
- [Linux v7.4 `fs/fuse/dev_uring.c`：`fuse_uring_set_up_zero_copy` 与 `fuse_uring_queue_fuse_req`（第 799–842、1803–1835 行）](https://github.com/torvalds/linux/blob/v7.4/fs/fuse/dev_uring.c#L799-L842)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/fuse/FuseOps.cc`、`src/fuse/WritePayload.h`、`src/fuse/AsyncFuse.cc` 与 `src/fuse/InodeIoGate.h`：标准 FUSE 读写回调、缓冲池拷贝、并行直写标记、`InodeIoGate` 共享写锁与 `RcInode::finishWrite`（`FuseOps.cc` 第 265–292 行；`WritePayload.h` 第 40–42 行；`AsyncFuse.cc` 第 361–373、1204–1240、2499–2505、2624–2641 行；`InodeIoGate.h` 第 22–30 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/fuse/FuseOps.cc#L265-L292)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/fuse/FuseConfig.h` 与 `configs/hf3fs_fuse_main.toml`：`clone_fd`、`enable_splice`、`max_buf_size`、`write_pool_threshold`、`usrbio_enforce_access` 与 `iov_fd_register` 默认配置](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/fuse/FuseConfig.h#L78-L195)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/lib/common/Shm.h`、`src/lib/common/Shm.cc` 与 `src/common/net/ib/IBDevice.cc`：共享内存分段注册 `ibv_reg_mr`、`ShmBuf::memh` 等待 baton、`ShmBufForIO` 引用持有与跨块边界校验（`Shm.cc` 第 13、121–146、161–167 行；`Shm.h` 第 99–121 行；`IBDevice.cc` 第 789–808 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/lib/common/Shm.cc#L121-L146)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/lib/api/FuseIo.cc`：`hf3fs_iovcreate_general`、`hf3fs_reg_fd`、`hf3fs_dereg_fd`、`hf3fs_prep_io`、`hf3fs_submit_ios` 与 `hf3fs_wait_for_ios`（第 437–444、1142–1205、1261–1273、1322–1330、1365–1455 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/lib/api/FuseIo.cc#L1261-L1330)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/fuse/IoRing.h`、`src/fuse/IoRingQueue.cc`、`src/fuse/IoRing.cc` 与 `src/fuse/FuseClients.cc`：共享环布局、批处理认领与折叠、权限校验及 watcher 调度（`IoRing.h` 第 222–233 行；`IoRingQueue.cc` 第 52–199 行；`IoRing.cc` 第 85–96、153–175、380–394 行；`FuseClients.cc` 第 512–592 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/fuse/IoRingQueue.cc#L132-L199)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/fuse/PioV.cc`、`src/client/storage/StorageClientImpl.cc`、`src/storage/aio/BatchReadJob.cc` 与 `src/storage/service/StorageOperator.cc`：本地分块寻址、按节点聚合及服务端单边 RDMA WRITE/READ 批量传输（`PioV.cc` 第 49–66、145–190 行；`StorageClientImpl.cc` 第 519–524、868–874 行；`BatchReadJob.cc` 第 416–421 行；`StorageOperator.cc` 第 1529–1539 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/client/storage/StorageClientImpl.cc#L868-L874)
- [DeepSeek 3FS（提交 `e23f2af4`）`src/fuse/virt/IovsNode.cc`、`src/fuse/IovTable.cc`、`src/fuse/IovFdRegister.cc` 与 `src/fuse/IoRingDoorbell.cc`：`3fs-virt/iovs` 符号链接注册、`FUSE_RELEASEDIR` 按 `(pid, pidStartTime)` 回收与 `fd-reg` 协议（`IovsNode.cc` 第 264–312 行；`IovTable.cc` 第 278–280 行；`IovFdRegister.cc` 第 42–92 行）](https://github.com/deepseek-ai/3FS/blob/e23f2af4a0c39a4270888737a5e59a5d/src/fuse/virt/IovsNode.cc#L264-L312)
