---
title: "NVMe FDP 原理与源码解析：从主机写入提示到 SSD 回收单元"
date: 2026-12-27
tags: ["NVMe", "SSD", "FDP", "FTL", "Linux 内核", "源码阅读"]
description: "拆解 NVMe FDP 的作用与对象模型，结合 Meta CacheLib、Linux v7.4 内核和 QEMU v10.2.4 源码追踪 Placement ID 从应用下发到设备落盘的关键链路。"
---

NVMe FDP 用写入提示按生命周期隔离回收单元以压低写放大，效果取决于应用、内核与控制器的配合。

## 1. 混写写放大与 FDP 的定位

传统块接口 NVMe SSD 产生高写放大（WAF，Write Amplification Factor），很多时候源头在于不同生命周期的数据被 FTL（Flash Translation Layer，闪存转换层）混进了同一个物理擦除块。

短命数据（如数据库 WAL、小对象哈希缓存桶）很快被覆盖或删除，留下的页变成无效页；同一擦除块里还夹着长命数据（如冷 SSTable、顺序大块缓存）。轮到垃圾回收（GC）擦除这个块时，控制器必须先把残留的有效长命页读出、搬到新块，再擦除原块。额外搬迁的字节消耗闪存擦写寿命，还与前台读写争抢内部通道，推高稳态 p99 延迟。

工程上压低 WAF 的常见手段是留出主机侧预留空间（Host Over-Provisioning），把一块盘空出 30% 到 50% 不写，换取 GC 时挑到有效页更少的块。Meta CacheLib 官方文档给出了这笔账的实测数据：在一块 1.88 TB 商用 FDP SSD 上回放 KV 缓存生产轨迹（配 43 GB DRAM 缓存，1.88 TB 盘空间中 4% 划给随机写为主的 BigHash，其余 96% 给顺序写为主的 BlockCache）：

- 使用 50% 盘容量（930 GB，等价于 50% 主机预留空间）时，非 FDP 设备 WAF 为 **1.22**，开启 FDP 为 **1.03**。
- 使用 100% 盘容量（1.88 TB，**0% 主机预留空间**）时，非 FDP 设备 WAF 升至 **3.22**，开启 FDP 后仍保持 **1.03**。

**FDP（Flexible Data Placement，NVMe TP4146）** 的作用就在这里：它不提升 PCIe 带宽，也不加速单次 NAND 读写，而是让主机把“哪些写入会一起失效”的分组提示传给 SSD，使不同生命周期的数据落进各自的物理回收单元。盘内不再反复搬运有效页，写放大压向 1.0，原本为对抗 GC 闲置的预留容量得以释放。

### 1.1 与 NVMe Streams、ZNS 的取舍

在 FDP 之前，NVMe Streams（Multi-Stream）和 ZNS（Zoned Namespaces）都尝试把生命周期信息引入盘内，各自留下了不同代价。

| 维度 | 传统块 SSD | NVMe Streams | ZNS | FDP |
| --- | --- | --- | --- | --- |
| 块接口与随机覆盖 | 完全支持 | 完全支持 | 不支持，Zone 内须顺序追加 | 完全支持 |
| 回收与磨损责任 | 全由盘内 FTL 承担 | 全由盘内 FTL 承担 | 主机负责 Zone GC 与 Reset | 盘内 FTL 承担，主机只给放置提示 |
| 物理回收单元可见性 | 无 | 无，仅抽象 Stream ID | Zone 边界硬暴露 | 暴露 RU 标称大小与剩余可写量 |
| 设备协议侧标签缺失或越界 | 不适用 | 视固件实现而定 | 命令直接报错失败 | 静默回退到默认句柄，写命令不失败 |
| 上层存储栈改造成本 | 无 | 低 | 高，需改造文件系统或存储引擎 | 低到中，沿用块语义按流打标 |

ZNS 把 FTL 块管理责任交给主机，上层必须遵守 Zone 内顺序追加、并发打开 Zone 数量限制与显式 Reset，现有文件系统和数据库改造成本很高。早期 NVMe Streams 缺少回收单元尺寸和剩余可写量的查询接口，也缺少标准化的事件与 WAF 统计日志，不同厂商固件表现不一。

FDP 保留了随机读写的标准块接口，把 FTL 留在盘内，只让主机在写命令里附带一个 16 位放置标识符（Placement Identifier，PID），同时标准化了回收单元查询与设备侧 WAF 统计。运行在块设备上的缓存和数据库不必重写存储布局，就能获得接近 ZNS 的低写放大收益。

## 2. FDP 对象模型与协议编码

一次带放置提示的 NVMe 写请求，在协议里涉及六个核心对象与标识：

![NVMe FDP 对象模型与写入路由：主机写请求经 PID 拆解与命名空间 PH 查表落入独立 Reclaim Unit，无标签或非法 PID 静默回退至默认句柄](fdp-object-model.png)

- **Endurance Group（耐久组）**：启用 FDP 的管理边界，盘内所有 FDP 配置、回收单元池和统计计数器都归属耐久组。
- **Reclaim Group（RG，回收组）**：耐久组内部的物理并行与隔离域（例如若干 NAND Die 组成的分组）。多数单区配置只设 1 个 RG（`NRG = 1`，Number of Reclaim Groups）。
- **Reclaim Unit（RU，回收单元）**：SSD 内部执行擦除与回收的物理/逻辑单位，对应擦除超块。标称容量为 `RUNS`（Reclaim Unit Nominal Size），当前剩余可写逻辑块数为 `RUAMW`（Reclaim Unit Available Media Writes）。
- **Reclaim Unit Handle（RUH，回收单元句柄）**：耐久组级别的写入指针。每个 RUH 在每个 RG 下指向一个正在接收写入的活跃 RU；写满后，控制器自动切到下一个空闲 RU。
- **Placement Handle（PH，放置句柄）**：命名空间局部的句柄索引。创建命名空间时，把耐久组里的若干 RUH 绑定为该命名空间的 PH 列表（`PH 0, 1, ...`），实现多命名空间之间的句柄隔离或共享。
- **Placement Identifier（PID，放置标识符）**：随写命令传输的 16 位整数。高 `RGIF`（Reclaim Group Identifier Format）位编码目标 `RG`，低 `16 - RGIF` 位编码命名空间内的 `PH`。当 `NRG = 1` 时 `RGIF = 0`，16 位全部表示 `PH`。

