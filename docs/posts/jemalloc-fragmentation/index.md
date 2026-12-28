---
title: "jemalloc 源码解析：从 129 字节的分配到内存碎片控制"
date: 2026-12-28
tags: ["jemalloc", "内存管理", "Linux", "源码阅读"]
description: "跟踪 malloc(129) 与 free 的源码，用两组存活对象数量相同的实验，解释 jemalloc 的活跃页为何能相差 128 倍。"
---

从一次 129 字节的请求看 jemalloc 如何划分内存、分配和回收对象、控制碎片。

## 1. 内存的划分层次

分配 16,384 个对象，每个 129 字节。释放其中的 16,256 个，只留下 128 个。留下的对象挤在同一块内存里时，jemalloc 统计的活跃内存是 20 KiB。把它们分散到 128 块里，每块只留一个，活跃内存就变成了 2.5 MiB。两次都清理了空闲页，差距仍有 128 倍。

这两个数字可以从 `malloc(129)` 一步步算出来。源码和实验用的是 **jemalloc 5.4.0**，提交 `7a34f18502e7`。环境为 Linux x86-64，页大小 4 KiB，分配粒度参数 quantum 为 16 B。以下讨论普通分配，使用默认的经典页分配器 PAC，不涉及特殊对齐、采样提升、自定义 extent hooks 或大页分配器 HPA。

### 1.1 Size class 与请求大小

如果只能把一块 129 B 的空闲内存交给下一个恰好申请 129 B 的调用者，空闲块就很难复用。jemalloc 把相邻的请求归到同一档，叫作 **size class**。申请 129 B 和 160 B 得到的是同一种槽，申请 161 B 就要换一档。

这些档位不是简单地向上取到 2 的幂。`src/sc.c` 的 `reg_size_compute` 用一个基数加上若干个步长生成档位：

```c
reg_size_compute(int lg_base, int lg_delta, int ndelta) {
	return (ZU(1) << lg_base) + (ZU(ndelta) << lg_delta);
}
```

最小几档是 8、16、32、48、64 B。接下来以 64 B 为基数、16 B 为步长，得到 80、96、112、128 B。常规分组里，基数每翻一倍，步长也翻一倍，每组 4 档。下一组基数是 128 B、步长是 32 B，依次得到 160、192、224、256 B。

对 `malloc(129)`，向上取整后的可用大小 `usize` 是 160 B。从 0 开始数，档位索引 `ind` 就是 9。jemalloc 把一整块内存（slab）切成等大的槽（region），把同一规格的 slab 交给对应的 bin 管理。下表用 jemalloc 的查询接口 `mallctl` 读取了部分规格。

| bin 索引 | 请求范围（B） | 每槽（B） | 每块 slab | 槽数 |
| ---: | ---: | ---: | ---: | ---: |
| 8 | 113～128 | 128 | 4 KiB | 32 |
| 9 | 129～160 | 160 | 20 KiB | 128 |
| 10 | 161～192 | 192 | 12 KiB | 64 |
| 11 | 193～224 | 224 | 28 KiB | 128 |
| 12 | 225～256 | 256 | 4 KiB | 16 |
| 35 | 12,289～14,336 | 14,336 | 28 KiB | 2 |

### 1.2 Arena、bin 与 slab

如果整个进程只有一个 bin 9，不同线程同时来取 160 B 的槽，就得争同一把锁。jemalloc 把共享的分配状态分到多个独立管理的内存池（arena）中。每个 arena 有自己的一组 bin，同一档还可以分成多个分片，各有自己的锁和 slab。

线程本地缓存 tcache 里也有个叫 bin 的东西。区分它们，看存的是什么就行：线程的 `cache_bin_t` 存可交给应用的对象指针，arena 的 `bin_t` 管理当前 slab `slabcur` 和其他还有空槽的 slab 组成的堆 `slabs_nonfull`。线程取到一个缓存指针时，用不着再找一遍 slab。

为什么 160 B 用 5 页，反而比 192 B 用的页多？一页 4,096 B 能放 25 个 160 B 的槽，尾部剩 96 B。把多页连起来切，槽可以跨页。`src/sc.c` 的 `slab_size` 从一页开始，逐页增加候选长度，直到槽能把整块内存恰好填满：

```c
while (!perfect) {
	perfect_slab_size = try_slab_size;
	size_t perfect_nregs = try_nregs;
	try_slab_size += page;
	try_nregs = try_slab_size / reg_size;
	if (perfect_slab_size == perfect_nregs * reg_size) {
		perfect = true;
	}
}
```

