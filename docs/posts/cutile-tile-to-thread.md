---
title: "cuTile 编程模型与编译原理：从数据分块到 GPU 线程映射"
date: 2026-12-31
tags: ["CUDA", "GPU", "编译器", "cuTile"]
description: "从 SM、warp 和共享内存 bank 讲起，对照 CUDA C++ 与 cuTile Python，沿源码、Tile IR 和 Hopper 机器指令还原向量加法与矩阵转置的线程分工。"
---

从 GPU 硬件和编译结果看，cuTile 如何把一块数据分给具体的线程。

## 1. GPU 的执行与访存

### 1.1 SM、线程块与 warp

GPU 上有许多流式多处理器（Streaming Multiprocessor，SM）。以 NVIDIA Hopper 为例，一个 SM 里有执行算术指令的单元、处理访存的单元、寄存器文件、共享内存，还有决定下一条指令从哪个 warp 发出的调度器。

启动一个传统 CUDA kernel 时，主机给出一张网格（grid）。网格中的每个线程块（thread block，也叫 CTA）会被分配到一个 SM 上。同一个 SM 可以同时容纳多个 CTA，能放下几个，取决于每块用了多少线程、寄存器和共享内存等资源。

一个 CTA 内，硬件把线性编号连续的 32 个线程编成一个 **warp**。线程在 warp 里的位置叫 **lane**，编号从 0 到 31。假设一个 CTA 有 128 个线程：

```text
SM
  CTA 0
    warp 0    thread   0 ..  31
    warp 1    thread  32 ..  63
    warp 2    thread  64 ..  95
    warp 3    thread  96 .. 127
  CTA 1 ...
```

三维线程块按 x 最快、y 其次、z 最慢的顺序编号。令 `t = x + blockDim.x × (y + blockDim.y × z)`，块内的 warp 编号就是 `t // 32`，lane 是 `t % 32`。因此 **37 号线程**在 warp 1 的 lane 5。但这还没回答 **37 号元素**归谁。

调度器从就绪的 warp 中选择指令发射。比如一个 warp 的加法还在等显存数据，另一个 warp 可以先算地址。同一条指令作用于一组活跃的 lane，各自读写自己的寄存器。这种执行方式叫单指令多线程（SIMT）。遇到分支，走不同路径的 lane 可能得分批执行。

### 1.2 全局内存的合并访问

即使所有 lane 执行同一条加载指令，地址的选择也会影响效率。假设 32 个 lane 各读一个 `float`，起始地址按 32 字节对齐。

- 读 `src[lane]`：32 个数挨在一起，共 128 字节，覆盖 4 个 32 字节的扇区（sector）。
- 读 `src[32 * lane]`：相邻 lane 相隔 128 字节，同样只要 32 个数，却覆盖 32 个扇区。

硬件会合并同一条访存指令中各 lane 的请求。这里数的是这条指令涉及的扇区，实际有多少数据要从显存取回，还得看缓存。**判断能否合并，要横着看同一条指令的 32 个地址**，不能只看单个线程前后两次访问是否相邻。

### 1.3 共享内存的 bank

如果线程要把自己读到的数据交给另一个 warp，可以先写到 CTA 内共享的片上内存。共享内存分成 32 个可以并行服务的 bank。对于每个 lane 读一个 32 位字的情形，`bank = (字节地址 // 4) % 32`。

假设一个二维 `float` 数组从 bank 0 开始。让一个 warp 读同一列，lane 编号恰好等于行号：

| 每行跨度 | 读第 0 列时的 bank | 结果 |
| --- | --- | --- |
| 32 个数 | `(32 * lane) % 32` | 32 个不同的字全在 bank 0 |
| 33 个数 | `(33 * lane) % 32` | 每个 lane 命中不同的 bank |

第一种读法产生 32 路 bank 冲突，需要拆分请求。第二种只给每行多留一个位置，就把访问分散开了。若所有 lane 读的是**同一个字**，硬件能广播，不属于上面这种冲突。