RUH 分两种隔离语义，决定了盘内 GC 的行为边界：

- **Initially Isolated（初始隔离）**：只保证主机首次写入时，不同 RUH 的数据落在不同 RU。盘内执行 GC 搬迁时，固件可以把不同句柄残留的有效页合并写进同一个新 RU。
- **Persistently Isolated（持续隔离）**：除首次写入外，盘内 GC 搬迁和磨损均衡也必须保持不同 RUH 的数据隔离，直到数据被覆盖或释放。这种模式的元数据与 FTL 调度成本更高，能避免长期运行后的二次混杂。

在线路编码上，FDP 复用 NVMe Write 命令（opcode `0x01`）已有的 Directive 字段，没有新增写命令操作码：

- `CDW12`（Command Dword 12）的 bits 23:20 存放 `DTYPE`（Directive Type），填 `0x2` 表示 Data Placement。
- `CDW13`（Command Dword 13）的 bits 31:16 存放 `DSPEC`（Directive Specific），填 16 位 `PID`。

在开源参考实现 **QEMU `v10.2.4`** 中，`hw/nvme/subsys.c` 的 `nvme_subsys_setup_fdp()` 按配置的 `nrg` 与 `nruh` 算出 `rgif` 位宽（`nrg == 1` 时为 `0`，多 RG 时确保剩余低位足以覆盖 `nruh`），再为每个 RUH 分配长度为 `nrg` 的活跃 RU 数组：

```c
endgrp->fdp.ruhs = g_new(NvmeRuHandle, endgrp->fdp.nruh);

for (uint16_t ruhid = 0; ruhid < endgrp->fdp.nruh; ruhid++) {
    endgrp->fdp.ruhs[ruhid] = (NvmeRuHandle) {
        .ruht = NVME_RUHT_INITIALLY_ISOLATED,
        .ruha = NVME_RUHA_UNUSED,
    };

    endgrp->fdp.ruhs[ruhid].rus = g_new(NvmeReclaimUnit, endgrp->fdp.nrg);
}

endgrp->fdp.enabled = true;
```

命名空间初始化阶段，`hw/nvme/ns.c` 的 `nvme_ns_init_fdp()` 把主机指定的 RUH 编号写入命名空间的 `ns->fdp.phs[]` 映射表。首次被命名空间绑定时，RUH 状态从 `NVME_RUHA_UNUSED` 切换为主机分配（`NVME_RUHA_HOST`），并按命名空间的逻辑块大小指数 `ns->lbaf.ds` 初始化每个 RG 下的 `ruamw`：

```c
switch (ruh->ruha) {
case NVME_RUHA_UNUSED:
    ruh->ruha = NVME_RUHA_HOST;
    ruh->lbafi = lbafi;
    ruh->ruamw = endgrp->fdp.runs >> ns->lbaf.ds;

    for (uint16_t rg = 0; rg < endgrp->fdp.nrg; rg++) {
        ruh->rus[rg].ruamw = ruh->ruamw;
    }

    break;

case NVME_RUHA_HOST:
    if (ruh->lbafi != lbafi) {
        error_setg(errp, "lba format index of host assigned"
                   "reclaim unit handle does not match namespace "
                   "lba format index");
        return false;
    }

    break;

case NVME_RUHA_CTRL:
    error_setg(errp, "reclaim unit handle is controller assigned");
    return false;

default:
    abort();
}

*ph = *ruhid;
```

这段状态机确立了两条协议约束：同一个 RUH 允许被多个命名空间共享，但它们的 LBA 格式索引（`lbafi`）必须一致；主机显式指定的 RUH 不能与控制器自动托管的句柄（`NVME_RUHA_CTRL`，供未显式声明 RUH 列表的命名空间使用）混用。

## 3. Linux 内核原生链路

早期 Linux 块层没有承载放置提示的字段，用户态只能打开 `/dev/ngXnY`（NVMe 通用字符设备，区别于 `/dev/nvmeXnY` 块设备）走命令透传。到了 **Linux `v7.4`**，内核内置了基于 `write_stream` 的原生块层 FDP 链路，与 `io_uring_cmd` 透传并存。两条路径都在 NVMe 驱动提交队列汇合并下发控制器，区别在于 `CDW12`/`CDW13` 由内核驱动还是用户态填写：

![Linux 主机到 NVMe 控制器的 FDP 双路径：内核原生 write_stream 路径经块层校验防合并与驱动组包，CacheLib/fio 的 io_uring_cmd 路径原样提交 SQE，两条路径经提交队列送达控制器](fdp-dual-path.png)

### 3.1 命名空间探测与内核限制

扫描命名空间时，`drivers/nvme/host/core.c` 的 `nvme_alloc_ns_head()` 检查 Identify Controller 返回的 `CTRATT`（Controller Attributes）第 19 位 `NVME_CTRL_ATTR_FDPS`。只有控制器声明支持 FDP，驱动才调用 `nvme_query_fdp_info()`。