按这套默认算法，slab 大小就是页大小和槽大小的最小公倍数。`5 × 4,096 = 128 × 160`，而 `3 × 4,096 = 64 × 192`。`src/bin_info.c` 的 `bin_infos_init` 把计算结果写进各档共享的规格表：

```c
bin_info->reg_size = ((size_t)1U << sc->lg_base)
    + ((size_t)sc->ndelta << sc->lg_delta);
bin_info->slab_size = (sc->pgs << LG_PAGE);
bin_info->nregs = (uint32_t)(bin_info->slab_size
    / bin_info->reg_size);
bin_info->n_shards = bin_shard_sizes[i];
```

这样消除了 slab 尾部的浪费，代价是**只剩一个 160 B 的槽没还，整块 20 KiB 的 slab 也不能交回页分配器**。开头的 128 个对象，集中放恰好装满一块，分散放却能让 128 块都无法回收。

### 1.3 Extent 与大小对象的边界

**Extent 是一段按页管理的连续虚拟地址，slab 是 extent 的一种用法。** 虚拟地址连续不要求物理页连续。jemalloc 用 `edata_t` 记录这段地址的基址、长度、归属 arena 和用途等信息。用作 slab 时，它还要记录分片、空槽数 `nfree` 和槽位图。大对象则独占一段 extent，不再与其他对象分槽。

`src/sc.c` 的 `size_class` 用严格小于号判断一个档位是否需要建 bin：

```c
if (size < (ZU(1) << (lg_page + lg_ngroup))) {
	sc->bin = true;
	sc->pgs = slab_size(lg_page, lg_base, lg_delta, ndelta);
} else {
	sc->bin = false;
	sc->pgs = 0;
}
```

这里 `lg_page = 12`，`lg_ngroup = 2`，阈值是 16 KiB。小对象共有 36 档，最后一档是 14 KiB。申请 14,337 B 就超出了最后一档，`nallocx(14337, 0)` 实测返回 16,384。`nallocx` 只计算分配规格，不分配对象。

5.4.0 默认开启 `disable_large_size_classes`，大对象按页向上取整。申请 65,536 B 正好占 16 页，只多申请 1 B，可用大小就变成了 69,632 B，也就是 17 页。这里算的是对象的可用空间，还没计入对齐布局可能用的额外页。

![129 字节请求先查线程缓存和 bin，64 KiB 请求直接走大对象分支，两条路径需要新页时都调用 pa_alloc](paths.png)

图 1 中左侧的请求在 tcache 或 bin 找到空槽就能返回。右侧的 64 KiB 请求超过了本次构建的 32 KiB 线程缓存上限。

## 2. 一次内存分配

### 2.1 线程缓存命中

`src/jemalloc.c` 的 `je_malloc` 把请求交给 `imalloc_fastpath`，并把 `malloc_default` 作为回退入口。对已经初始化、没有触发线程事件的 129 B 请求，`jemalloc_internal_inlines_c.h` 里的 `imalloc_fastpath` 先算出 `ind` 和 `usize`。当大小在运行时才知道，`sz.h` 的 `sz_size2index_usize_fastpath` 用两次查表完成转换：

```c
*ind = sz_size2index_lookup_impl(size);
*usize = sz_index2size_lookup_impl(*ind);
```

拿到索引 9 后，`imalloc_fastpath` 找到当前线程的 `tcache->bins[9]`，尝试从中取出一个指针：

```c
ret = cache_bin_alloc_easy(bin, &tcache_success);
if (tcache_success) {
	fastpath_success_finish(tsd, allocated_after, bin, ret);
	return ret;
}
ret = cache_bin_alloc(bin, &tcache_success);
if (tcache_success) {
	fastpath_success_finish(tsd, allocated_after, bin, ret);
	return ret;
}
```

为什么看起来取了两遍？tcache 把可用指针当作栈管理，还要追踪一段时间内缓存数量的最低值。`cache_bin_alloc_easy` 只处理不用更新低水位的情况。第一次失败时，栈里可能还有对象，第二次 `cache_bin_alloc` 允许更新低水位。`cache_bin.h` 的 `cache_bin_alloc_impl` 在这个分支里才真正提交新的栈顶：