这也是矩阵转置有意思的地方：为了让全局内存读写都能合并，常常需要在共享内存里调换行列。一旦换了访问方向，又得考虑 bank。两种编程模型的区别，就在于谁来安排这些细节。

## 2. 两种编程模型

### 2.1 Thread-based：线程下标

先把问题缩小到向量加法。三个互不重叠的连续数组各有 8192 个 `float`，每块负责 512 个元素，正好分成 16 块，没有尾块。下面的 CUDA C++ kernel 按 `<<<16, 128>>>` 启动：

```cpp
__global__ void add_threads(const float* left, const float* right, float* out) {
    const int base = blockIdx.x * 512;
    // 每轮让同一 warp 的线程处理相邻元素。
    for (int offset = threadIdx.x; offset < 512; offset += blockDim.x) {
        const int pos = base + offset;
        out[pos] = left[pos] + right[pos];
    }
}
```

0 号块的 37 号线程依次处理 `37、165、293、421`。每个线程跨着走，但同一轮里 37 号和 38 号线程读的正好相邻。希望改成每个线程一次处理连续四个数，也可以显式选择向量类型并处理对齐条件。

这里已经做了分块。**传统 CUDA 也用 tile，只是程序员还要写出 tile 内的线程分工。** 需要让某个 lane 负责原子操作，或者把特定几个 warp 留给数据搬运时，这种控制力很有用。

### 2.2 Tile-based：分块坐标

cuTile Python 把同一次加法写成一个逻辑块的程序：

```python
import cuda.tile as ct
import cuda.tile.compilation as cc

@ct.kernel
def add(left, right, out, width: ct.Constant[int]):
    block = ct.bid(0)
    first = ct.load(left, index=(block,), shape=(width,))
    second = ct.load(right, index=(block,), shape=(width,))
    ct.store(out, index=(block,), tile=first + second)
```

令 `width=512`，逻辑网格为 `(16, 1, 1)`。`ct.bid(0)` 给出逻辑块在第 0 维的坐标。`ct.load` 的 `index` 是分块后的坐标，单位是 tile。块 2 读的是 `left[1024:1536]` 和 `right[1024:1536]`，写到输出的同一区间。

这里有两个容易混淆的词。**block 是一次程序执行，tile 是程序处理的多维数据。** 一次执行里有两个输入 tile、一个加法结果，甚至可以接着归约成一个标量。`shape=(512,)` 描述的是值的形状，没指定 512 个线程，也没要求先在共享内存里放下这 512 个数。

那 `threadIdx.x` 去了哪里？

## 3. cuTile 编译器

以下固定 cuTile Python **v1.9.0**，源码提交 `5fb1e5e`，用 `tileiras` **13.5.79** 对 `sm_90` 做 `-O3` 离线编译。下面的线程数、指令和资源用量来自编译产物，没有在 GPU 上测时间。

```text
@ct.kernel + KernelSignature
  ↓ get_function_hir
Python AST → HIR
  ↓ hir2ir + _transform_ir
cuTile Python 内部 IR
  ↓ generate_bytecode_for_kernel
CUDA Tile IR 字节码  →  tileirdisasm
  ↓ tileiras
cubin              →  cuobjdump / nvdisasm
```

### 3.1 函数与参数特化

`@ct.kernel` 记录函数、参数注解和编译选项。调用 `ct.launch` 时，运行时根据实参生成专用版本，也就是特化。需要即时编译（JIT）时，入口是 `kernel._compile`。离线导出走 `export_kernel`，调用者自己给出参数签名 `KernelSignature`。两条路径都会调用 `_compile.py` 的 `compile_tile`。

前端通过 `get_function_hir` 读取 Python 函数源码，解析成抽象语法树（AST），再构造保留控制流的高层中间表示（HIR）。`_IrKeeper.get_final_ir` 针对每份签名创建参数，再调用 `hir2ir`。`width` 在这一步和数组分道扬镳。看 `_create_parameter` 对常量的处理：