`nvme_query_fdp_info()` 依次发三条命令：先用 `Get Features`（FID，Feature Identifier `0x1D`）确认耐久组已置位 `FDPCFG_FDPE`；再调 `nvme_query_fdp_granularity()` 读取 FDP Configurations Log（LID，Log Page Identifier `0x20`）获取 `runs`；最后发 `IO Management Receive`（opcode `0x12`，MO，Management Operation 为 `1` 即 `NVME_IO_MGMT_RECV_MO_RUHS`），取回该命名空间可用的 RUH 状态描述符列表（数量字段为 `nruhsd`）。

`nvme_query_fdp_granularity()` 中有一条决定原生路径适用范围的拦截分支：

```c
if (get_unaligned_le32(&desc->nrg) > 1) {
    dev_warn(ctrl->device, "FDP NRG > 1 not supported\n");
    ret = 0;
    goto out;
}

info->runs = get_unaligned_le64(&desc->runs);
```

当耐久组配置了多个 Reclaim Group（`nrg > 1`）时，该函数打印告警后提前跳到 `out`，`info->runs` 保持为 0。回到调用方 `nvme_query_fdp_info()`，紧接着的 `if (!info->runs)` 检查会直接返回，不再查询 RUH 列表，也不注册任何写流：

```c
if (!(fdp.flags & FDPCFG_FDPE))
    return 0;

ret = nvme_query_fdp_granularity(ctrl, info, fdp.fdpcidx);
if (!info->runs)
    return ret;

size = struct_size(ruhs, ruhsd, NVME_MAX_PLIDS);
ruhs = kzalloc(size, GFP_KERNEL);
if (!ruhs)
    return -ENOMEM;

c.imr.opcode = nvme_cmd_io_mgmt_recv;
c.imr.nsid = cpu_to_le32(head->ns_id);
c.imr.mo = NVME_IO_MGMT_RECV_MO_RUHS;
c.imr.numd = cpu_to_le32(nvme_bytes_to_numd(size));
ret = nvme_submit_sync_cmd(ns->queue, &c, ruhs, size);
if (ret) {
    dev_warn(ctrl->device, "FDP io-mgmt status:0x%x\n", ret);
    goto free;
}

head->nr_plids = min(le16_to_cpu(ruhs->nruhsd), NVME_MAX_PLIDS);
```

拿到 `ruhs` 后，`nvme_query_fdp_info()` 把前 `head->nr_plids` 个 PID 拷进 `head->plids[]`，并记录 `write_stream_granularity`：

```c
for (i = 0; i < head->nr_plids; i++)
    head->plids[i] = le16_to_cpu(ruhs->ruhsd[i].pid);
head->write_stream_granularity = min(info->runs, U32_MAX);
```

随后 `nvme_update_ns_info_block()` 把 `nr_plids` 和 `write_stream_granularity` 填入队列限制，在 `/sys/block/<dev>/queue/` 下暴露为 `max_write_streams` 与 `write_stream_granularity`。因为 `struct bio` 的 `bi_write_stream` 字段是 `u8`，`NVME_MAX_PLIDS` 被定为 `U8_MAX`（255）。因此 Linux `v7.4` 原生路径有两个明确上限：**只支持 `NRG == 1`**，且最多接纳 **255** 个 PID。

### 3.2 块层流号传递与防合并屏障

用户态有两条入口向内核传入写流号：

1. **逐次 I/O 指定**：`io_uring` 普通读写提交队列项（SQE，Submission Queue Entry）提供 `__u8 write_stream` 字段，`io_uring/rw.c` 的 `__io_prep_rw()` 把它读入 `kiocb`：`rw->kiocb.ki_write_stream = READ_ONCE(sqe->write_stream);`。
2. **文件级提示回退**：通过 `fcntl(F_SET_RW_HINT)` 设置文件 inode 上的 `i_write_hint`（`RWH_WRITE_LIFE_*`）。

裸块设备直写（`O_DIRECT`）时，两条入口汇合在 `block/fops.c` 的 `blkdev_direct_IO()`。若调用方已设置 `ki_write_stream`，内核校验其不超过 `max_write_streams`，越界直接返回 `-EINVAL`；若未设置，则兼容沿用 `i_write_hint`：

```c
if (iov_iter_rw(iter) == WRITE) {
    u16 max_write_streams = bdev_max_write_streams(bdev);

    if (iocb->ki_write_stream) {
        if (iocb->ki_write_stream > max_write_streams)
            return -EINVAL;
    } else if (max_write_streams) {
        enum rw_hint write_hint =
            file_inode(iocb->ki_filp)->i_write_hint;

        /*
         * Just use the write hint as write stream for block
         * device writes.  This assumes no file system is
         * mounted that would use the streams differently.
         */
        if (write_hint <= max_write_streams)
            iocb->ki_write_stream = write_hint;
    }
}
```

校验通过后，`block/fops.c` 在直写构造 `bio` 时（`__blkdev_direct_IO_simple`、`__blkdev_direct_IO_async`、`__blkdev_direct_IO`）执行 `bio->bi_write_stream = iocb->ki_write_stream;`。

这里有一个容易踩坑的边界：**在 Linux `v7.4` 中，缓冲写（经 Page Cache 回写）和通用 `iomap` 路径还没有把 `ki_write_stream` 传给 `bio`。** 在 `fs/iomap/direct-io.c`（XFS、ext4 等文件系统使用的直写框架）中，构造 `bio` 时只设置了 `bio->bi_write_hint = iter->inode->i_write_hint;`，`fs/iomap/direct-io.c` 和 `fs/iomap/buffered-io.c` 均未赋值 `bi_write_stream`。也就是说，在 XFS 或 ext4 上，无论调 `fcntl(F_SET_RW_HINT)` 还是传 `io_uring` `sqe->write_stream`，发到 NVMe 驱动的 `bi_write_stream` 都是 0。目前已原生接通 `bi_write_stream` 的文件系统是 F2FS：`fs/f2fs/segment.c` 的 `f2fs_io_type_to_write_stream()` 会按 F2FS 内部的数据冷热温度（`HOT`/`WARM`/`COLD`）自动分配流号。