```c
if (likely(low_bits != bin->low_bits_empty)) {
	bin->stack_head = new_head;
	bin->low_bits_low_water = (cache_bin_sz_t)(uintptr_t)new_head;
	*success = true;
	return ret;
}
```

这里返回的 `ret` 是原栈顶指针，`new_head` 是原栈顶加一。两次尝试都没拿到对象，才回退到通用路径。命中时没有拿 arena 的 bin 锁，也没有改 slab 的位图。

### 2.2 缓存未命中与批量补充

回退到通用路径后，`malloc_dispatch_inlines.h` 的 `malloc_dispatch_malloc` 分别处理小对象和可缓存的大对象：

```c
	if (likely(tcache != NULL)) {
		if (likely(slab)) {
			assert(sz_can_use_slab(size));
			return tcache_alloc_small(tsdn_tsd(tsdn), arena, tcache,
			    size, ind, zero, slow_path);
		} else if (likely(tcache_can_cache_large(tcache, ind))) {
			return tcache_alloc_large(tsdn_tsd(tsdn), arena, tcache,
			    size, ind, zero, slow_path);
		}
		/* (size > tcache_max) case falls through. */
	}

	return arena_malloc_hard(tsdn, arena, size, ind, zero, slab);
}
```

**是否走 slab 和能否进 tcache 是两个问题。** 16 KiB 已经是大对象，却仍可能命中 `tcache_alloc_large` 的缓存。64 KiB 超过上限，落到 `arena_malloc_hard`。129 B 则走 `tcache_alloc_small`，确认缓存为空、该档没有禁用后，`src/tcache.c` 的 `tcache_alloc_small_hard` 向 arena 要一批槽：

```c
cache_bin_sz_t filled = arena_ptr_array_fill_small(tsdn, arena, binind,
    &ptrs, /* nfill_min */ nfill_min, /* nfill_max */ nfill_max,
    cache_bin->tstats);
cache_bin_finish_fill(cache_bin, &ptrs, filled);
```

`cache_bin_finish_fill` 把这批指针纳入缓存，随后 `cache_bin_alloc` 取出一个交给调用者。一次 `malloc` 能让 arena 一口气划出很多槽。

这批槽从哪里来？`src/arena.c` 的 `arena_ptr_array_fill_small` 选中 arena 的 bin 分片，加锁后先用 `slabcur`。假设还没取到任何槽，当前 slab 有 128 个空槽，而本轮补充下限和上限都是 100。下面的判断会让它取 100 个，留下 28 个：

```c
unsigned cnt = edata_nfree_get(slabcur);
if (cnt + filled > nfill_max) {
	cnt = nfill_min - filled;
}

bin_slab_reg_alloc_batch(
    slabcur, bin_info, cnt, &arr->ptr[filled]);
made_progress = true;
filled += cnt;
```

如果剩余空槽能在上限内一次取完，jemalloc 就把它们取完。当前 slab 不够，再从 `slabs_nonfull` 取出一块作为新的 `slabcur`。都没有可用空间时，先放开 bin 锁，向页分配器申请新 slab，再拿锁重试。放锁期间，其他线程可能已经还回了一批槽。

### 2.3 从位图到指针

关掉线程缓存后，单个槽的分配更容易看清。`src/bin.c` 的 `bin_slab_reg_alloc` 用 `bitmap_sfu` 找到一个空槽并把它标为已用，然后直接计算对象地址：

```c
regind = bitmap_sfu(slab_data->bitmap, &bin_info->bitmap_info);
ret = (void *)((byte_t *)edata_addr_get(slab)
    + (uintptr_t)(bin_info->reg_size * regind));
edata_nfree_dec(slab);
return ret;
```

假设槽号为 37，返回地址就是 slab 起点加 `37 × 160 = 5,920` 字节。无须遍历前面 37 个对象。批量补充走同文件的 `bin_slab_reg_alloc_batch`，它一次返回多个地址，最后把 `nfree` 减去本批的 `cnt`。两条路径都在槽离开 bin 时记账。

### 2.4 页分配器的两个入口

新建 slab 时，`src/arena.c` 的 `arena_slab_alloc` 把规格表里的整块大小传给 `pa_alloc`，并把 `slab` 设为真：

```c
edata_t *slab = pa_alloc(tsdn, &arena->pa_shard, bin_info->slab_size,
    /* alignment */ PAGE, /* slab */ true, /* szind */ binind,
    /* zero */ false, guarded, &deferred_work_generated);
```