```python
if isinstance(constraint, ConstantConstraint):
    loosely_typed_const(constraint.value, result_var=var)
    return
```

传入的 `512` 已经成了编译期常量。后面编译 `ct.load` 时，即使不知道三个数组的实际地址，也知道每次加载的结果类型是 `tile<512xf32>`。改成 256，前端就得为不同的形状生成另一份程序。

### 3.2 从数组到 tile

`_ir/ops.py` 里，`ct.bid` 对应的 `TileBid.generate_bytecode` 取的是块坐标：

```python
return bc.encode_GetTileBlockIdOp(ctx.builder, res_typeid, res_typeid, res_typeid)[axis]
```

`ct.load` 对应的 `tile_load_impl` 先校验索引维数和常量形状，再由 `_tile_load_impl_inner` 调用 `_materialize_tiled_view`。决定怎样切数组的是这几行：

```python
tensor_view = _make_tensor_view(array)
if _use_strided_view(traversal_steps, tile_shape):
    return _make_strided_view(tensor_view, tile_shape, traversal_steps, order, padding_mode)

return _make_partition_view(tensor_view, tile_shape, order, padding_mode)
```

`tensor_view` 描述基址、形状和步长。本例没给额外的滑动步幅，走最后一行：把长度 8192、步长 1 的数组按 512 切成互不重叠的分区。到这里描述的还是地址关系，创建视图不会搬运数据。

随后前端建立 `TileLoad`，它的 `generate_bytecode` 调用 `bc.encode_LoadViewTkoOp`。用 `tileirdisasm` 解出字节码，可以看到第一个输入的分区和加载：

```text
%pview = make_partition_view %tview : partition_view<tile=(512), tensor_view<8192xf32, strides=[1]>>
%tile, %result_token = load_view_tko weak %pview[%blockId_x] token = %0 : partition_view<tile=(512), tensor_view<8192xf32, strides=[1]>>, tile<i32> -> tile<512xf32>, token
```

`%blockId_x` 选中分区，`%tile` 是读出的数据。旁边的 `token` 表示内存操作之间的依赖，不等于一次硬件屏障。本例的签名用 `alias_groups=()` 保证数组互不重叠。两次加载都接收初始的 `%0`，第二次加载不依赖第一次返回的 token。加法则必须等两个操作数都到齐：

```text
%1 = addf %tile, %tile_8  : tile<512xf32>
```

### 3.3 对齐信息的传播

为什么同一个 `addf` 会得到不同的线程分工？先只改一个条件：把三个数组的基址对齐保证从 4 字节提高到 16 字节。

`_compile.py` 的 `_transform_ir` 在生成字节码前做数据流分析。`_passes/dataflow_analysis.py` 的 `_get_array_predicates` 把参数约束记到基址上：

```python
ret = [DataPredicate(alias_set=alias_set_mapper(constraint.alias_groups),
                     div_by=constraint.base_addr_divisible_by,
                     may_alias_internally=constraint.may_alias_internally)]
```

`_passes/propagate_divby.py` 的 `_add_assume_divby` 接着提取能整除地址的 2 的幂：

```python
divisor = df_result[x.name].div_by
power_of_2_d = min(divisor & -divisor, MAX_DIVBY)
if power_of_2_d > 1:
    result_var = x.ctx.make_var_like(x)
    result_var.set_type(x.get_type())
    op = AssumeDivBy(divisor=power_of_2_d,
                     x=x,
                     result_vars=(result_var,), loc=loc)
    op_list.append(op)
    mapper.set_var(x, result_var)
```

条件成立就插入 `AssumeDivBy`，后续用到 `x` 的地方改用附带对齐信息的 `result_var`。将两份字节码反汇编后做 `diff`，除了入口符号名，只有三个基址的 `assume` 行不同。以第一个输入为例：

```text
-  %assume = assume div_by<4>, %arg0 : tile<ptr<f32>>
+  %assume = assume div_by<16>, %arg0 : tile<ptr<f32>>
```

