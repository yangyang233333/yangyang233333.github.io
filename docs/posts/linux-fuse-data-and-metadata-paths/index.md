---
title: "从源码看 Linux 7.4 FUSE 的数据面与元数据面"
date: 2026-12-27
tags: ["FUSE", "Linux 内核", "文件系统", "I/O", "源码阅读"]
description: "用 9 组实验追踪 Linux 7.4 FUSE 的元数据和读写请求，解释为什么读命中缓存仍会查询属性，只写打开也可能触发读取。"
---

在 Linux 7.4 的 FUSE 上，读同一页可能只查属性，只写一个字节却可能先读整页。

## 1. 一次文件访问的两条链路

挂载点下只有一个文件 `sample`，大小正好是 4 KiB。应用先连续调用两次 `stat()` 查文件大小，再用 `open()` 打开文件，接着两次调用 `pread()`，每次从偏移 0 读取 4 KiB。两次读取都成功了，守护进程却只收到一条 `READ`。

FUSE（Filesystem in Userspace）让用户态守护进程处理文件系统请求。Linux 的虚拟文件系统（VFS）先把操作交给内核中的 FUSE 驱动。**元数据面**负责把名字解析到文件对象，检查属性，建立打开状态。**数据面**负责在指定偏移读写字节。两者在 `open()` 处衔接，后续读写还可能再次查询或更新属性。

![应用查找 sample 得到节点 42，打开后取得句柄 7，首次读取返回 4096 字节](lookup-read.png)

图 1 展示普通缓存读中的首次查询、打开和首次读取，省略了建连时的 `INIT` 和根目录的属性检查。

跟踪这次访问要区分四个编号。应用用文件描述符 `fd` 调用 `pread()`。`nodeid=42` 标识这次挂载里的文件节点。`fh=7` 是守护进程在 `OPEN` 回复里给出的句柄。内核用图中省略的 `unique` 匹配请求和回复。对同一 `fh` 发两次 `READ`，两次的 `unique` 会不同。

源码以 2026 年 12 月 27 日最新的上游正式版 `v7.4` 为准（`87b69755cfd3`）。实测环境是 QEMU 中的 Ubuntu mainline `7.4.0-070400-generic`，页大小 4 KiB。测试程序直接读写 `/dev/fuse`，协商的 FUSE 协议版本为 `7.47`。每组实验都重新挂载，文件内容只保存在守护进程的内存里。

## 2. 元数据面

### 2.1 文件名与节点

第一次 `stat()` 时，VFS 需要知道根目录里的 `sample` 指向谁。inode 是内核里的文件对象，保存着文件大小、权限等属性。目录项（dentry）把父目录和文件名关联到 inode。目录项缓存未命中时，VFS 调用目录的 `lookup` 方法，进入 `fs/fuse/dir.c` 的 `fuse_lookup()`。

```c
err = fuse_lookup_name(dir->i_sb, get_node_id(dir), &entry->d_name,
		       &outarg, &inode);
```

`fuse_lookup_name()` 把父目录编号和文件名交给 `fuse_lookup_init()`。看请求头里的 `nodeid` 和输入参数里的 `name` 就能还原这次查找。

```c
args->opcode = FUSE_LOOKUP;
args->nodeid = nodeid;
args->in_numargs = 3;
fuse_set_zero_arg0(args);
args->in_args[1].size = name->len;
args->in_args[1].value = name->name;
args->in_args[2].size = 1;
args->in_args[2].value = "";
```

发出去的是父目录编号 `1` 和以零结尾的 `sample`。如果路径是 `a/sample`，且两级都需要查找，第二次 `LOOKUP` 用的父编号就是第一次查到的 `a` 的编号。

同一个文件里的 `fuse_lookup_name()` 在收到回复后检查节点和属性，再把结果交给 `fuse_iget()`。

```c
fuse_lookup_init(&args, nodeid, name, outarg);
err = fuse_simple_request(fm, &args);
/* Zero nodeid is same as -ENOENT, but with valid timeout */
if (err || !outarg->nodeid)
	goto out_put_forget;
```

```c
*inode = fuse_iget(sb, outarg->nodeid, outarg->generation,
		   &outarg->attr, ATTR_TIMEOUT(outarg),
		   attr_version, evict_ctr);
```

本次回复给出子节点 `42`，同时带回大小、权限等属性。`fuse_iget()` 查找或建立 inode，`fuse_lookup()` 再用 `d_splice_alias()` 把它和目录项关联起来。因此第一次 `stat()` 已经拿到了文件大小，可以省掉一次针对节点 42 的 `GETATTR`。

### 2.2 目录项与属性的有效期

第二次 `stat()` 会发什么请求，取决于两次调用的间隔，以及 `LOOKUP` 回复给出的两段有效期。`include/uapi/linux/fuse.h` 的 `struct fuse_entry_out` 把它们分开存放。