而 `malloc(65536)` 已经超过这次的 tcache 上限。它经 `arena_malloc_hard`、`large_malloc` 和 `large_palloc` 到达 `arena_extent_alloc_large`。还是同一个 `pa_alloc`，但 `slab` 是假：

```c
edata_t *edata = pa_alloc(tsdn, &arena->pa_shard, esize, alignment,
    /* slab */ false, szind, zero_override, guarded,
    &deferred_work_generated);
```

这里的 `esize = usize + sz_large_pad`。启用 cache-oblivious 布局时，jemalloc 多留一页，让大对象的起始地址在页内错开。所以大对象可用大小也不一定等于整段 extent 的长度。

在本文的配置下，`pa_alloc` 调用 PAC。`src/pac.c` 的 `pac_alloc_real` 先尝试复用 dirty extent，有可能存在 muzzy 页时再试 muzzy：

```c
if (edata == NULL) {
	edata = ecache_alloc(tsdn, pac, ehooks, &pac->ecache_dirty,
	    NULL, size, alignment, zero, guarded);
}

if (edata == NULL && pac_may_have_muzzy(pac)) {
	edata = ecache_alloc(tsdn, pac, ehooks, &pac->ecache_muzzy,
	    NULL, size, alignment, zero, guarded);
}
```

两者都不合适，再尝试复用保留的地址空间或扩展映射。dirty 是还没清理的空闲页，muzzy 是已经告知内核可以回收、但物理页可能还在的空闲页。**新建一块 slab 并不意味着要调用一次 `mmap`。**

## 3. 一次内存释放

### 3.1 从指针找回规格

应用调用 `free(ptr)` 时没有传入 129。jemalloc 也用不着恢复这个数字，只要查出指针对应的分配类型和规格。

分配页时，`src/pa.c` 的 `pa_alloc` 已经把元数据登记到地址映射表 emap。对于 5 页的 slab，首尾页之外还要登记中间页。刚才第 37 号槽的起点就在第二页。

```c
pa_nactive_add(shard, size >> LG_PAGE);
emap_remap(tsdn, shard->emap, edata, szind, slab);
edata_szind_set(edata, szind);
edata_slab_set(edata, slab);
if (slab && (size > 2 * PAGE)) {
	emap_register_interior(tsdn, shard->emap, edata, szind);
}
```

释放时，`je_free_impl` 先尝试 `free_fastpath(ptr, 0, false)`。没有大小提示，便通过 `emap_alloc_ctx_try_lookup_fast` 用地址查基数树。`emap.h` 里这两行给出了快速路径需要的结果：

```c
alloc_ctx->szind = metadata.szind;
alloc_ctx->slab = metadata.slab;
```

查询没命中快速查找缓存、对象不属于 slab，或者需要处理线程事件，都会转到通用路径。普通小对象命中且缓存没满时，`cache_bin.h` 的 `cache_bin_dalloc_easy` 只需把指针压回当前线程的栈：

```c
bin->stack_head--;
*bin->stack_head = ptr;
```

此时应用已经不能再用这个指针，但 slab 的 `nfree` 没有增加。线程下次申请 160 B，可能直接拿走它，整个过程不必让 arena 参与。

### 3.2 从线程缓存归还到 bin

缓存满时，`tcache_inlines.h` 的 `tcache_dalloc_small` 先算出要保留多少个指针，批量归还一部分，再重试入栈：

```c
*nretain = tcache_ncached_retain_after_overflow(*nretain, max);
unsigned remain =
    (unsigned)tcache_ncached_flush_remain(*nretain, max);
tcache_bin_flush_small(tsd, tcache, bin, binind, remain);
bool ret = cache_bin_dalloc_easy(bin, ptr);
assert(ret);
```

线程也可以通过 `thread.tcache.flush` 主动清空自己的缓存。假设线程 A 分配、线程 B 释放，指针可能先进入 B 的 tcache。B 清空缓存时，不能把所有指针都交给 B 当前使用的 arena。

`src/arena.c` 的 `arena_ptr_array_flush_impl` 批量查出 `edata`。小对象分支按原先的 arena 和 bin 分片给同档的指针分组，分别持锁处理。选锁的依据来自对象本身：

```c
unsigned cur_arena_ind = edata_arena_ind_get(cur_edata);
arena_t *cur_arena = arena_get(tsdn, cur_arena_ind, false);

unsigned cur_binshard = edata_binshard_get(cur_edata);
bin_t *cur_bin = arena_get_bin(cur_arena, binind, cur_binshard);
```