这是调用者给编译器的保证，不会把内存重新对齐。即使原始分配满足 16 字节对齐，切片 `left[1:]` 的起始地址也多了 4 字节，不能再沿用原来的保证。

### 3.4 从字节码到机器码

`_get_bytecode` 逐个处理签名，把优化后的内部 IR 编码成 CUDA Tile IR 字节码。若请求的是 cubin 且没有命中缓存，`compile_cubin` 找到 `tileiras`，传入字节码路径、目标架构、优化级别和输出路径，最后执行：

```python
binary.run(args, flags, timeout_sec)
return fname_cubin
```

Tile IR 层可以消除公共子表达式，把不随循环变化的计算移到循环外。再往下，后端要决定用几个 warp、每个线程拿哪些值、用多宽的指令访存，以及何时需要线程间交换。公开的 Python 前端源码不能告诉我们这些候选方案如何打分。要知道它最终选了什么，得读 **cubin 里的启动约束和 GPU 机器指令（SASS）**。

## 4. 37 号元素的线程坐标

### 4.1 每块的线程数

只看 Python 启动代码，很容易误以为整块数据只有一个线程在算。`cext/tile_kernel.cpp` 中，普通 `cuda_tile_launch` 传入 `with_block=false`，参数解析走到：

```cpp
out->block = Grid{1, 1, 1};
```

这个 `1` 是 tile 启动接口传给驱动的值。用 `cuobjdump -elf` 查看两份加法 cubin，语言标记都是 `TILEIR`，要求的 CTA 尺寸 `EIATTR_REQNTID` 都是 `0x80 0x1 0x1`，即 **128 × 1 × 1 个线程，4 个 warp**。

三层分工现在可以连起来了：程序员给出 16 个逻辑块，每块处理 512 个数；这两份程序中，一个 CTA 就能处理一个逻辑块；硬件按线程号把每个 CTA 的 128 个线程编成 4 个 warp。至于每个线程拿到哪四个数，光做除法算不出来。

以下用 `block` 表示逻辑块号，`t` 表示 CTA 内的 `threadIdx.x`。两份程序都读了特殊寄存器 `SR_TID.X`。从这条指令开始追踪参与地址计算的寄存器，就能把 512 个位置逐一分给线程。下面的 SASS 摘自 `nvdisasm -c`，省略指令地址。

### 4.2 只保证 4 字节对齐

这份程序用 `S2R R3, SR_TID.X` 取线程号。在算出逻辑块号后，下面两条指令把它和线程号合并：

```text
IMAD.SHL.U32 R0, R0, 0x200, RZ ;
LOP3.LUT R3, R0, R3, RZ, 0xfc, !PT ;
```

`0x200` 是 512。`LOP3` 用一个 8 位常数描述三个输入的逐位逻辑运算。按输入 `A、B、C` 从 `000` 到 `111` 枚举八种组合，把输出依次放在第 0 到第 7 位。这样三个输入各自的真值表就是 `0xf0、0xcc、0xaa`。这里的 `0xfc = 0xf0 | 0xcc`，所以取前两个输入按位或。

`512 * block` 的低 9 位为零，`t` 最大只有 127，按位或在这里等于相加。再乘 `sizeof(float)`，就得到这个线程的首个字节偏移。

第一个输入有四条加载指令：

```text
LDG.E R0, desc[UR4][R2.64] ;
LDG.E R8, desc[UR4][R2.64+0x200] ;
LDG.E R10, desc[UR4][R2.64+0x400] ;
LDG.E R12, desc[UR4][R2.64+0x600] ;
```

注意这回 `0x200` 的单位是**字节**。从 512 字节换算成 `float` 是 128 个元素。另一个输入和输出也用同样的间隔，所以每个线程负责的下标为：

```text
pos = 512 * block + t + 128 * slot
slot = 0, 1, 2, 3
```