```c
uint64_t	entry_valid;	/* Cache timeout for the name */
uint64_t	attr_valid;	/* Cache timeout for the attributes */
uint32_t	entry_valid_nsec;
uint32_t	attr_valid_nsec;
struct fuse_attr attr;
```

| 模式 | 名字 / 属性有效期 | 第二次 `stat()` 触发的请求 |
| --- | --- | --- |
| `cached` | 60 秒 / 60 秒 | 立即重查，无请求 |
| `attr-expired` | 60 秒 / 1 秒 | 等 1.25 秒，`GETATTR(42)` |
| `name-expired` | 1 秒 / 60 秒 | 等 1.25 秒，`LOOKUP(1, "sample")` |

`dir.c` 的 `fuse_dentry_revalidate()` 用内核时钟节拍 `jiffies` 检查目录项是否过期。若目录项关联着 inode，过期或遇到要求重新校验的标志时，内核就需要重查名字。

```c
else if (time_before64(fuse_dentry_time(entry), get_jiffies_64()) ||
	 (flags & (LOOKUP_EXCL | LOOKUP_REVAL | LOOKUP_RENAME_TARGET))) {
```

```c
fuse_lookup_init(&args, get_node_id(dir), name, &outarg);
ret = fuse_simple_request(fm, &args);
```

同名文件可能已经换了。若返回的节点不同，内核会让旧目录项失效。若节点、代次和类型等检查都通过，这次回复也会刷新属性，所以表中第三行没有再发 `GETATTR`。

名字仍然有效时，`fuse_getattr()` 进入 `fuse_update_get_attr()`。对普通属性查询，是否要问守护进程，取决于失效标记和属性有效期。

```c
else if (request_mask & inval_mask & ~cache_mask)
	sync = true;
else
	sync = time_before64(fi->i_time, get_jiffies_64());
```

`request_mask` 表示这次要查的字段，`inval_mask` 记录内核已标为失效的字段，`cache_mask` 选出由内核自己维护的字段。前两个集合相交，再排除第三个集合，只要还剩一个字段就要更新。否则再检查截止时间 `fi->i_time`。

这里的 `cache_mask` 来自 `inode.c` 的 `fuse_get_cache_mask()`。表中三组都没开写回缓存，返回值为 0。启用写回缓存的普通文件则由内核维护修改时间、状态变更时间和大小。

```c
if (!fc->writeback_cache || !S_ISREG(inode->i_mode))
	return 0;

return STATX_MTIME | STATX_CTIME | STATX_SIZE;
```

拿 `attr-expired` 组来说，`fs/stat.c` 的 `vfs_fstatat()` 请求 `STATX_BASIC_STATS`。第一次查名时没有并发逐出，`inode.c` 的 `fuse_change_attributes_common()` 清除了 `inval_mask` 中的这些位，同时记下属性到期时间。

```c
if (!evict_ctr || fi->attr_version || evict_ctr == fuse_get_evict_ctr(fc))
	set_mask_bits(&fi->inval_mask, STATX_BASIC_STATS, 0);

fi->attr_version = atomic64_inc_return(&fc->attr_version);
fi->i_time = attr_valid;
```

所以两次查询之间即使没有字段被主动标记为失效，等 1.25 秒也足以让时间检查触发更新。对这里的基本属性，`sync` 为真时走 `fuse_do_getattr()`，为假时直接从 inode 取值。

```c
	} else {
		err = fuse_do_getattr(idmap, inode, stat, file);
	}
} else if (stat) {
	generic_fillattr(idmap, request_mask, inode, stat);
```

调大 `entry_valid` 只会延长名字映射的有效期，属性过期时仍会触发 `GETATTR`。带强制同步标志的 `statx()` 以及查询创建时间的情况还有各自的分支。

### 2.3 打开句柄

已有文件走普通打开路径时，VFS 调用 `fs/fuse/file.c` 的 `fuse_open()`。`fuse_do_open()` 调用 `fuse_file_open()`，把得到的 `struct fuse_file` 挂到 `file->private_data` 上。

```c
struct fuse_file *ff = fuse_file_open(fm, nodeid, file->f_flags, isdir);

if (!IS_ERR(ff))
	file->private_data = ff;
```

在 `fuse_file_open()` 中，普通文件选择 `FUSE_OPEN`。本例的守护进程支持这个操作。成功后内核同时保存句柄和 I/O 标志。

```c
err = fuse_send_open(fm, nodeid, open_flags, opcode, outargp);
if (!err) {
	ff->fh = outargp->fh;
	ff->open_flags = outargp->open_flags;
```

接下来的 `READ` 不再携带文件名。`file.c` 的 `fuse_read_args_fill()` 用 `ff`、偏移和长度构造请求。

```c
ia->read.in.fh = ff->fh;
ia->read.in.offset = pos;
ia->read.in.size = count;
ia->read.in.flags = file->f_flags;
args->opcode = opcode;
args->nodeid = ff->nodeid;
```