`bin_inlines.h` 的 `bin_dalloc_locked_step` 根据地址相对 slab 起点的偏移算出槽号，先还槽，再判断整块能否归还：

```c
bitmap_unset(slab_data->bitmap, &bin_info->bitmap_info, regind);
edata_nfree_inc(slab);

if (config_stats) {
	info->ndalloc++;
}

unsigned nfree = edata_nfree_get(slab);
if (nfree == bin_info->nregs) {
	bin_dalloc_locked_handle_newly_empty(
	    tsdn, is_auto, slab, bin);
	return true;
} else if (nfree == 1 && slab != bin->slabcur) {
	bin_dalloc_locked_handle_newly_nonempty(
	    tsdn, is_auto, slab, bin);
}
return false;
```

从满到空出第一个槽时，若它不是当前 slab，就有机会重新加入可分配集合。只有 `nfree == nregs`，返回值才是 `true`。批量释放会先收集这些空 slab，解开 bin 锁后再逐块调用 `arena_slab_dalloc`。禁用 tcache 时，`arena_dalloc_bin` 对单个指针也做同样的判断。

### 3.3 空 slab 和大对象的归还

空 slab 经 `arena_slab_dalloc`，不走缓存的 64 KiB 大对象经 `large_dalloc_finish_impl`，最终都到 `src/pa.c` 的 `pa_dalloc`。大对象不用等其他槽归还。这里按整段 extent 的页数减少活跃页计数，本文走 `else` 分支：

```c
pa_nactive_sub(shard, edata_size_get(edata) >> LG_PAGE);
if (edata_pai_get(edata) == EXTENT_PAI_HPA) {
	hpa_dalloc(tsdn, &shard->hpa, edata, deferred_work_generated);
} else {
	pac_dalloc(tsdn, &shard->pac, edata, deferred_work_generated);
}
```

普通、未固定的 extent 在这套配置下进入 PAC 的 dirty 缓存。到这一步，别的规格才有可能重新使用这段页。内核什么时候收回物理页，还要看清理策略。

### 3.4 一次申请的三次读数

先清空线程缓存，把当前线程绑定到一个新 arena，只调用一次 `malloc(129)`，再 `free`，最后执行 `thread.tcache.flush`。为了看清空闲页的去向，实验先禁用 dirty 页的自动清理。每次读统计前都写入 `epoch` 刷新快照。

| 操作后 | bin 9 已划出槽数 | slab 数 | 活跃页 | dirty 页 |
| --- | ---: | ---: | ---: | ---: |
| `malloc(129)` | 100 | 1 | 5 | 0 |
| `free(ptr)` | 100 | 1 | 5 | 0 |
| `thread.tcache.flush` | 0 | 0 | 0 | 5 |

第一行的 100 是 `curregs`。这个 bin 每块有 128 个槽，默认缓存容量按两倍槽数计算，受 200 的上限约束。初始化时，`tcache_ncached_target.h` 的 `tcache_ncached_target_max` 用右移一位算出这一档的初始补充目标：

```c
JEMALLOC_ALWAYS_INLINE cache_bin_sz_t
tcache_ncached_target_min(cache_bin_sz_t ncached_max) {
	assert(ncached_max > 0);
	return (ncached_max < 2) ? ncached_max : 2;
}

JEMALLOC_ALWAYS_INLINE cache_bin_sz_t
tcache_ncached_target_max(cache_bin_sz_t ncached_max) {
	cache_bin_sz_t min = tcache_ncached_target_min(ncached_max);
	cache_bin_sz_t max = (cache_bin_sz_t)(ncached_max >> 1);
	return max < min ? min : max;
}
```

下限是 2，`200 / 2 = 100`，因此函数返回 100。`src/tcache.c` 的 `tcache_init` 用这个返回值初始化小对象的 `bin_nfill`：

```c
cache_bin_sz_t target =
    tcache_ncached_target_max(ncached_max);
tcache_slow->bin_nfill[i] = target;
tcache_slow->bin_nretain[i] = target;
```

首次补充时，`tcache_alloc_small_hard` 读出这个目标作为本批下限，再用同一个函数计算上限，两者恰好都是 100：