这恰好是前面那段 CUDA C++ 的写法。`out[37]` 由 0 号块的 **warp 1、lane 5** 写出。

### 4.3 保证 16 字节对齐

这次线程号进了 `R7`。把 `R0` 里的逻辑块号和它合并后，接连出现两次不同含义的乘 4：

```text
LEA R0, R0, R7, 0x7 ;
LDC.64 R6, c[0x0][0x230] ;
SHF.L.U32 R9, R0, 0x2, RZ ;
IMAD.WIDE.U32 R4, R9, 0x4, R4 ;
IMAD.WIDE.U32 R2, R9.reuse, 0x4, R2 ;
LDG.E.128 R16, desc[UR4][R4.64] ;
LDG.E.128 R12, desc[UR4][R2.64] ;
```

`LEA` 算出 `(block << 7) + t`，也就是全局第几个四元组。`SHF` 左移两位，把四元组编号变成首个元素的下标。两条 `IMAD.WIDE` 再分别把下标乘 4，换算成字节后加到两个输入的基址上。

`LDG.E.128` 的 128 指每个活跃线程加载 **128 位**，即连续 4 个 `float`。第一个输入落在 `R12` 到 `R15`，第二个在 `R16` 到 `R19`。接下来的指令直接说明了这些寄存器怎么用：

```text
FADD R15, R15, R19 ;
FADD R14, R14, R18 ;
FADD R13, R13, R17 ;
FADD R12, R12, R16 ;
STG.E.128 desc[UR4][R6.64], R12 ;
```

四次标量加法，一次宽写回。此时 `pos = 512 × block + 4 × t + slot`。把 37 除以 4，商 9 余 1。于是 `out[37]` 来自 **warp 0、lane 9** 的 `R13`，和 36、38、39 一起写回。

| 0 号块内的线程 | 4 字节对齐版 | 16 字节对齐版 |
| --- | --- | --- |
| 线程 0 | 0、128、256、384 | 0、1、2、3 |
| 线程 9 | 9、137、265、393 | 36、37、38、39 |
| 线程 37 | 37、165、293、421 | 148、149、150、151 |

两份程序每线程都算四个数，访存也都能合并。标量版的 warp 0 分四次读四段各 128 字节的数据，向量版的 warp 0 一次发出覆盖连续 512 字节的加载请求。一次发指令仍然要服务多个内存扇区。整个块每个输入都只读了 2048 字节，不能从加载指令少了四倍推断带宽或速度也提升四倍。

### 4.4 增加工作 warp

保持 16 字节对齐，给同一个 kernel 加上 `add.replace_hints(num_worker_warps=8)`。第三份 cubin 的 `EIATTR_REQNTID` 变成了 `0x100 0x1 0x1`。这次用了 256 个线程，`LEA` 的移位量从 7 变成 8，`SHF` 的移位量从 2 变成 1。首个下标变成 `512 × block + 2 × t`，`LDG.E.64` 每线程读两个相邻的数。`out[37]` 又换到线程 18，和 `out[36]` 打包。

| 编译条件 | 每 CTA 线程数 | 每线程寄存器数 | 每线程读一个输入 |
| --- | --- | --- | --- |
| 4 字节，默认 | 128 | 18 | 4 次 32 位 |
| 16 字节，默认 | 128 | 22 | 1 次 128 位 |
| 16 字节，8 个工作 warp | 256 | 12 | 1 次 64 位 |

`num_worker_warps` 是优化提示。若编译器另设负责异步搬运的 warp，实际 warp 总数还能更多。Tile IR 也允许多个 CTA 协作。表里的数只适用于这三份产物。

这就是编译器与硬件的分界：**编译器生成用线程号算地址的指令，硬件把 CTA 分配给 SM，调度 warp 执行这些指令。** 执行时无需再查一张“元素 37 属于谁”的表。

## 5. 转置中的跨 warp 交换

### 5.1 手写共享内存布局