读实验一直复用同一个 `fd`。重新打开文件时，若守护进程没有给出 `FOPEN_KEEP_CACHE`，`fuse_open()` 会尝试使普通文件的页缓存失效。

```c
if (!err) {
	if (is_truncate)
		truncate_pagecache(inode, 0);
	else if (!(ff->open_flags & FOPEN_KEEP_CACHE) && !IS_DAX(inode))
		invalidate_inode_pages2(inode->i_mapping);
}
```

### 2.4 删除后的旧句柄

在 `unlink` 组，程序打开文件后先删除 `sample`，再用原路径调用 `stat()`。这次查询报 `ENOENT`，但对旧 `fd` 的 `pread()` 仍然读到了 4096 字节。

`dir.c` 的 `fuse_unlink()` 用父目录和名字发起删除。成功后，`fuse_entry_unlinked()` 会更新链接数并使目录项缓存失效。

```c
args.opcode = FUSE_UNLINK;
args.nodeid = get_node_id(dir);
args.in_numargs = 2;
fuse_set_zero_arg0(&args);
args.in_args[1].size = entry->d_name.len + 1;
args.in_args[1].value = entry->d_name.name;
err = fuse_simple_request(fm, &args);
if (!err) {
	fuse_dir_changed(dir);
	fuse_entry_unlinked(entry);
```

实验程序从目录中移除 `sample`，保留已打开的文件内容。随后的 `LOOKUP` 查不到名字，`READ` 仍带着节点 42 和句柄 7，守护进程可以继续为它提供数据。

关闭句柄和回收 inode 的时间也可以不同。`file.c` 的 `fuse_file_release()` 为这次打开准备 `RELEASE`。`inode.c` 的 `fuse_evict_inode()` 则在逐出 inode 时归还累计的查找引用。

```c
int opcode = isdir ? FUSE_RELEASEDIR : FUSE_RELEASE;

fuse_prepare_release(fi, ff, open_flags, opcode, false);
```

```c
if (fi->nlookup) {
	fuse_chan_queue_forget(fc->chan, fi->forget, fi->nodeid,
			       fi->nlookup);
	fi->forget = NULL;
}
```

`RELEASE` 对应打开状态，`FORGET` 对应查找计数 `nlookup`。内核可能继续缓存 inode，也可能还有在途读写引用着打开句柄。实现守护进程时，不能在收到 `UNLINK` 的那一刻就把二者一起释放。

## 3. 数据面的读路径

### 3.1 读请求的分流

应用的 `pread()` 经 `vfs_read()` 和 `new_sync_read()` 调用文件的 `read_iter`。`fs/fuse/file.c` 的 `fuse_file_operations` 把读写入口分别接到 `fuse_file_read_iter()` 和 `fuse_file_write_iter()`。

```c
.read_iter	= fuse_file_read_iter,
.write_iter	= fuse_file_write_iter,
```

对于这里的普通文件，`fuse_file_read_iter()` 先看打开时保存的标志。

```c
/* FOPEN_DIRECT_IO overrides FOPEN_PASSTHROUGH */
if (ff->open_flags & FOPEN_DIRECT_IO)
	return fuse_direct_read_iter(iocb, to);
else if (fuse_is_passthrough(ff))
	return fuse_passthrough_read_iter(iocb, to);
else
	return fuse_cache_read_iter(iocb, to);
```

设置 `FOPEN_DIRECT_IO` 时，读请求绕过 FUSE 页缓存，仍由守护进程提供字节。普通文件透传则沿 `passthrough.c` 的 `fuse_passthrough_read_iter()` 转给内核中的后端文件。本文的实验没有启用透传、DAX 或 FUSE 的 io_uring 传输。

```c
if (!backing_file)
	return fuse_ext_map_read_iter(iocb, iter);

return backing_file_read_iter(backing_file, iter, iocb, iocb->ki_flags, &ctx);
```

应用自己传的 `O_DIRECT` 是另一处开关。即使上面选中了 `fuse_cache_read_iter()`，后面的 `generic_file_read_iter()` 也会检查 `IOCB_DIRECT`。实验程序没有传 `O_DIRECT`。

### 3.2 页缓存和属性检查

连续读取同一页，守护进程在第二次 `pread()` 期间收到了哪些请求？

| 模式 | 条件 | 第二次读 |
| --- | --- | --- |
| `cached` | 立即重读 | 无请求 |
| `auto` | 自动校验，属性过期，大小和修改时间未变 | 仅 `GETATTR` |
| `direct` | 打开回复带 `FOPEN_DIRECT_IO` | `READ`，4096 字节 |

第二行的 `GETATTR` 来自 `file.c` 的 `fuse_cache_read_iter()`。调用通用读函数前，它先检查是否启用了 `FUSE_AUTO_INVAL_DATA`，或者这次读取会不会越过内核记录的文件末尾。