```c
cache_bin_sz_t ncached_max = cache_bin_ncached_max_get(cache_bin);
cache_bin_sz_t nfill = tcache_slow->bin_nfill[binind];
assert(nfill > 0 && nfill <= ncached_max);
/* Let the arena finish draining a slab beyond the adaptive minimum. */
cache_bin_sz_t nfill_min = nfill;
cache_bin_sz_t nfill_max = tcache_ncached_target_max(ncached_max);
```

于是应用拿到 1 个，线程缓存留下 99 个。后续目标会随使用情况调整。`src/arena.c` 的 `arena_ptr_array_fill_small` 按整批数量记账：

```c
if (config_stats && !alloc_and_retry) {
	bin->stats.nmalloc += filled;
	bin->stats.nrequests += merge_stats.nrequests;
	bin->stats.curregs += filled;
	bin->stats.nfills++;
}
```

`free` 以后，100 个都在缓存里，bin 看到的数字不变。直到 flush，原本留在 slab 里的 28 个空槽加上归还的 100 个，才凑齐 128 个。**`curregs` 统计的是 bin 划出去还没收回的槽，不能把它当成应用的存活对象数。**

## 4. 内存碎片与控制策略

### 4.1 槽内的取整损失

申请 129 B，占用 160 B，差额 31 B 是这个对象的内部碎片。这里有两个常用分母：相对请求多分配了 `31 / 129 ≈ 24.0%`，而浪费占整个槽的 `31 / 160 ≈ 19.4%`。

常规分组中，最吃亏的位置就在基数刚往上跨一字节时。基数为 B，下一档是 `1.25 × B`，差额占槽大小的比例接近 `0.25 / 1.25 = 20%`。这说的是常规分组的取整损失，不包括最小几档、特殊对齐和空槽，更不是进程总碎片率的上限。

如果一个高频结构体能从 129 B 缩到 128 B，省的是每个槽 32 B。反过来，从 159 B 缩到 130 B，仍然要占一个 160 B 的槽。优化之前，先拿实际请求大小跑一遍 `nallocx`。

### 4.2 存活对象的分布

现在去掉线程缓存的影响。两组实验各用一个新建的 arena，分配和释放都指定 `MALLOCX_TCACHE_NONE`。连续申请 16,384 个 129 B 的对象，逐个写入。程序检查每组 128 个地址是否从页边界开始、相邻槽是否相差 160 B，再按两种方式保留对象。

![每行代表一块 slab，四个对象集中在一行能释放三块，分散到四行则一块也不能释放](layout.png)

图 2 把实验缩小为每块 4 个槽。左侧保留第一块的全部对象，右侧每块只保留第一个。实际实验是 128 块，每块 128 个槽。

| 保留方式 | `curregs` | `curslabs` | `pactive` | `pdirty` |
| --- | ---: | ---: | ---: | ---: |
| 释放前，两组相同 | 16,384 | 128 | 640 | 0 |
| 集中保留 | 128 | 1 | 5 | 635 |
| 集中，执行 purge 后 | 128 | 1 | 5 | 0 |
| 分散保留 | 128 | 128 | 640 | 0 |
| 分散，执行 purge 后 | 128 | 128 | 640 | 0 |

`curregs` 和 `curslabs` 是 bin 9 的已划出槽数和 slab 数，`pactive` 和 `pdirty` 是整个实验 arena 的活跃页和 dirty 页数。两组保留的有效载荷都是 `128 × 129 = 16,512 B`，连取整损失也完全一样，都是 `128 × 31 = 3,968 B`。

集中组刚好占满一块 slab，其余 127 块都能还回去。分散组每块都有一个存活对象，`128 × 5 = 640` 页全部活跃。两组相差的 `635 × 4,096 = 2,600,960 B`，正好等于分散组 `16,256 × 160` 字节的空槽。**相差 128 倍的是活跃页数，不能据此推断进程的常驻内存（RSS）也相差 128 倍。**

这些空槽还能用吗？在分散组上继续分配 128 个 160 B 的对象，活跃页仍是 640。保留这批对象，再申请 128 个 161 B 的对象，活跃页增至 646。多出来的 1 B 让请求转入 bin 10，每块能放 64 个对象，刚好需要两块、每块 3 页。

### 4.3 部分空闲 slab 的复用顺序

如果每次都优先开新 slab，老 slab 里的空洞只会越积越多。jemalloc 先消费已有的空槽。满 slab 重新出现空槽时，`src/bin.c` 的 `bin_lower_slab` 还会比较它和当前 slab 的优先级：