加法里，一个线程从头到尾拿着同一组元素。把一张行优先的 `256 × 256` 矩阵转置到另一个数组，情况就变了。若每个线程读 `src[row, col]` 再直接写 `dst[col, row]`，相邻 lane 顺着一行读，却得隔着 256 个数写。

下面的 CUDA C++ 版本用 `dim3(8, 8)` 的网格和 `dim3(32, 4)` 的线程块。每块处理 `32 × 32` 个数，让读和写都沿着行走：

```cpp
__global__ void transpose_threads(const float* src, float* dst) {
    // 额外一列让按列读取时的 bank 步长变成 1。
    __shared__ float patch[32][33];
    const int col = threadIdx.x;
    const int top = blockIdx.y * 32;
    const int left = blockIdx.x * 32;
    for (int row = threadIdx.y; row < 32; row += 4)
        patch[row][col] = src[(top + row) * 256 + left + col];
    __syncthreads();
    for (int row = threadIdx.y; row < 32; row += 4)
        dst[(left + row) * 256 + top + col] = patch[col][row];
}
```

同一 warp 的 `col` 从 0 变到 31。第一个循环按行写入 `patch`，第二个循环按列读出，正好用上第 1 节算过的 33 列布局。读写同一位置的线程可能在不同的 warp，`__syncthreads()` 保证写完再读。把数组改成 32 列，结果仍然正确，但会重新引入 bank 冲突。去掉屏障，连结果都不再可靠。

### 5.2 从 permute 到屏障

cuTile 表达同样的转置，只要交换块坐标，再对块内数据转置。这里约定网格第 0 维对应行，第 1 维对应列：

```python
@ct.kernel
def transpose(src, dst):
    row, col = ct.bid(0), ct.bid(1)
    patch = ct.load(src, index=(row, col), shape=(32, 32))
    ct.store(dst, index=(col, row), tile=ct.transpose(patch))
```

只交换 `(row, col)` 会把整块搬到对角线另一边，块内的元素仍朝着原方向。`_ir/ops.py` 的 `transpose` 负责第二步：

```python
axes = list(range(ty.ndim))
axes[a0], axes[a1] = axes[a1], axes[a0]
return permute(x, axes)
```

这一步在 Tile IR 里只有 `%1 = permute %tile [1, 0]`。它没有规定用共享内存。实际编译后，加法的 `SHARED` 是 0，这个转置的 `SHARED` 却是 5120 字节。下面是连续的几条机器指令，从最后两次共享内存写开始：

```text
STS [R25+0x800], R18 ;
STS [R24+0x800], R19 ;
BAR.SYNC.DEFER_BLOCKING 0x0 ;
LDS.128 R8, [R26] ;
LDS.128 R12, [R15] ;
```

`STS` 把寄存器中的值写进共享内存，`BAR.SYNC` 等待块内线程，`LDS.128` 再按另一套地址读回来。能看出这里有数据交换，但还不能据此认定编译器也用了 `float[32][33]`。

### 5.3 从线程 42 到线程 73

以左上角的 tile 为例。这份 cubin 也是 128 个线程，每线程搬 8 个数。全局加载前，`R9` 是 `t >> 3`，`R14` 是 `(4 * t) & 0x1c`。看这两个寄存器怎样组成输入地址：

```text
IMAD R2, R9, 0x100, R14 ;
IMAD R11, R3, 0x100, R0 ;
IMAD.U32 R11, R11, 0x20, R2 ;
IMAD.WIDE.U32 R10, R11, 0x4, R4 ;
LDG.E.128 R4, desc[UR6][R10.64] ;
LDG.E.128 R16, desc[UR6][R10.64+0x4000] ;
```

`0x100` 是矩阵行跨度 256。一个线程读第 `t // 8` 行，从第 `4 × (t % 8)` 列起的四个数。第二条加载再跳 `0x4000` 字节，刚好跨 `16384 / (256 × 4) = 16` 行。

输出端的 `LEA R3, R3, R2, 0x5` 复用了 `R2` 里的块内偏移，两次写回同样相隔 `0x4000` 字节。于是输入和输出各自都按每行 8 个线程分工：