```c
if (fc->auto_inval_data ||
    (iocb->ki_pos + iov_iter_count(to) > i_size_read(inode))) {
	int err;
	err = fuse_update_attributes(inode, iocb->ki_filp, STATX_SIZE);
	if (err)
		return err;
}

return generic_file_read_iter(iocb, to);
```

满足任一条件，内核就检查 `STATX_SIZE`。这一步复用第 2 节的属性有效期判断。`auto` 组把属性有效期设为 1 秒，在两次读之间等 1.25 秒。第二次读触发 `GETATTR`，还带上了 `fh=7`。路径上的 `stat()` 没有这个句柄，差别就在 `dir.c` 的 `fuse_do_getattr()`。

```c
if (file && S_ISREG(inode->i_mode)) {
	struct fuse_file *ff = file->private_data;

	inarg.getattr_flags |= FUSE_GETATTR_FH;
	inarg.fh = ff->fh;
}
args.opcode = FUSE_GETATTR;
args.nodeid = get_node_id(inode);
```

属性刷新也能影响页缓存。在这组没有开启写回缓存的实验中，文件大小没变，`inode.c` 的 `fuse_change_attributes_i()` 会比较新旧修改时间。

```c
	if (!timespec64_equal(&old_mtime, &new_mtime))
		inval = true;
}

if (inval && !FUSE_IS_EXTMAP_DAX(inode))
	invalidate_inode_pages2(inode->i_mapping);
```

这次修改时间也没变，缓存页得以保留。于是内核查过属性就能返回数据。判断这次读是否向守护进程取了数据，要查对应范围的 `READ`。

### 3.3 页缓存未命中与直接读

`generic_file_read_iter()` 的普通缓存读进入 `mm/filemap.c` 的 `filemap_read()`。内核用 folio 管理一页或多页缓存。`filemap_get_pages()` 先找已有的 folio，找不到就准备预读，随后调用 `page_cache_sync_ra()`。

```c
filemap_get_read_batch(mapping, index, last_index - 1, fbatch);
if (!folio_batch_count(fbatch)) {
	DEFINE_READAHEAD(ractl, filp, &filp->f_ra, mapping, index);
```

预读仍没拿到页时，内核可以通过 `read_folio` 补读。`file.c` 里 `fuse_file_aops` 把这两条路径分别交给 FUSE。

```c
.read_folio	= fuse_read_folio,
.readahead	= fuse_readahead,
.writepages	= fuse_writepages,
```

**在 `cached` 组，首次读取走了预读路径。** 用 ftrace 跟踪函数调用，`read_pages()` 调用了 `fuse_readahead()`，随后进入 `fuse_send_readpages()`。文件只有一页，走预读路径也只请求了 4096 字节。

`fuse_readahead()` 把预读范围交给内核的 iomap 框架。最后一批还没发出的数据由它自己提交。

```c
iomap_readahead(fuse_iomap_next, &ctx, NULL);
if (data.ia)
	fuse_send_readpages(data.ia, data.file, data.nr_bytes,
			    fc->async_read);
```

预读和按需补读共用 `fuse_iomap_read_folio_range_async()` 这个回调。`ctx->rac` 指向预读上下文时，内核可以合并多个范围。按需补读从 `fuse_read_folio()` 经 `iomap_read_folio()` 进入回调，没有这个上下文，走同步分支。

```c
if (ctx->rac) {
	ret = fuse_handle_readahead(folio, ctx->rac, data, pos, len);
} else {
	/*
	 *  for non-readahead read requests, do reads synchronously
	 *  since it's not guaranteed that the server can handle
	 *  out-of-order reads
	 */
	ret = fuse_do_readfolio(file, folio, off, len);
	if (!ret)
		iomap_finish_folio_read(folio, off, len, ret);
}
```

`fuse_do_readfolio()` 发送 `FUSE_READ`，内核把回复数据填入指定的缓存 folio。

```c
fuse_read_args_fill(&ia, file, pos, len, FUSE_READ);
res = fuse_simple_request(fm, &ia.ap.args);
if (res < 0)
	return res;
```

数据就绪后，`filemap_read()` 用 `copy_folio_to_iter()` 把应用要的范围复制到用户缓冲区。第二次读若该范围仍然有效，取这段数据就不必再发 `READ`。顺序读还可能触发对后续范围的预读。

`direct` 组绕过了这层缓存。同步读经 `fuse_direct_read_iter()` 和 `__fuse_direct_read()` 进入 `fuse_do_direct_io()`。它在循环里按本次能处理的长度准备用户页，再选读或写。