请求进入多队列块层（blk-mq）后，一条 NVMe Write 命令的 `CDW13` 只能带一个 16 位 PID。若相邻 LBA 的热写和冷写被块层合并成同一条请求，隔离在离开主机前就会失效。`block/blk-merge.c` 在请求间合并（`attempt_merge()`）和 `bio` 合入请求（`blk_rq_merge_ok()`）两个入口都拒绝不同 `bi_write_stream` 的合并：

```c
if (req->bio->bi_write_hint != next->bio->bi_write_hint)
    return NULL;
if (req->bio->bi_write_stream != next->bio->bi_write_stream)
    return NULL;
```

```c
if (rq->bio->bi_write_hint != bio->bi_write_hint)
    return false;
if (rq->bio->bi_write_stream != bio->bi_write_stream)
    return false;
```

### 3.3 驱动侧 Write 命令编码

通过合并检查的写请求进入 NVMe 驱动，`drivers/nvme/host/core.c` 的 `nvme_setup_rw()` 把块层的 1-based 流号映射成命令字，再写入命令结构体的 `control` 和 `dsmgmt` 字段：

```c
if (op == nvme_cmd_write && ns->head->nr_plids) {
    u16 write_stream = req->bio->bi_write_stream;

    if (WARN_ON_ONCE(write_stream > ns->head->nr_plids))
        return BLK_STS_INVAL;

    if (write_stream) {
        dsmgmt |= ns->head->plids[write_stream - 1] << 16;
        control |= NVME_RW_DTYPE_DPLCMT;
    }
}
```

```c
cmnd->rw.control = cpu_to_le16(control);
cmnd->rw.dsmgmt = cpu_to_le32(dsmgmt);
```

编码规则和隐藏陷阱需要一并看清：

- `write_stream == 0` 时不设 FDP 标志，控制器按默认句柄（`PH 0`）落盘；`write_stream` 超过 `nr_plids` 时在驱动层直接返回 `BLK_STS_INVAL`。
- `write_stream` 为 `1 .. nr_plids` 时，驱动用 `write_stream - 1` 查表取出 `plids[]`，左移 16 位写入 `dsmgmt`（`CDW13` 高 16 位 `DSPEC`），同时把 `NVME_RW_DTYPE_DPLCMT`（在 `include/linux/nvme.h` 定义为 `2 << 4`）置入 `control`（`CDW12` 高 16 位），落在整个 32 位 `CDW12` 的 bits 23:20（`DTYPE = 0x2`）。
- **流号 1 与默认流冲突**：`write_stream = 1`（以及 `fcntl` 的 `RWH_WRITE_LIFE_NONE = 1`）查到的是 `plids[0]`。在常规单 RG 命名空间里，`plids[0]` 正是 `PH 0`，和未打标写入（`write_stream = 0`）回退到的默认 RUH 是同一个。主机想让某类数据真正独立于系统未打标流量，流号应从 `2` 开始分配。

## 4. 透传路径与 CacheLib 的工程实践

生产存储引擎常常需要原生路径不支持的能力：多 RG（`NRG > 1`）、主动发送 `IO Management Send` 切换 RU、直接读取 `RUAMW`，或兼容早在 Linux 5.19 就引入 `IORING_OP_URING_CMD` 但还没有原生 `write_stream` 的内核。因此，Meta CacheLib 和压测工具 fio 都采用 **`io_uring_cmd` NVMe 透传通道**（打开 `/dev/ngXnY` 字符设备，提交 `NVME_URING_CMD_IO`）。

CacheLib 的闪存引擎 Navy 包含两类写入特征截然不同的子引擎：**BigHash** 存小对象，以 4 KiB 桶为单位随机覆盖写；**BlockCache** 存大对象，按 Region 顺序追加、整块回收。

在 Meta CacheLib（提交 `26c90197`）中，两个子引擎在构造时各自向底层设备申请一个独立放置句柄，并在每次写盘时带上：

- `cachelib/navy/bighash/BigHash.cpp`：构造时 `placementHandle_{device_.allocatePlacementHandle()}`，写桶时调用 `device_.write(getBucketOffset(bid), std::move(buffer), placementHandle_)`。
- `cachelib/navy/block_cache/RegionManager.cpp`：构造时 `placementHandle_{device_.allocatePlacementHandle()}`，刷写 Region 时调用 `device_.write(physOffset, std::move(buf), placementHandle_)`。

底层封装位于 `cachelib/navy/common/FdpNvme.cpp` 和 `FdpNvme.h`。初始化时先经 `NVME_IOCTL_IO_CMD` 发送 `NVME_IO_MGMT_RECV_RUH_STATUS`，把盘返回的全部 PID 存入 `placementIDs_[]`。`FdpNvme.h` 把默认索引定为 `kDefaultPIDIdx = 0u`，并把分配游标初始化为 `nextPIDIdx_{kDefaultPIDIdx + 1}`，刻意避开了与默认流 `0` 的冲突。句柄耗尽时，`allocateFdpHandle()` 不会抛异常，而是回退到 `kDefaultPIDIdx`：

```cpp
int FdpNvme::allocateFdpHandle() {
  uint16_t phndl;

  // Get NS specific Fdp Placement Handle(PHNDL)
  if (nextPIDIdx_ <= maxPIDIdx_) {
    phndl = nextPIDIdx_++;
  } else {
    phndl = kDefaultPIDIdx;
  }

  XLOGF(INFO, "Allocated an FDP handle {}", phndl);
  return static_cast<int>(phndl);
}
```