```c
if (bin->slabcur != NULL && edata_snad_comp(bin->slabcur, slab) > 0) {
	/* Switch slabcur. */
	if (edata_nfree_get(bin->slabcur) > 0) {
		bin_slabs_nonfull_insert(bin, bin->slabcur);
	} else {
		bin_slabs_full_insert(is_auto, bin, bin->slabcur);
	}
	bin->slabcur = slab;
	if (config_stats) {
		bin->stats.reslabs++;
	}
} else {
	bin_slabs_nonfull_insert(bin, slab);
}
```

`edata_snad_comp` 先比序号，再比地址，倾向于让较老、同序号下地址较低的 slab 先被填充。这里没有比较两块 slab 各自还剩几个空槽。jemalloc 可以选择下一个对象放在哪儿，却不能擅自搬动还被 C 程序引用的对象。

例如一个请求同时创建临时解析对象和少数长期缓存项。如果两者恰好落在同一档，临时对象释放后，缓存项就可能分散在许多 slab 里。可以对照测试把同寿命对象集中创建，或把短命对象放进按批销毁的内存池。单纯增加 arena 反而可能让空槽分散到更多互不共享的 bin。

### 4.4 空闲 extent 的拆分和合并

假设 PAC 里有两段各 8 页的空闲 extent，中间隔着一段仍在使用的内存。总共空了 16 页，也满足不了一笔需要连续 12 页的请求。这是页级的外部碎片。

找到一段足够大的 extent 后，jemalloc 可以切出需要的部分，把前后余段放回缓存。反过来，相邻且状态、映射条件兼容的空闲 extent 可以合并。dirty 缓存采用延迟合并，避免刚合并又为下一次同尺寸请求拆开；muzzy 和 retained 缓存则更积极地合并。

还有一层保护：尽量不要为小请求切碎大块。`src/extent.c` 选择 dirty 缓存候选时传入 `lg_extent_max_active_fit`。`src/eset.c` 的 `eset_first_fit` 从够大的尺寸桶往上找，遇到下面的条件就停止：

```c
if ((sz_pind2sz(i) >> lg_max_fit) > size) {
	break;
}
```

默认值是 6，右移 6 位相当于整除 64。以 20 KiB 的页请求为例，2 MiB 的候选桶右移后是 32 KiB，超过 20 KiB，这轮搜索就不再往上找。这里比较的是 **extent 候选桶的规格**，不是把应用的 129 B 乘上 64。限制过严也有代价，明明有一大块空闲空间，分配器却可能需要扩展映射。

### 4.5 空闲页的清理

`dirty_decay_ms` 控制积累的 dirty 页多快被清理。正值对应一段时间内逐步清理，0 表示立即清理，-1 禁用自动清理。它不为每次 `free` 单独设置倒计时。

`src/pac.c` 的 `pac_decay_stashed` 先判断要不要尝试延迟清理：

```c
bool try_muzzy = !fully_decay
    && pac_decay_ms_get(pac, extent_state_muzzy) != 0;
```

只有允许这个分支且延迟清理成功，dirty extent 才会进入 muzzy。默认 `muzzy_decay_ms` 为 0，可以跳过这一步。根据平台和映射策略，后续可能解除映射，也可能释放物理页但保留虚拟地址空间供以后复用。`stats.retained` 统计保留的虚拟地址空间，不能把它加到 RSS 上。

把前面的实验改成 `dirty_decay_ms:0` 重跑，集中组刚释放完时 `pdirty` 就从原来的 635 变为 0。分散组仍然有 640 个活跃页。**缩短 decay 只能改变空闲页的去向，不能把半空的 slab 变成空 slab。**

## 5. 实验复现与排查

### 5.1 复现命令

把文末的 `probe.c` 放在 jemalloc 5.4.0 源码根目录，使用 Git 检出的源码、Autoconf、Make 和 C 编译器。静态链接刚编译出的库，避免误用系统里的其他版本。

```bash
./autogen.sh --disable-shared
make -j6 build_lib_static
cc -O2 -fno-builtin -Iinclude probe.c lib/libjemalloc.a -pthread -lm -o probe
MALLOC_CONF=dirty_decay_ms:-1,muzzy_decay_ms:0,background_thread:false ./probe
MALLOC_CONF=dirty_decay_ms:0,muzzy_decay_ms:0,background_thread:false ./probe
```