```c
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

`fuse_send_read()` 仍用 `FUSE_READ` 组装请求。本例两次都读到了 4 KiB，守护进程收到了两次 `READ`。更大的 I/O 还受单次字节数和页数限制，一次系统调用可以拆成多条请求。

## 4. 数据面的写路径

### 4.1 写穿与写回

用 `O_WRONLY` 打开同一个 4 KiB 文件，缓存里还没有它的内容。现在从偏移 1 开始，把一个字节改成 `Z`，然后调用 `fsync()`。再换成整页覆盖做对照。

| 模式 | `pwrite()` 返回前的数据请求 | 这次 `fsync()` 期间的请求 |
| --- | --- | --- |
| `through`，写穿 1 字节 | `WRITE` 1 字节 | `FSYNC` |
| `back`，写回 1 字节 | `READ` 4096 字节 | `WRITE` 4096 字节、`SETATTR`、`FSYNC` |
| `full`，写回整页 | 无 | `WRITE` 4096 字节、`SETATTR`、`FSYNC` |

三个用例写入前都出现过一次扩展属性查询 `GETXATTR`。表和图省去了这条共同的请求。表中写回发生在 `fsync()` 期间，后台写回也可能更早启动。

![只写打开后局部覆盖，内核先读取 4096 字节，写入返回后再由 fsync 触发写回、更新属性和同步](writeback.png)

图 2 中，`pwrite()` 返回 1 时，守护进程只提供了旧数据，还没收到那个新字节。

写回缓存由连接初始化时的 `FUSE_INIT` 协商。`fs/fuse/inode.c` 的 `process_init_reply()` 记录了守护进程接受的选项。

```c
if (flags & FUSE_WRITEBACK_CACHE)
	fc->writeback_cache = 1;
```

普通缓存写从 `file.c` 的 `fuse_file_write_iter()` 进入 `fuse_cache_write_iter()`。这里还要检查写入是否需要清理特殊权限位。在本例的普通文件上，开启写回缓存后 `writeback` 为真。

```c
if (fc->writeback_cache) {
	/* Update size (EOF optimization) and mode (SUID clearing) */
	err = fuse_update_attributes(mapping->host, file,
				     STATX_SIZE | STATX_MODE);
	if (err)
		return err;

	if (!fc->handle_killpriv_v2 ||
	    !setattr_should_drop_suidgid(idmap, file_inode(file)))
		writeback = true;
}
```

跳过应用直接 I/O 的分支后，两种写法分别落到 `iomap_file_buffered_write()` 和 `fuse_perform_write()`。

```c
} else if (writeback) {
	loff_t old_size = i_size_read(inode);

	if (iocb->ki_pos > old_size)
		truncate_pagecache_range(inode, old_size, iocb->ki_pos - 1);

	/*
	 * Use iomap so that we can do granular uptodate reads
	 * and granular dirty tracking for large folios.
	 */
	written = iomap_file_buffered_write(iocb, from,
					    fuse_iomap_next,
					    &fuse_iomap_write_ops,
					    file);
} else {
	written = fuse_perform_write(iocb, from);
}
```

写穿路径里，`fuse_perform_write()` 用 `fuse_fill_write_pages()` 收集应用写入的字节，再交给 `fuse_send_write_pages()` 同步发送。后者调用 `fuse_simple_request()` 等待回复，并检查返回的字节数。

```c
err = fuse_simple_request(fm, &ap->args);
if (!err && ia->write.out.size > count)
	err = -EIO;
```

回到 `fuse_perform_write()`，推进偏移用的是守护进程确认的字节数。

```c
err = fuse_send_write_pages(&ia, iocb, inode,
			    pos, count);