真正构造透传写命令的是 `prepWriteUringCmdSqe()` 和 `prepFdpUringCmdSqe()`。句柄值越界会在主机侧直接抛 `std::invalid_argument`；合法句柄经 `getFdpPID()` 查表后，直接把 `kPlacementMode = 2` 填进 `cdw12` 的 bits 23:20，把 `pid` 填进 `cdw13` 的高 16 位：

```cpp
void FdpNvme::prepWriteUringCmdSqe(
    struct io_uring_sqe& sqe, void* buf, size_t size, off_t start, int handle) {
  static constexpr uint8_t kPlacementMode = 2;
  uint16_t pid;

  if (handle == -1) {
    pid = getFdpPID(kDefaultPIDIdx); // Use the default stream
  } else if (handle >= 0 && handle <= maxPIDIdx_) {
    pid = getFdpPID(static_cast<uint16_t>(handle));
  } else {
    throw std::invalid_argument("Invalid placement identifier");
  }

  prepFdpUringCmdSqe(sqe, buf, size, start, nvme_cmd_write, kPlacementMode,
                     pid);
}
```

```cpp
sqe.fd = file_.fd();
sqe.opcode = IORING_OP_URING_CMD;
sqe.cmd_op = NVME_URING_CMD_IO;

struct nvme_uring_cmd* cmd = (struct nvme_uring_cmd*)&sqe.cmd;
if (cmd == nullptr) {
  throw std::invalid_argument("Uring cmd is NULL!");
}
memset(cmd, 0, sizeof(struct nvme_uring_cmd));
cmd->opcode = opcode;

// start LBA of the IO = Req_start (offset in partition) + Partition_start
uint64_t sLba = (start >> nvmeData_.lbaShift()) + nvmeData_.partStartLba();
uint32_t nLb = (size >> nvmeData_.lbaShift()) - 1; // nLb is 0 based

/* cdw10 and cdw11 represent starting lba */
cmd->cdw10 = sLba & 0xffffffff;
cmd->cdw11 = sLba >> 32;
/* cdw12 represent number of lba's for read/write */
cmd->cdw12 = (dtype & 0xFF) << 20 | nLb;
cmd->cdw13 = (dspec << 16);
cmd->addr = (uint64_t)buf;
cmd->data_len = size;

cmd->nsid = nvmeData_.nsId();
```

这条 SQE 进入 Linux `v7.4` 内核的 `drivers/nvme/host/ioctl.c`（`nvme_uring_cmd_io()`）。内核把用户态的 `cdw10` 到 `cdw15` 原封不动拷进 `struct nvme_command`，通过 `nvme_cmd_allowed()` 校验后，仍在命名空间的 blk-mq 队列上分配一个类型为 `REQ_OP_DRV_OUT` 的请求：

```c
c.common.cdw10 = cpu_to_le32(READ_ONCE(cmd->cdw10));
c.common.cdw11 = cpu_to_le32(READ_ONCE(cmd->cdw11));
c.common.cdw12 = cpu_to_le32(READ_ONCE(cmd->cdw12));
c.common.cdw13 = cpu_to_le32(READ_ONCE(cmd->cdw13));
c.common.cdw14 = cpu_to_le32(READ_ONCE(cmd->cdw14));
c.common.cdw15 = cpu_to_le32(READ_ONCE(cmd->cdw15));

if (!nvme_cmd_allowed(ctrl, ns, &c, 0, open_for_write))
    return -EACCES;
```

到驱动提交阶段，`nvme_setup_cmd()` 遇到 `REQ_OP_DRV_OUT` 直接 `break`，跳过 `nvme_setup_rw()`，再和普通写请求一样进入硬件提交队列。透传绕过的是通用块设备层（gendisk）、`bio` 合并以及内核对 `NRG == 1` 和 `u8` 流号的限制，底层依然复用 blk-mq 与 NVMe 硬件队列。

## 5. 设备侧处理：PID 解析、默认回退与 RU 切换代价

商用 NVMe SSD 固件不开源，公开代码无法直接看到各家厂商的物理擦除与 GC 选块策略。以下控制器侧逻辑取自 **QEMU `v10.2.4` `hw/nvme/`**。QEMU 实现的是 NVMe FDP 协议状态机与媒体写入记账模型，不模拟真实 NAND 物理块和后台 GC 搬迁，只用来核对命令解析、默认回退、RUAMW 扣减与统计日志规则。

### 5.1 PID 拆解与非法标签的静默回退

控制器收到写命令后，`hw/nvme/ctrl.c` 的 `nvme_do_write()` 在非 ZNS 且耐久组开启 FDP 时调用 `nvme_do_write_fdp()`。它从 `CDW12` 取出 `dtype`，从 `CDW13` 高 16 位取出 `dspec` 作 `pid`，再调用 `nvme_parse_pid()` 按 `rgif` 切分出 `(rg, ph)` 并检查是否越界：

```c
static inline uint16_t nvme_pid2ph(NvmeNamespace *ns, uint16_t pid)
{
    uint16_t rgif = ns->endgrp->fdp.rgif;

    if (!rgif) {
        return pid;
    }

    return pid & ((1 << (15 - rgif)) - 1);
}

static inline uint16_t nvme_pid2rg(NvmeNamespace *ns, uint16_t pid)
{
    uint16_t rgif = ns->endgrp->fdp.rgif;

    if (!rgif) {
        return 0;
    }

    return pid >> (16 - rgif);
}

static inline bool nvme_parse_pid(NvmeNamespace *ns, uint16_t pid,
                                  uint16_t *ph, uint16_t *rg)
{
    *rg = nvme_pid2rg(ns, pid);
    *ph = nvme_pid2ph(ns, pid);

    return nvme_ph_valid(ns, *ph) && nvme_rg_valid(ns->endgrp, *rg);
}
```