程序先打印版本和每个 bin 的尺寸，再输出 `tcache`、`packed`、`sparse` 三组结果。跨平台复现时先核对页大小、槽大小和槽数。程序会拒绝不符合实验布局的运行，不能直接假定每 128 次分配就换一块 slab。

### 5.2 线上统计的读法

排查 `free` 之后内存不降，可以在同一负载阶段采集两次快照。先看应用还持有多少对象，再看这些对象散在多少 slab 里，最后看已经空出来的页。

- **取整损失**：对照请求大小的直方图与 `nallocx`。`stats.allocated` 按分配器的大小记账，不能代替应用请求字节数。
- **空槽分布**：对同一个 arena、同一个 bin，非空时用 `curregs / (curslabs × nregs)` 估算槽位占用率。分散组只有 `1 / 128`。启用 tcache 后，缓存里的槽也算在分子里；刷新 `epoch` 不会替工作线程清缓存。
- **页回收**：如果 `stats.allocated` 已降而 `stats.active` 仍高，先找低占用率的 bin，并核对大对象的页开销。如果 `pactive` 已降而 `pdirty` 仍高，再比较不同 decay 配置下的 RSS、缺页次数和尾延迟。`stats.resident` 是分配器对驻留字节数的上界估计，进程 RSS 还包含其他映射。

最有辨识度的对照是再分配一批同规格对象。如果它们填进原有空槽，活跃页不再增长，说明这些空间能复用。此时更值得查的是哪些长寿命对象分散在各块 slab 中，而不是再执行一次 purge。

## 参考资料

- [实验程序 probe.c：分配规格、线程缓存与两种存活布局](https://yangyang233333.github.io/posts/jemalloc-fragmentation/probe.c)
- [jemalloc 5.4.0 源码与许可](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/COPYING)；[版本手册：大小类与分配器配置](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/doc/jemalloc.xml.in#L1696-L1708)、[内存统计口径](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/doc/jemalloc.xml.in#L2732-L2844)。
- 规格与分片：[sc.c：大小类、页数及分组](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/sc.c#L17-L206)、[bin_info.c：槽与 slab](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/bin_info.c#L9-L23)、[bin.c：分片选择](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/bin.c#L319-L333)。
- 线程缓存：[jemalloc.c：malloc 入口](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/jemalloc.c#L773-L814)、[tcache.c：补充与归还](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/tcache.c#L422-L494)、[目标与容量](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/tcache.c#L656-L738)。
- 槽分配：[arena.c：建 slab、批量与单次分配](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/arena.c#L715-L943)、[bin.c：位图与地址](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/bin.c#L73-L135)、[非满 slab 的选择](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/bin.c#L211-L316)。
- 地址与释放：[pa.c：地址登记](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/pa.c#L125-L156)、[arena.c：按归属分组回收](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/arena.c#L946-L1137)、[空 slab 归还](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/arena.c#L447-L453)、[pa.c：活跃页扣减](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/pa.c#L220-L238)。
- [5.4.0 头文件目录](https://github.com/jemalloc/jemalloc/tree/7a34f18502e7b222724097cdcd499b437d189acc/include/jemalloc) 下的 `internal` 子目录，分配与释放入口：`jemalloc_internal_inlines_c.h:287–368,467–579`、`sz.h:300–314,355–373`、`malloc_dispatch_inlines.h:19–36`、`emap.h:317–338`。
- 同目录的缓存和槽管理：`cache_bin.h:382–442,484–499`、`tcache_inlines.h:103–169,209–224`、`tcache.h:54–57`、`tcache_ncached_target.h:6–17`、`bin_inlines.h:38–115`、`edata.h:792–827`。
- 大对象：[large.c：申请](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/large.c#L18-L46)、[arena.c：extent 大小](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/arena.c#L372-L414)、[sz.c：额外页](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/sz.c#L111)、[large.c：归还](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/large.c#L245-L252)。
- 页复用：[pac.c：缓存选择](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/pac.c#L131-L259)、[extent.c：尺寸限制](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/extent.c#L444-L474)、[拆分](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/extent.c#L512-L602)、[合并](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/extent.c#L906-L1006)、[eset.c：候选上限](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/eset.c#L292-L359)、[pac.c：清理分支](https://github.com/jemalloc/jemalloc/blob/7a34f18502e7b222724097cdcd499b437d189acc/src/pac.c#L599-L665)。