```text
STG.E.128 desc[UR6][R2.64], R4 ;
STG.E.128 desc[UR6][R2.64+0x4000], R8 ;
```

现在跟踪一个数：

```text
src[5, 9]   →  5 * 8 + 9 // 4 = 42
               warp 1, lane 10
                     ↓ STS
               shared memory
                     ↓ LDS
               warp 2, lane 9
dst[9, 5]   ←  9 * 8 + 5 // 4 = 73
```

同一个值由线程 42 读入，却由线程 73 写回。只用一次 warp 内的 shuffle 传不过去。也就是说，即便在同一个 kernel 里，问“这个元素属于哪个线程”也得说明是在读入时，还是在写回时。

共享内存的地址还有个细节。第一条 `STS [R23], R4` 用的 `R23` 来自：

```text
LOP3.LUT R23, R8, 0x70, R9, 0x78, !PT ;
```

此处寄存器已经改作他用，`R9` 是此时的 `R8 >> 3`。代入第 4.2 节的真值表，`0xf0 ^ (0xcc & 0xaa) = 0x78`，对应 `A ^ (B & C)`。所以写入地址是 `R8 ^ ((R8 >> 3) & 0x70)`。

以字节地址为例，原先 `0x000` 和 `0x080` 都在 bank 0。代入这个公式，前者不变，后者变成 `0x090`，落到 bank 4。编译器用异或重排地址（swizzle），和手写版每行多留一列的做法不同。要判断整段转置还剩多少 bank 冲突，还需检查各条指令的所有 lane 地址，或在 GPU 上采集计数器。

## 6. 选型与复现

### 6.1 控制粒度

对转置、分块矩阵乘、按行归约这类算子，算法通常先定好一块数据的形状、复用方式和运算顺序。用 cuTile，换一个分块大小，不必跟着重写 lane 拆分、共享内存布局和同步代码。代价是不能仅凭源代码预判寄存器压力，也不能假定不同版本的编译器会沿用同一套分工。

若算法本身就在规定线程间如何协作，例如一个 warp 共用一个任务队列，由选出的 lane 申请一批任务，再按活跃掩码把任务分下去，传统 CUDA 更直接。它能明确写出谁发起原子操作、谁参与 shuffle、在哪儿同步。代价是换线程块形状时，这些假设都得重查。

实际选型时，可以先问一句：**如果把一个元素从线程 37 换给线程 9，算法还成立吗？** 对向量加法当然成立。若正确性依赖某个 lane 的身份，就该把这层约束留在程序里。

### 6.2 离线实验

在 Linux x86-64、Python 3.12 环境里，把第 2.2 节的导入和 `add`、第 5.2 节的 `transpose` 放进 `probe.py`，再接上这段导出代码。只编译，不需要 GPU。

```python
def array(shape, strides, alignment):
    return cc.ArrayConstraint(
        ct.float32, len(shape), index_dtype=ct.int32,
        stride_lower_bound_incl=1, stride_constant=strides,
        shape_constant=shape, base_addr_divisible_by=alignment,
        alias_groups=(), may_alias_internally=False)

def export(kernel, params, name):
    signature = cc.KernelSignature(
        params, cc.CallingConvention.cutile_python_v2(), symbol=name)
    cc.export_kernel(kernel, [signature], name + ".tileirbc",
                     gpu_code="sm_90", output_format="tileir_bytecode")

for alignment in (4, 16):
    vector = array((8192,), (1,), alignment)
    export(add, [vector] * 3 + [512], f"add{alignment}")

aligned = array((8192,), (1,), 16)
export(add.replace_hints(num_worker_warps=8), [aligned] * 3 + [512], "add8w")
matrix = array((256, 256), (256, 1), 16)
export(transpose, [matrix, matrix], "transpose")
```

在独立虚拟环境中安装工具，导出字节码并反汇编：