```c
static void nvme_do_write_fdp(NvmeCtrl *n, NvmeRequest *req, uint64_t slba,
                              uint32_t nlb)
{
    NvmeNamespace *ns = req->ns;
    NvmeRwCmd *rw = (NvmeRwCmd *)&req->cmd;
    uint64_t data_size = nvme_l2b(ns, nlb);
    uint32_t dw12 = le32_to_cpu(req->cmd.cdw12);
    uint8_t dtype = (dw12 >> 20) & 0xf;
    uint16_t pid = le16_to_cpu(rw->dspec);
    uint16_t ph, rg, ruhid;
    NvmeReclaimUnit *ru;

    if (dtype != NVME_DIRECTIVE_DATA_PLACEMENT ||
        !nvme_parse_pid(ns, pid, &ph, &rg)) {
        ph = 0;
        rg = 0;
    }

    ruhid = ns->fdp.phs[ph];
    ru = &ns->endgrp->fdp.ruhs[ruhid].rus[rg];

    nvme_fdp_stat_inc(&ns->endgrp->fdp.hbmw, data_size);
    nvme_fdp_stat_inc(&ns->endgrp->fdp.mbmw, data_size);

    while (nlb) {
        if (nlb < ru->ruamw) {
            ru->ruamw -= nlb;
            break;
        }

        nlb -= ru->ruamw;
        nvme_update_ruh(n, ns, pid);
    }
}
```

关键的协议语义落在 `if (dtype != NVME_DIRECTIVE_DATA_PLACEMENT || !nvme_parse_pid(ns, pid, &ph, &rg))` 分支：**如果线路上的写命令没带 `DTYPE = 0x2`，或携带了越界的非法 `PID`，控制器不报错，直接回退到 `ph = 0, rg = 0` 对应的默认 RUH。** （按 NVMe TP4146 规范，控制器还可以把非法 PID 记入 FDP Events Log，即 LID `0x23` 中的 `FDP_EVT_INVALID_PID` 事件；QEMU `v10.2.4` 在头文件定义了该事件号并实现了 LID `0x23` 读取接口，但 `nvme_do_write_fdp()` 里暂未写入这条事件。）

主机侧接口与设备协议侧的行为边界要分开记：在主机上走 Linux `write_stream` 或 CacheLib 封装传越界索引，会在发往设备前就被 `-EINVAL`、`BLK_STS_INVAL` 或异常拦截；真正落到 NVMe 协议线上才触发静默回退。这种容错让 FDP 兼容旧主机与旧文件系统，最坏结果是退化为混写，不会像 ZNS 那样写歪 LBA 就让 I/O 失败。

### 5.2 主动切换 RU 的代价与 WAF 统计

主机可以通过 `IO Management Send`（opcode `0x1D`，`MO = 1` 即 RUHU，Reclaim Unit Handle Update）要求控制器把某个 PID 指向的 RUH 立刻换到一个全新空 RU，例如一批租户数据或一轮 compaction 结束时。

提前换块有直接代价。`hw/nvme/ctrl.c` 的 `nvme_update_ruh()` 处理 RUHU 与写满滚动切换：

```c
static bool nvme_update_ruh(NvmeCtrl *n, NvmeNamespace *ns, uint16_t pid)
{
    NvmeEnduranceGroup *endgrp = ns->endgrp;
    NvmeRuHandle *ruh;
    NvmeReclaimUnit *ru;
    NvmeFdpEvent *e = NULL;
    uint16_t ph, rg, ruhid;

    if (!nvme_parse_pid(ns, pid, &ph, &rg)) {
        return false;
    }

    ruhid = ns->fdp.phs[ph];

    ruh = &endgrp->fdp.ruhs[ruhid];
    ru = &ruh->rus[rg];

    if (ru->ruamw) {
        if (log_event(ruh, FDP_EVT_RU_NOT_FULLY_WRITTEN)) {
            e = nvme_fdp_alloc_event(n, &endgrp->fdp.host_events);
            e->type = FDP_EVT_RU_NOT_FULLY_WRITTEN;
            e->flags = FDPEF_PIV | FDPEF_NSIDV | FDPEF_LV;
            e->pid = cpu_to_le16(pid);
            e->nsid = cpu_to_le32(ns->params.nsid);
            e->rgid = cpu_to_le16(rg);
            e->ruhid = cpu_to_le16(ruhid);
        }

        /* log (eventual) GC overhead of prematurely swapping the RU */
        nvme_fdp_stat_inc(&endgrp->fdp.mbmw, nvme_l2b(ns, ru->ruamw));
    }

    ru->ruamw = ruh->ruamw;

    return true;
}
```

只要切换时 `ru->ruamw` 仍大于 0，意味着这个 RU 没写满就被放弃。控制器会记录 `FDP_EVT_RU_NOT_FULLY_WRITTEN` 事件（归入 LID `0x23`），并把剩余未写空间的字节数直接计入 `endgrp->fdp.mbmw`。在真实 SSD 里，半满的物理块要么填零关闭，要么留给后续 GC 整理，最终都折算成额外媒体写入或擦除。一个 96 MiB 甚至数 GiB 的 RU，若每次只写几 MiB 就发 RUHU 强行切换，WAF 会反被拉高。

结合 `nvme_do_write_fdp()` 与 `nvme_update_ruh()`，QEMU `v10.2.4` 里还能看到两处具体实现偏差：

1. 在 `nvme_pid2rg()` 使用 `pid >> (16 - rgif)` 的前提下，同文件 `nvme_pid2ph()` 的掩码写成了 `(1 << (15 - rgif)) - 1`，比规范定义的低 `16 - rgif` 位少 1 位，多 RG 配置下会截断高位 PH 路由。
2. 在 `nvme_do_write_fdp()` 的 `while (nlb)` 循环里，当一次写入写满或跨过当前 RU（`nlb >= ru->ruamw`）时，代码先执行 `nlb -= ru->ruamw;` 却没有把 `ru->ruamw` 置零就调用了 `nvme_update_ruh()`，导致正常滚动切换也会误进 `if (ru->ruamw)` 分支，凭空多记一笔 `mbmw`。