if (!err) {
	size_t num_written = ia.write.out.size;

	res += num_written;
	pos += num_written;
```

本例发出的是偏移 1、长度 1 的 `WRITE`。守护进程自己修改对应字节，内核无需先把剩下的 4095 字节读回来。

### 4.2 局部覆盖前的读取

写回路径要在页缓存里保留没被覆盖的旧内容。决定要不要读旧数据的是 `fs/iomap/buffered-io.c` 的 `__iomap_write_begin()`。如果写入覆盖了整个待读范围，就可以跳过读取。

```c
if (!(iter->flags & IOMAP_UNSHARE) && pos <= folio_pos(folio) &&
    pos + len >= folio_next_pos(folio))
	return 0;
```

```c
if (!(iter->flags & IOMAP_UNSHARE) && from <= poff &&
    to >= poff + plen)
	continue;
```

`full` 覆盖整个 folio，在函数开头就能返回。`back` 只覆盖区间 `[1, 2)`，两个条件都不成立。文件中有原来的 4096 字节，页缓存里却一个字节也没有。剩下的 4095 字节需要保留，不能补零，iomap 只好调用文件系统提供的读取方法。

```c
if (write_ops && write_ops->read_folio_range)
	status = write_ops->read_folio_range(iter,
			folio, block_start, plen);
```

这个方法在 `file.c` 里注册为 `fuse_iomap_read_folio_range()`，最终又回到了读路径里的 `fuse_do_readfolio()`。

```c
size_t off = offset_in_folio(folio, pos);

return fuse_do_readfolio(file, folio, off, len);
```

应用仍然只有写权限。内核要保留其余字节，守护进程就得处理只写句柄上的 `READ`。如果后端把句柄原样映射成一个只能写的本地文件描述符，直接拿它做 `pread()` 就会失败。

复制完成后，`__iomap_write_end()` 标记这段缓存已经有效、需要写回，并把 folio 标脏。

```c
iomap_set_range_uptodate(folio, offset_in_folio(folio, pos), len);
iomap_set_range_dirty(folio, offset_in_folio(folio, pos), copied);
filemap_dirty_folio(inode->i_mapping, folio);
return true;
```

### 4.3 写回与同步

内核写回脏页时，`file.c` 的 `fuse_writepages()` 交给 `iomap_writepages()` 收集范围。`fuse_writepage_args_setup()` 复用普通写的组包函数，另外加上 `FUSE_WRITE_CACHE`。

```c
fuse_write_args_fill(&wpa->ia, ff, folio_pos(folio) + offset, 0);
wpa->ia.write.in.write_flags |= FUSE_WRITE_CACHE;
```

`fuse_send_writepage()` 根据文件大小裁剪长度，再通过 `fuse_simple_background()` 提交。实验里 `back` 和 `full` 的 `WRITE` 都带着 `FUSE_WRITE_CACHE`，偏移为 0，长度为 4096。

```c
args->in_args[1].size = inarg->size;
args->force = true;
args->nocreds = true;

err = fuse_simple_background(fm, args, GFP_ATOMIC);
```

`fsync()` 调用 `fuse_fsync()` 时，先前发出的写请求可能还在路上。这里要等它们完成，才能向守护进程请求同步。

```c
err = file_write_and_wait_range(file, start, end);
if (err)
	goto out;

fuse_sync_writes(inode);
```

```c
err = file_check_and_advance_wb_err(file);
if (err)
	goto out;

err = sync_inode_metadata(inode, 1);
if (err)
	goto out;

if (fc->no_fsync)
	goto out;

err = fuse_fsync_common(file, start, end, datasync, FUSE_FSYNC);
if (err == -ENOSYS) {
	fc->no_fsync = 1;
	err = 0;
}
```

先等数据写回，检查写回错误，再同步 inode 元数据。实验中的 `SETATTR` 就出现在这里。`fuse_write_inode()` 调用 `dir.c` 的 `fuse_flush_times()`，把修改时间和状态变更时间交给守护进程。

```c
inarg.valid = FATTR_MTIME;
inarg.mtime = inode_get_mtime_sec(inode);
inarg.mtimensec = inode_get_mtime_nsec(inode);
if (fm->fc->minor >= 23) {
	inarg.valid |= FATTR_CTIME;
	inarg.ctime = inode_get_ctime_sec(inode);
	inarg.ctimensec = inode_get_ctime_nsec(inode);
}
```

最后才轮到 `FUSE_FSYNC`。如果守护进程返回 `-ENOSYS`，内核会记住它不支持这个操作，后续可以跳过该请求。

因此，评估持久性时还要看守护进程如何实现同步。实验程序在 `FSYNC` 时逐字节检查内存中的内容，能验证改动和其余字节都正确，无法证明数据断电后仍在。

## 5. 两条链路共用的请求通道

### 5.1 请求队列与回复匹配

查文件名、读数据、写数据都可以走同一条 `/dev/fuse` 通道。以 `back` 组为保留旧数据而发起的 `READ` 为例，这条请求的编号是 `12`。

`fuse_do_readfolio()` 用 `struct fuse_args` 描述请求，调用 `fuse_simple_request()`。`fs/fuse/req.c` 的 `__fuse_simple_request()` 填好调用者身份后，把参数交给 `fuse_chan_send()`。

```c
return fuse_chan_send(fc->chan, args);
```

`fs/fuse/dev.c` 的 `fuse_chan_send()` 把操作码、节点编号等写进请求头。`__fuse_request_send()` 调用 `fuse_send_one()`，随后等待回复。

```c
set_bit(FR_SYNC_WAKEUP, &req->flags);
fuse_send_one(fiq, req);

request_wait_answer(req);
```

`fuse_send_one()` 通过 `fiq->ops->send_req` 调用通道注册的发送方法。传统设备的 `fuse_dev_queue_req()` 在锁内分配请求编号，挂到 `pending` 队尾，再唤醒等待读设备的线程。

```c
spin_lock(&fiq->lock);
if (fiq->connected) {
	fuse_request_assign_unique_locked(fiq, req);
	list_add_tail(&req->list, &fiq->pending);
	fuse_dev_wake_and_unlock(fiq, sync);
```

守护进程读 `/dev/fuse` 时，`fuse_dev_do_read()` 取出请求，复制请求头和输入参数。对需要回复的普通请求，内核按 `unique` 把它移入该设备的 `processing` 哈希表。

```c
hash = fuse_req_hash(req->in.h.unique);
list_move_tail(&req->list, &fpq->processing[hash]);
__fuse_get_request(req);
set_bit(FR_SENT, &req->flags);
trace_fuse_request_sent(req);
```

本例中，守护进程向 `/dev/fuse` 写回编号为 `12` 的回复，里面有 4096 字节旧数据。`fuse_dev_do_write()` 找到原请求，复制返回参数，再交给 `fuse_request_end()` 完成。

```c
spin_lock(&fpq->lock);
req = NULL;
if (fpq->connected)
	req = fuse_request_find(fpq, oh.unique & ~FUSE_INT_REQ_BIT);
```

`fuse_request_end()` 唤醒同步等待者。对于设了完成回调的请求，内核还会调用 `args->end`。第 4 节的后台写回就用这种方式通知完成。

```c
} else {
	/* Wake up waiter sleeping in request_wait_answer() */
	wake_up(&req->waitq);
}

if (test_bit(FR_ASYNC, &req->flags))
	req->args->end(req->args, req->out.h.error);
```

因此，应用读文件时，守护进程先**读设备取请求**，再**写设备交回文件内容**。处理 `WRITE` 时，文件内容跟着请求走，回复只需要带回确认的长度或错误。

### 5.2 跟踪点与消息长度

在 `fs/fuse/fuse_trace.h` 里，`fuse_request_send`、`fuse_request_sent` 和 `fuse_request_end` 分别记录发送、交付和完成。对本例成功的设备请求，`send` 在分配编号后、加入 `pending` 之前触发，`sent` 在上面那段移入哈希表的代码中触发，`end` 在内核处理完成时触发。

在同一条连接的生命周期内，用 `connection` 和 `unique` 就能把三条记录配起来。重新挂载后，`unique=12` 可能再次出现。下面是 `back` 组的两条请求，长度单位为字节。

| 操作 | `unique` | `send` 请求长度 | `end` 回复长度 |
| --- | --- | --- | --- |
| `READ` | 12 | 80 | 4112 |
| `WRITE` | 14 | 4176 | 24 |

容易误读的是第一行的 80。`dev.c` 的 `fuse_send_one()` 只把请求头和输入参数算进发送长度。

```c
req->in.h.len = sizeof(struct fuse_in_header) +
	fuse_len_args(req->args->in_numargs,
		      (struct fuse_arg *) req->args->in_args);
fiq->ops->send_req(fiq, req);
```

在这组没有扩展字段的请求里，`READ` 发出 40 字节请求头和 40 字节读参数，返回 16 字节回复头加 4096 字节数据。`WRITE` 则发出 40 字节请求头、40 字节写参数和 4096 字节数据，返回 16 字节回复头和 8 字节的 `fuse_write_out`。

定位延迟时，可以先看 `send` 到 `sent` 这段，里面包含等待守护进程取请求和复制输入的时间。`sent` 到 `end` 还包含守护进程调度、后端处理和交回结果的开销。只凭这两个时间差，没法单独算出后端设备耗时。

## 6. 实验复现

文末的 `probe.c` 同时实现了测试应用和一个只支持单文件的内存文件系统。用带 `/dev/fuse`、C 编译器和 Linux 用户态头文件的测试虚拟机，在虚拟机内以 root 运行。程序为自己建立独立的挂载命名空间，挂载到新建的临时目录，退出时卸载。要复现实验中的协议版本，使用 Linux 7.4 的 UAPI 头文件。

```bash
cc -O2 -Wall -Wextra -o probe probe.c
for mode in cached attr-expired name-expired direct auto unlink through back full
do
    ./probe "$mode" || exit 1
done
```

应用打印操作名，守护进程打印 `unique`、`node` 和操作码。先对比 `attr-expired` 和 `name-expired` 的第二次 `stat`，看请求头指向文件还是父目录。再对比 `back` 和 `full` 中 `pwrite returned` 前的记录，找出整页覆盖省掉的那次 `READ`。

如果虚拟机已挂载 tracefs 且支持 FUSE 跟踪点，可以在单独的跟踪实例里再跑一次 `back`。命令退出时删除这个实例，不改全局跟踪设置。

```bash
(
    set -e
    t=/sys/kernel/tracing/instances/fuse-demo-$$
    mkdir "$t"
    trap 'rmdir "$t"' EXIT
    for event in fuse_request_send fuse_request_sent fuse_request_end
    do
        echo 1 > "$t/events/fuse/$event/enable"
    done
    ./probe back
    echo 0 > "$t/tracing_on"
    cat "$t/trace"
)
```

在输出中找到 `FUSE_READ` 对应的 `req` 编号，再按这个编号和连接号查找 `fuse_request_end`。这次读了多少字节，要从成功回复的长度里减去 16 字节回复头。

## 参考资料

- [本文实验程序 probe.c，含全部 9 组用例](https://yangyang233333.github.io/posts/linux-fuse-data-and-metadata-paths/probe.c)
- [Ubuntu mainline 7.4 的 amd64 测试内核](https://kernel.ubuntu.com/mainline/v7.4/amd64/)
- [Linux v7.4 上游源码，提交 87b69755cfd3](https://github.com/torvalds/linux/commit/87b69755cfd30f028f8f8822a7f1ea88036f7d88)

| Linux v7.4 文件 | 相关实现 | 源码行号 |
| --- | --- | --- |
| include/uapi/linux/fuse.h | 协议、目录项、读写参数和消息头 | [293-299](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/include/uapi/linux/fuse.h#L293-L299)、[735-744](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/include/uapi/linux/fuse.h#L735-L744)、[850-896](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/include/uapi/linux/fuse.h#L850-L896)、[1078-1094](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/include/uapi/linux/fuse.h#L1078-L1094) |
| fs/fuse/dir.c | 查找、目录项校验和原子打开 | [364-461](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L364-L461)、[562-661](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L562-L661)、[957-983](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L957-L983) |
| fs/fuse/dir.c | 删除、属性查询和时间戳更新 | [1205-1250](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L1205-L1250)、[1511-1616](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L1511-L1616)、[2110-2153](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L2110-L2153)、[2416-2456](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dir.c#L2416-L2456) |
| fs/stat.c | 普通路径属性查询的字段集合 | [374-388](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/stat.c#L374-L388) |
| fs/fuse/inode.c | 查找引用、缓存失效和初始化协商 | [141-177](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/inode.c#L141-L177)、[227-252](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/inode.c#L227-L252)、[321-425](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/inode.c#L321-L425)、[526-595](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/inode.c#L526-L595)、[1377-1435](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/inode.c#L1377-L1435) |
| fs/fuse/file.c | 打开、缓存保留和句柄释放 | [105-201](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L105-L201)、[254-306](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L254-L306)、[361-402](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L361-L402) |
| fs/read_write.c | 同步读的 VFS 入口 | [463-479](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/read_write.c#L463-L479)、[534-555](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/read_write.c#L534-L555)、[733-752](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/read_write.c#L733-L752) |
| fs/fuse/file.c | 读参数、按需读和预读 | [609-628](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L609-L628)、[880-926](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L880-L926)、[1002-1063](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1002-L1063)、[1098-1184](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1098-L1184) |
| mm/filemap.c | 缓存查找、数据复制和直接读判断 | [2715-2774](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/mm/filemap.c#L2715-L2774)、[2816-2906](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/mm/filemap.c#L2816-L2906)、[3004-3045](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/mm/filemap.c#L3004-L3045) |
| fs/fuse/file.c | 直接 I/O、读写分流与操作表 | [1710-1777](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1710-L1777)、[1814-1924](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1814-L1924)、[3193-3239](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L3193-L3239) |
| fs/fuse/passthrough.c | 后端文件与区间映射 | [32-54](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/passthrough.c#L32-L54) |
| fs/fuse/file.c | 写请求、写穿与写回选择 | [1186-1207](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1186-L1207)、[1267-1299](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1267-L1299)、[1393-1450](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1393-L1450)、[1532-1600](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1532-L1600) |
| fs/iomap/buffered-io.c | 局部覆盖和脏页标记 | [875-949](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/iomap/buffered-io.c#L875-L949)、[1121-1143](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/iomap/buffered-io.c#L1121-L1143)、[1235-1251](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/iomap/buffered-io.c#L1235-L1251) |
| fs/fuse/file.c | 同步、写回和元数据提交 | [528-606](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L528-L606)、[1987-2024](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L1987-L2024)、[2105-2117](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L2105-L2117)、[2162-2185](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L2162-L2185)、[2331-2375](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/file.c#L2331-L2375) |
| fs/fuse/req.c | 同步与后台请求 | [52-77](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/req.c#L52-L77) |
| fs/fuse/dev.c | 请求编号、排队和完成 | [276-318](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L276-L318)、[579-585](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L579-L585)、[644-679](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L644-L679)、[763-782](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L763-L782)、[817-864](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L817-L864) |
| fs/fuse/dev.c | 设备读写与回复匹配 | [1425-1538](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L1425-L1538)、[1722-1759](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L1722-L1759)、[1769-1866](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/dev.c#L1769-L1866) |
| fs/fuse/fuse_trace.h | 三个请求跟踪点 | [80-147](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/fs/fuse/fuse_trace.h#L80-L147) |
| Documentation/filesystems/fuse/fuse-io.rst | 缓存、直接 I/O 和局部写 | [7-45](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/Documentation/filesystems/fuse/fuse-io.rst#L7-L45) |
| Documentation/filesystems/fuse/fuse-caches.rst | 属性与目录项缓存 | [33-79](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/Documentation/filesystems/fuse/fuse-caches.rst#L33-L79)、[136-179](https://github.com/torvalds/linux/blob/87b69755cfd30f028f8f8822a7f1ea88036f7d88/Documentation/filesystems/fuse/fuse-caches.rst#L136-L179) |

内核源码节选遵循各源文件标注的 GPL-2.0 许可，UAPI 头文件适用原文件所列许可及例外。