```bash
python -m pip install 'cuda-tile[tileiras]==1.9.0' \
    nvidia-cuda-tileiras==13.5.79 nvidia-cuda-cuobjdump==13.5.76 \
    nvidia-cuda-nvdisasm==13.5.76
export PATH="$(python -c 'import sysconfig; print(sysconfig.get_path("purelib"))')/nvidia/cu13/bin:$PATH"
python probe.py
for name in add4 add16 add8w transpose; do
    tileirdisasm "$name.tileirbc" > "$name.ir"
    tileiras --gpu-name=sm_90 -O3 --remarks=all "$name.tileirbc" -o "$name.cubin"
    cuobjdump -elf "$name.cubin" | grep -A2 EIATTR_REQNTID
    cuobjdump -res-usage "$name.cubin"
    nvdisasm -c "$name.cubin" > "$name.sass"
done
```

先比较 `add4.ir` 和 `add16.ir`，忽略入口符号名。再看 `.sass` 里的 `SR_TID.X`，顺着寄存器找到 `LDG` 和 `STG`。试着只把两处加法签名里的 512 改成 128，保持 16 字节对齐。默认配置下，这套工具生成的每线程加载又变成了 32 位：128 个线程每人拿一个数，就分完了整个 tile。

## 参考资料

- [CUDA Programming Guide：线程块、warp 与 tile 编程](https://docs.nvidia.com/cuda/cuda-programming-guide/01-introduction/programming-model.html#warps-and-simt)
- [CUDA Best Practices Guide：全局内存合并访问](https://docs.nvidia.com/cuda/cuda-c-best-practices-guide/index.html#coalesced-access-to-global-memory)
- [CUDA Best Practices Guide：共享内存与 bank](https://docs.nvidia.com/cuda/cuda-c-best-practices-guide/index.html#shared-memory-and-memory-banks)
- [cuTile Python：离线编译、签名和参数约束](https://docs.nvidia.com/cuda/cutile-python/compilation.html)
- [cuTile Python v1.9.0：工作 warp、kernel 装饰器与 JIT 编译入口](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_execution.py#L86-L148)
- [离线导出调用 compile_tile](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/compilation/_export.py#L63-L87)
- [函数源码、AST 与 HIR](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_passes/ast2hir.py#L31-L85)
- [编译期常量参数](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_compile.py#L239-L245)
- [签名特化、HIR 转换与字节码生成](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_compile.py#L469-L532)
- [块坐标的编码](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_ir/ops.py#L661-L681)
- [张量视图与分区视图](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_ir/ops.py#L922-L944)
- [TileLoad 与 load_view_tko 的编码](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_ir/ops.py#L1013-L1065)
- [数据流分析与依赖处理顺序](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_compile.py#L113-L144)
- [数组基址的对齐约束](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_passes/dataflow_analysis.py#L122-L135)
- [AssumeDivBy 的插入条件](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_passes/propagate_divby.py#L42-L68)
- [调用 tileiras 生成 cubin](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_compile.py#L1066-L1102)
- [cuTile 的启动参数解析和普通 launch 入口](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/cext/tile_kernel.cpp#L5448-L5520)
- [向驱动提交启动配置](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/cext/tile_kernel.cpp#L4730-L4747)
- [从 transpose 到 permute](https://github.com/NVIDIA/cutile-python/blob/5fb1e5ef49280fbdbcf83056c233ac858fb72bdc/src/cuda/tile/_ir/ops.py#L3169-L3195)
- [CUDA Tile IR 13.5：优化流程与工作 warp 提示](https://docs.nvidia.com/cuda/tile-ir/13.5/sections/optimization_guide.html)
- [CUDA Binary Utilities：反汇编工具与 Hopper 指令](https://docs.nvidia.com/cuda/cuda-binary-utilities/index.html#hopper-instruction-set)
- [PTX ISA：三输入逻辑查找表的编码](https://docs.nvidia.com/cuda/parallel-thread-execution/index.html#logic-and-shift-instructions-lop3)