因此，QEMU 适合验证协议流程与命令解析，不能拿它的 `MBMW` 数值当真实硬件的写放大评测。

设备侧的投入产出汇总在 FDP Statistics Log（LID `0x22`）。`hw/nvme/ctrl.c` 的 `nvme_fdp_stats()` 向主机返回耐久组累计的三个计数器：

```c
/* spec value is 128 bit, we only use 64 bit */
log.hbmw[0] = cpu_to_le64(endgrp->fdp.hbmw);
log.mbmw[0] = cpu_to_le64(endgrp->fdp.mbmw);
log.mbe[0] = cpu_to_le64(endgrp->fdp.mbe);

return nvme_c2h(n, (uint8_t *)&log + off, trans_len, req);
```

- `HBMW`（Host Bytes with Metadata Written）：主机写入耐久组的字节数。
- `MBMW`（Media Bytes with Metadata Written）：闪存介质实际写入的字节数，含主机写入、GC 搬迁与提前切换带来的额外媒体写入。
- `MBE`（Media Bytes Erased）：介质实际擦除的字节数。

在稳态测试区间前后各读一次 Log Page `0x22`，用 `ΔMBMW / ΔHBMW` 即可直接算出这段负载的真实设备写放大，不必再猜各厂商私有 SMART 字段的口径。

## 6. 适用边界与落地检查

FDP 是依赖上下游配合的生命周期隔离原语，以下三类场景容易没有收益甚至反噬 WAF：

1. **单一生命周期负载。** CacheLib 官方文档明确指出，只启用 BlockCache、不开启 BigHash 的 CDN 场景打开 FDP 对设备 WAF 没有改善。全盘均匀随机覆盖写、分不出冷热周期的业务同理，把请求轮询发到多个 PID 只会把原本同步失效的数据拆碎。
2. **错误分类与句柄回退。** USENIX FAST '26 的 WARP 研究（Song et al.）实测商用 FDP SSD 发现：对象生命周期和 RUH 准确对齐时，设备 WAF 接近 1.0；一旦发生错分、多负载共用句柄或对抗式失效，商用盘 WAF 会反弹到 **1.69 到 3.12**。同样，当业务打开的流数超过盘可用的 RUH 数量（`nruhsd`）时，像 CacheLib `allocateFdpHandle()` 那样回退到默认索引，多余的流就会重新混写。
3. **过频切 RU 或主机链路未打通。** RU 远未写满时频繁发 RUHU 会推高 `MBMW`。走 Linux 原生路径时，如果把文件放在尚未对接 `bi_write_stream` 的 XFS/ext4 上，或者对裸块设备走缓冲写，用户传入的流号不会被编码进写命令，流量全部落入命名空间默认句柄（`PH 0` 对应的默认 RUH；F2FS 则是内部回写路径按数据冷热自动映射 `bi_write_stream`）。如果盘启用了 `NRG > 1`，内核会把 `max_write_streams` 置为 0，此时裸块设备直写若显式传非零 `io_uring` `sqe->write_stream` 会直接返回 `-EINVAL` 失败，而依赖 `fcntl(F_SET_RW_HINT)` 或 F2FS 的写入则会静默回退到 `ph = 0, rg = 0` 对应的默认 RUH。

**工程接入路径选择：**

| 场景特征 | 推荐接入路径 | 关键依据 |
| --- | --- | --- |
| Linux 新内核（如 v7.4）、单 RG（`NRG == 1`）、裸块设备直写、无需发 RUHU | 内核原生 `write_stream`（独立流号从 2 起用：`io_uring` `sqe->write_stream` 最多 254 个独立流，`fcntl(F_SET_RW_HINT)` 仅 4 档 `2..5`） | 沿用现有块 I/O 栈，无需手工拼装 NVMe 命令，同时避开 `write_stream = 1` 与默认流冲突 |
| Linux 新内核、单 RG、使用 F2FS 文件系统 | F2FS 原生自动映射（`f2fs_io_type_to_write_stream`） | 文件系统按冷热数据温度自动写入 `bi_write_stream`，应用侧零改造 |
| 多 RG（`NRG > 1`）、仅支持 `io_uring_cmd` 的内核（Linux ≥ 5.19）、需主动发 RUHU 或按 `RUAMW` 对齐落盘 | `io_uring_cmd` 透传（`/dev/ngXnY` + `NVME_URING_CMD_IO`） | 绕过内核 `nrg > 1` 拦截与 `u8` 上限，直接控制 16 位 `PID` 与管理命令 |

落地验证前按四步检查，比看规格表更稳妥：

1. **核对硬件与配置**：用 `nvme id-ctrl /dev/nvme0` 查 `CTRATT` bit 19，用 `nvme get-feature /dev/nvme0 -f 0x1d --cdw11=<endgid> -H`（填入目标耐久组编号，例如 `1`）确认 FDP 已开启；用 `nvme fdp configs /dev/nvme0 -e <endgid>`（读 LID `0x20`）查看 `NRG`、`RUNS` 和各 RUH 的隔离类型（Initially 还是 Persistently Isolated），再运行 `nvme fdp status /dev/nvme0n1`（发 `IO Management Receive`）确认命名空间可用的 `PID` 列表与 `RUAMW`。
2. **核对主机链路生效**：走内核原生路径时检查 `/sys/block/<dev>/queue/max_write_streams` 是否大于 0；若为 0，先核对上一步耐久组是否已开启 FDP（未开启时内核静默跳过，不打日志），再查 `dmesg` 是否触发了 `FDP NRG > 1 not supported` 或管理命令报错。
3. **审计事件日志**：压测一段时间后读 FDP Events Log（LID `0x23`），确认没有大量 `INVALID_PID` 或 `RU_NOT_FULLY_WRITTEN`，这两类事件分别指向打标越界和切 RU 过频。
4. **在满盘稳态下量 `ΔMBMW / ΔHBMW`**：先写满目标容量进入稳态 GC，再对比开关 FDP 时 Log Page `0x22` 的增量写放大与 p99 写延迟；空盘短跑测不出 GC 差异，QEMU 的 `MBMW` 也不能当作真盘依据。

## 参考资料

- [NVM Express Base Specification 与 TP4146 Flexible Data Placement 概览（NVM Express 官方博客）](https://nvmexpress.org/nvmeflexible-data-placement-fdp-blog/)
- [Linux v7.4 `include/linux/nvme.h`：`NVME_CTRL_ATTR_FDPS` 与 `NVME_RW_DTYPE_DPLCMT` 定义（第 306、1142 行）](https://github.com/torvalds/linux/blob/v7.4/include/linux/nvme.h#L1142)
- [Linux v7.4 `drivers/nvme/host/core.c`：`nvme_setup_rw` 编码 FDP PID（第 1031–1041、1088–1089 行）](https://github.com/torvalds/linux/blob/v7.4/drivers/nvme/host/core.c#L1031-L1041)
- [Linux v7.4 `drivers/nvme/host/core.c`：`nvme_query_fdp_granularity` 与 `nvme_query_fdp_info`（第 2336–2406 行；队列上限见第 2511–2512 行，探测入口见第 4129–4133 行）](https://github.com/torvalds/linux/blob/v7.4/drivers/nvme/host/core.c#L2336-L2406)
- [Linux v7.4 `block/fops.c`：`blkdev_direct_IO` 写流校验、`i_write_hint` 兼容与 `bio.bi_write_stream` 赋值（第 99、231、355、417–435 行）](https://github.com/torvalds/linux/blob/v7.4/block/fops.c#L417-L435)
- [Linux v7.4 `fs/iomap/direct-io.c`：通用 `iomap` 直写仅赋值 `bi_write_hint`（第 352 行）](https://github.com/torvalds/linux/blob/v7.4/fs/iomap/direct-io.c#L352)
- [Linux v7.4 `block/blk-merge.c`：`attempt_merge` 与 `blk_rq_merge_ok` 阻止跨写流合并（第 835–838、961–964 行）](https://github.com/torvalds/linux/blob/v7.4/block/blk-merge.c#L835-L838)
- [Linux v7.4 `io_uring/rw.c`：`__io_prep_rw` 读取 `sqe->write_stream`（第 275 行）](https://github.com/torvalds/linux/blob/v7.4/io_uring/rw.c#L275)
- [Linux v7.4 `drivers/nvme/host/ioctl.c`：`nvme_uring_cmd_io` 透传 `cdw10`–`cdw15`（第 511–519 行）](https://github.com/torvalds/linux/blob/v7.4/drivers/nvme/host/ioctl.c#L511-L519)
- [Linux v7.4 `fs/f2fs/segment.c`：`f2fs_io_type_to_write_stream` 文件系统流号映射（第 3801–3812 行）](https://github.com/torvalds/linux/blob/v7.4/fs/f2fs/segment.c#L3801-L3812)
- [Meta CacheLib（提交 `26c90197`）`FdpNvme.h` 与 `FdpNvme.cpp`：默认索引定义、句柄分配与 `io_uring_cmd` 封装（`FdpNvme.h` 第 196–202 行；`FdpNvme.cpp` 第 49–61、150–174、185–200 行）](https://github.com/facebook/CacheLib/blob/26c901970ff0eb23c5fc86237d94e8ded3b1b419/cachelib/navy/common/FdpNvme.cpp#L49-L61)
- [Meta CacheLib（提交 `26c90197`）`BigHash.cpp` 与 `RegionManager.cpp`：按子引擎分配独立放置句柄（`BigHash.cpp` 第 99、657 行；`RegionManager.cpp` 第 63、732 行）](https://github.com/facebook/CacheLib/blob/26c901970ff0eb23c5fc86237d94e8ded3b1b419/cachelib/navy/bighash/BigHash.cpp#L99)
- [Meta CacheLib FDP 用户指南与 1.88 TB 商用 FDP SSD 实测结果（`FDP_enabled_Cache.md`）](https://github.com/facebook/CacheLib/blob/26c901970ff0eb23c5fc86237d94e8ded3b1b419/website/docs/Cache_Library_User_Guides/FDP_enabled_Cache.md)
- [QEMU v10.2.4 `hw/nvme/subsys.c`：`nvme_calc_rgif` 与 `nvme_subsys_setup_fdp`（第 110–136、172–183 行）](https://github.com/qemu/qemu/blob/v10.2.4/hw/nvme/subsys.c#L172-L183)
- [QEMU v10.2.4 `hw/nvme/ns.c`：`nvme_ns_init_fdp` 命名空间 PH 绑定与 `ruamw` 初始化（第 518–548 行）](https://github.com/qemu/qemu/blob/v10.2.4/hw/nvme/ns.c#L518-L548)
- [QEMU v10.2.4 `hw/nvme/ctrl.c`：PID 解析、默认回退、`nvme_update_ruh` 与 `nvme_fdp_stats`（第 350–379、480–515、3680–3713、5379–5384 行）](https://github.com/qemu/qemu/blob/v10.2.4/hw/nvme/ctrl.c#L3680-L3713)
- [USENIX FAST '26：Characterizing and Emulating FDP SSDs with WARP（Inho Song et al.）](https://www.usenix.org/conference/fast26/presentation/song)
