---
title: "tiny-gpu 源码阅读：两个核、八个线程如何执行一次矩阵加法"
date: 2026-12-17T16:34:00+08:00
tags: ["GPU", "SystemVerilog", "SIMD", "计算机体系结构", "源码阅读"]
description: "从矩阵加法追踪 tiny-gpu 的线程块分派、指令执行和访存仲裁，用逐拍仿真解释为什么 8 个线程能结束，6 个却卡在 PC 0。"
---

跟着一条加载指令，看 tiny-gpu 怎样分派线程、并行计算、等待内存并写回结果。

把两个各有 8 个元素的数组相加，tiny-gpu 的两个核用了 178 个时钟周期。保留相同的程序和输入，只把线程数改成 6，跑到第 1,000 个周期，前四个结果已经写回，第二个核却还在反复执行第 0 条指令。

第 0 条是乘法，不读写数据内存。问题出在一个选择上：**四个线程各自算出下一条指令地址，核里的取指器听谁的？**

## 1. 顶层架构

分析对象是 Adam Majmudar 的 tiny-gpu，固定在 `master` 的 `02b6c2c`。`src/` 下有 12 个 SystemVerilog 文件。它实现了一台能执行整数计算内核的教学用 GPU，没有图形渲染管线。这里的线程块、线程编号和指令都是项目自己的定义，不需要 CUDA 运行时。

下面的寄存器传输级（RTL）代码按信号路径摘录或简写，保留源码信号名，省去外围模块、复位和无关分支。仿真从测试循环的第 0 拍开始编号，在每次上升沿后、信号稳定时采样。日志显示 `UPDATE` 时，核刚进入更新阶段，写回的新值要到下一拍才能看到。

### 1.1 硬件的复制粒度

`gpu.sv` 和 `core.sv` 各有一层 `generate` 循环。外层按 `NUM_CORES` 复制计算核，内层按 `THREADS_PER_BLOCK` 复制一组执行电路。下文把这组电路叫作一条 **lane**。线程是程序里的一份工作，lane 是实际执行它的硬件。

| 范围 | 默认配置 | 模块和职责 |
| --- | --- | --- |
| 整片 GPU | 1 套启动逻辑 | `dcr` 保存线程总数，`dispatch` 分派和回收线程块 |
| 两个核共享 | 2 个 `controller` 实例 | 一个连程序存储器，一个连数据存储器 |
| 每个 `core` | 1 条指令流 | `scheduler` 保存当前 PC，`fetcher` 取指，`decoder` 译码 |
| 每条 lane | 每核 4 套，全片 8 套 | `registers` 保存操作数，`alu` 计算，`lsu` 访存，`pc` 计算候选地址 |

一条 `ADD` 只需在核内译码一次。四个算术逻辑单元（ALU）收到相同的加法控制信号，却能从各自的寄存器读出四对不同的数。这就是这里的单指令多数据（SIMD）。两个核各有自己的调度器和程序计数器（PC），不必同时执行同一条指令。

`core.sv` 第 134 行的 `threads` 循环里，ALU 的端口连接最能说明哪些东西共享、哪些独立：

```systemverilog
.enable(i < thread_count),
.core_state(core_state),
.decoded_alu_arithmetic_mux(decoded_alu_arithmetic_mux),
.rs(rs[i]),
.rt(rt[i]),
.alu_out(alu_out[i])
```

圆括号左边是 ALU 的端口，里面是核接给它的信号。`core_state` 和运算选择信号没有下标，四个实例共用。`rs[i]`、`rt[i]` 和 `alu_out[i]` 则各有四份。`i` 是展开电路时就确定的编号，运行时变化的是 `thread_count`。把线程数从 8 改为 6 不会少生成两个 ALU，只会关掉第二个核里的两条 lane。

同样看连线，取指器只有一份 `current_pc` 输入，四个 `pc` 实例却各有一个 `next_pc[i]` 输出。**核里复制的是下一地址的计算逻辑，不是四套可以独立取指的前端。**

### 1.2 程序与数据存储器

默认配置下，两套存储器都用 8 位地址。程序空间有 256 个 **16 位指令字**，PC 加 1 就指向下一条指令。数据空间有 256 个 **8 位数据单元**，地址加 1 指向下一个字节。程序地址 6 和数据地址 6 互不相干。

`gpu` 顶层没有内置这两块存储器。仿真时，Python 里的两个 `Memory` 对象分别保存指令和数据。两个取指器共享 1 条程序读通道，8 个访存单元（LSU）共享 4 条数据通道。两边可以同时工作，各自内部仍要仲裁。

README 对缓存的描述不一致：架构部分标成 WIP，后文又提到一级缓存。这个提交的 `gpu.sv` 把取指器和访存单元分别接到两个控制器，路径上没有缓存实例。后面的周期数来自这条实际连线。

## 2. 从启动信号到线程编号

### 2.1 线程块的分派与回收

测试程序先复位，装入程序和输入数据，再用 `device_control_write_enable` 把线程数写进 `dcr` 的 8 位寄存器。`setup.py` 随后把 `start` 拉高并保持。`dispatch.sv` 只有在 `start` 为高时才继续分派和统计完成的块。只打一拍启动脉冲，核即使跑完，分派器也不会继续收尾。

两个地方都叫 `thread_count`，含义却不同。`gpu.sv` 将 DCR 输出的**启动总数**送给 `dispatch`，给第 `i` 个核接的则是 `.thread_count(core_thread_count[i])`，即**当前块内的有效数**。`dispatch.sv` 第 31 行和第 70 行附近把前者换算成后者：

```systemverilog
assign total_blocks =
    (thread_count + THREADS_PER_BLOCK - 1) / THREADS_PER_BLOCK;

// 以下在分派循环中，仅对刚复位且有任务的核执行
core_start[i] <= 1;
core_block_id[i] <= blocks_dispatched;
core_thread_count[i] <= (blocks_dispatched == total_blocks - 1)
    ? thread_count - (blocks_dispatched * THREADS_PER_BLOCK)
    : THREADS_PER_BLOCK;
blocks_dispatched = blocks_dispatched + 1;
```

6 个线程向上取整得到 2 块。核 0 拿到块 0 和 4 个线程，核 1 拿到块 1 和 `6 - 1 × 4 = 2` 个线程。若恰好有 8 个线程，最后一块的计数是 `8 - 1 × 4 = 4`。这里算的是剩余量，不能直接写成取余，否则整除时最后一块会拿到 0。

这里混用了两种赋值。非阻塞赋值 `<=` 在执行到这一行时采样右值，稍后才更新左边的寄存器；阻塞赋值 `=` 则让同一过程的后续语句立刻看到新值。核 0 先采样块号 0，计数器随即变成 1，核 1 因而采样到块号 1。如果仅把最后一行换成 `<=`，同一拍的两次循环都会读到旧计数 0，也都会安排把计数器写成 1。

在单独的副本中只改这一处，运行 6 线程的 `partial` 用例。第 12 拍核 0 和第 17 拍核 1 的日志都显示块号 0。两个核都算了前四项，地址 20、21 没有得到应有的 8、10。这个版本甚至会拉高 `done`，但结果断言失败了：分派器数到了两次完成，却没有检查完成的是不是两个不同的块。

一个核一次只处理一个块。`RET` 让调度器进入 `DONE`，此时核的完成信号会保持到复位。分派器用 `core_start[i] && core_done[i]` 判断是否该收回这个块，计数后撤销 `core_start[i]`，同时置位 `core_reset[i]`。即使下一拍仍能看到旧的 `core_done[i]`，也不会重复计数。核复位后，下一块又从 PC 0 开始。

`blocks_done == total_blocks` 的判断写在回收循环之前。因此最后一个块被计入 `blocks_done` 的那一拍还不会拉高顶层 `done`，要等下一次检查才行。重新启动另一个内核前也要复位，单独翻转 `start` 不会清空两个计数器。

用 12 个线程运行一个把全局编号写到同号地址的小程序，仿真中核 0 先后接到块 0 和块 2，核 1 接到块 1。最终地址 0 到 11 依次存着 0 到 11。块号跟着任务走，不等于物理核号。

### 2.2 一条指令，四份地址

每条 lane 有 16 个 8 位寄存器。普通指令只能写 R0 到 R12。R13 取当前块号，R14 是每块的硬件容量，R15 是生成这条 lane 时确定的局部编号。对应的汇编名是 `%blockIdx`、`%blockDim` 和 `%threadIdx`。

`registers.sv` 在复位时把 `THREADS_PER_BLOCK` 和 `THREAD_ID` 写进 R14、R15，运行时每拍给启用的 lane 刷新 R13。即使尾块只有两个线程，R14 仍然是 4。它是计算块起点的步长：块 1 从下标 4 开始，若误用有效数 2，块 1 会覆盖块 0 的结果。

回到原版的 8 线程矩阵加法。开头的两条指令先把 R13 和 R14 相乘写入 R0，再加上 R15。以核 1 上的块 1 为例，第一次写回后，四份 R0 都是 4；第二次写回后，分别为 4、5、6、7。

于是，块 1 的 lane 1 处理下标为 5 的元素。输入 A 和 B 的基址分别为 0 和 8，输出 C 的基址为 16。这个线程从地址 5、13 各读出 5，算出 10，最后写到地址 21。整个程序没有按核号选择数据的分支。

## 3. 核内的指令执行

### 3.1 取指与译码

调度器从 `IDLE` 进入 `FETCH` 后，取指器把共享的 `current_pc` 送到程序读端口，保持请求有效，等控制器返回指令字。取指器锁存指令，进入 `FETCHED`，调度器看到这个状态才进入 `DECODE`。在等待期间，指令寄存器里可能还是上一条指令，所以看仿真日志要把 PC、指令字和核状态放在一起看。

`fetcher.sv` 的 `FETCHING` 分支和 `scheduler.sv` 的 `FETCH` 分支分别位于两个时钟过程里：

```systemverilog
// fetcher.sv：锁存返回的指令字
if (mem_read_ready) begin
    fetcher_state <= FETCHED;
    instruction <= mem_read_data;
    mem_read_valid <= 0;
end

// scheduler.sv：看取指器的完成状态
if (fetcher_state == 3'b010) begin
    core_state <= DECODE;
end
```

在取指器采样到 `mem_read_ready` 的那个上升沿，调度器读到的还是 `FETCHING`。下一个上升沿它才读到 `FETCHED`。核进入 `DECODE` 后，译码器拿到的是已经稳定的指令字，取指器也可以退回 `IDLE`。两个状态机之间传递的是“这条指令已经锁存”，不是把外部 `ready` 直接当译码使能。

16 位指令的最高 4 位决定操作码。译码器在 `DECODE` 先清掉上一条指令的写寄存器、读写内存和分支控制信号，再根据操作码置位。不同指令复用剩下的 12 位。

| 指令 | 操作数从哪里来 | 结果去哪里 |
| --- | --- | --- |
| `ADD`、`SUB`、`MUL`、`DIV` | 位 7:4 和 3:0 指定两个源寄存器 | ALU 结果写入位 11:8 指定的寄存器 |
| `CONST` | 低 8 位立即数 | 直接写目标寄存器 |
| `LDR`、`STR` | 第一个源寄存器给地址，存储时第二个给数据 | 加载写目标寄存器，存储写外部内存 |
| `CMP`、`BRnzp` | 比较两个源寄存器；分支用位 11:9 作掩码 | 比较更新标志，分支命中时跳到低 8 位给出的绝对地址 |
| `NOP`、`RET` | 无数据操作数 | 前者顺序前进，后者结束整个块 |

比如 PC 6 的指令字是 `0x7440`。从高到低，`7` 选中 `LDR`，两个 `4` 分别指定目标 R4 和地址寄存器 R4。低四位仍会选中 R0 作为第二个源寄存器，但不影响加载地址和写回值。`decoder.sv` 第 115 行附近对加载和存储给出了两组不同的控制信号：

```systemverilog
LDR: begin
    decoded_reg_write_enable <= 1;
    decoded_reg_input_mux <= 2'b01;
    decoded_mem_read_enable <= 1;
end
STR: begin
    decoded_mem_write_enable <= 1;
end
```

`LDR` 同时要求 LSU 读内存、寄存器允许写入、写回端口选择 `01`。`STR` 只要求写内存。以 PC 11 的 `0x8076` 为例，位 11:8 虽然仍会被译成目标编号 0，但写回使能为 0，R0 不会被破坏。真正有用的两个字段是 R7 和 R6，分别提供地址和数据。

### 3.2 六个阶段的状态机

`scheduler.sv` 用一个 `core_state` 控制整个核。取指、译码之后，指令还要经过四个阶段：

1. `REQUEST`：寄存器文件把两个源值锁存到 `rs`、`rt`。如果是访存指令，LSU 同时进入准备请求的状态。
2. `WAIT`：检查所有 LSU。只要有一个还在准备请求或等响应，整个核就留在这里。算术指令也经过这个状态，只是不必等内存。
3. `EXECUTE`：ALU 做运算，每条 lane 的 `pc` 单元算出下一条指令的候选地址。ALU 结果只有 8 位，乘积超出的高位不会保留。
4. `UPDATE`：按译码结果选 ALU、加载结果或立即数写回。比较指令更新标志。除 `RET` 外，调度器此时更新共享 PC，再回到取指阶段。

这六个工作状态在 `core_state` 中依次编码为 1 到 6，0 是 `IDLE`，7 是 `DONE`。同样是数值 3，在核状态里是 `REQUEST`，在 LSU 的两位状态里却是 `DONE`。

这六个阶段没有把六条指令重叠起来。核 0 在第 12 拍处于第一条乘法的 `UPDATE`，第 13 拍才开始取下一条指令。同一时刻，核 1 刚拿到第一条乘法，进入译码。

![第 8 至 15 拍，核 0 完成第一条乘法并推进 PC，核 1 仍在执行第一条指令](two-cores.png)

图 1：两个核的实测时序。F、D、R、W、E、U 依次表示取指、译码、请求、等待、执行、更新。底行是共享程序存储器接口的读请求有效信号。

### 3.3 写回端口的选择

`registers.sv` 只在 `UPDATE` 阶段写回普通寄存器。即使译码器打开了写使能，目标编号也必须小于 13：

```systemverilog
if (decoded_reg_write_enable && decoded_rd_address < 13) begin
    case (decoded_reg_input_mux)
        ARITHMETIC: registers[decoded_rd_address] <= alu_out;
        MEMORY:     registers[decoded_rd_address] <= lsu_out;
        CONSTANT:   registers[decoded_rd_address] <= decoded_immediate;
    endcase
end
```

三种选择依次编码为 `00`、`01`、`10`。`alu.sv` 在 `EXECUTE` 看的是 lane 使能和 ALU 的选择信号，并不检查这条指令是不是 `LDR`。因此一次加载既可能有读回的数据，也可能有一个看上去很合理的算术结果。寄存器最终接纳哪一个，由前面译码时锁存的 `decoded_reg_input_mux` 决定。

原始输入有个不便观察的地方：A 和 B 在下标 5 的值都是 5。即使第二次加载没更新 `lsu_out`，旧值也恰好是 5。随文脚本的 `watch` 用例只把 `B[5]` 改成 37。这样，核 1 的 lane 1 执行 PC 8 的 `LDR R5, R5` 时，可以区分地址 13、上次读出的 5 和这次读出的 37。

| 采样拍 | PC / 核状态 | lane 1 上能看到什么 |
| --- | --- | --- |
| 112 | 8 / WAIT | `rs = 13`，R5 仍是地址 13，`lsu_out` 还是 5 |
| 120 | 8 / WAIT | `lsu_out` 变成 37，R5 仍是 13 |
| 122 | 8 / UPDATE | `alu_out = 18`，`lsu_out = 37`，R5 仍是 13 |
| 123 | 9 / FETCH | R5 变成 37，加载完成写回 |
| 133 | 9 / UPDATE | `alu_out = 42`，R6 仍是 0 |
| 134 | 10 / FETCH | R6 变成 42 |

第 122 拍的 **18 从哪来？** 指令字 `0x7550` 的低四位为 0，寄存器文件照常读出 `rt = R0 = 5`。译码器把 ALU 算术选择默认置为加法，所以它算出了 `13 + 5`。但 `LDR` 的写回选择是 `MEMORY`，这个 18 被丢弃。到 PC 9 的 `0x3645`，选择才换成 `ARITHMETIC`，把 `R4 + R5 = 5 + 37` 写进 R6。

PC 10 把输出地址 `16 + 5` 写进 R7。第 154 拍，PC 11 的 `STR` 让这条 lane 的 `mem_write_valid` 变成 1，`mem_write_address` 和 `mem_write_data` 分别为 21 和 42。这只是 LSU 发出请求的时刻，外部写完成还得等响应。

## 4. 一条 LDR 的往返路径

### 4.1 从寄存器到数据通道

回到 `LDR R4, R4`。`REQUEST` 这一拍，寄存器文件和 LSU 都在时钟上升沿更新。寄存器文件用非阻塞赋值更新 `rs`，LSU 此时若直接拿 `rs` 发请求，读到的还是旧值。因此 LSU 先从 `IDLE` 切到 `REQUESTING`，下一拍再把已经锁存的 `rs` 放上地址线，拉高 `valid`，进入 `WAITING`。

```systemverilog
// registers.sv：REQUEST 阶段
if (core_state == 3'b011) begin
    rs <= registers[decoded_rs_address];
    rt <= registers[decoded_rt_address];
end

// lsu.sv：读路径上的两个状态
REQUESTING: begin
    mem_read_valid <= 1;
    mem_read_address <= rs;
    lsu_state <= WAITING;
end
WAITING: begin
    if (mem_read_ready == 1) begin
        mem_read_valid <= 0;
        lsu_out <= mem_read_data;
        lsu_state <= DONE;
    end
end
```

`WAITING` 没有给 `ready = 0` 的情况写 `else`。这些信号是寄存器输出，没收到响应时，地址和 `valid` 会保持上一次的值。控制器即使晚几拍才有空，也能看到请求。收到响应后 LSU 留在 `DONE`，直到核进入 `UPDATE` 才回到 `IDLE`，不会因为译码器仍保持读使能就重复发起同一笔加载。

`gpu.sv` 把每个 LSU 编成一个请求方，编号为核号乘以每块容量，再加 lane 编号。核 0 对应 0 到 3，核 1 对应 4 到 7。这里的转接逻辑写在 `always @(posedge clk)` 里，请求往外走和响应往回走各经过一级寄存器。

```systemverilog
localparam lsu_index = i * THREADS_PER_BLOCK + j;
always @(posedge clk) begin
    lsu_read_valid[lsu_index] <= core_lsu_read_valid[j];
    lsu_read_address[lsu_index] <= core_lsu_read_address[j];
    core_lsu_read_ready[j] <= lsu_read_ready[lsu_index];
    core_lsu_read_data[j] <= lsu_read_data[lsu_index];
end
```

`lsu_index` 和程序里的全局线程编号看起来很像，前者却用**核号**，后者用**块号**。例如核 0 第二次接到块 2 时，lane 1 算出的全局线程编号是 9，物理请求方仍是 1。控制器只要把响应送回 1 号端口，不必知道这条 lane 正在算数组里的哪一项。

### 4.2 通道仲裁与响应路由

`controller.sv` 给每条通道各放一份状态和一个 `current_consumer`，后者记录响应要交给谁。默认有 8 个请求方，每个编号只需 3 位。4 条通道各存一个编号，另外共用一张 8 位的 `channel_serving_consumer` 占用表，每一位对应一个请求方。

空闲通道从编号 0 开始找第一个有效、尚未被服务的请求方。选中后立即用阻塞赋值标记占用，后面的通道在同一拍就能看到这个标记，继续找别的请求。每个请求方先检查读再检查写，**并非所有读请求都排在所有写请求前面**。这也是固定扫描顺序，不是轮询仲裁。

`controller.sv` 第 68 行起有两层过程循环。外层的 `i` 遍历物理通道，内层的 `j` 遍历请求方。它们和上一段 `gpu.sv` 里表示核与 lane 的 `i`、`j` 不是同一组编号。下面只保留空闲通道挑选读请求的分支：

```systemverilog
for (int j = 0; j < NUM_CONSUMERS; j = j + 1) begin
    if (consumer_read_valid[j] && !channel_serving_consumer[j]) begin
        channel_serving_consumer[j] = 1;
        current_consumer[i] <= j;
        mem_read_valid[i] <= 1;
        mem_read_address[i] <= consumer_read_address[j];
        controller_state[i] <= READ_WAITING;
        break;
    end
end
```

`break` 只保证**一条通道选一个请求**，挡不住下一条通道也从请求方 0 开始找。位图保证的是另一个方向：**同一请求不能被两条通道同时接走**。最后，`current_consumer[i]` 记住这次选中了谁。等数据回来时，控制器按这个编号写 `consumer_read_data` 和 `consumer_read_ready`，不会重新仲裁。

控制器发出读请求后进入 `READ_WAITING`。外部 `ready` 到来时，它撤掉外部请求，把数据和完成信号交给记录的请求方，再进入 `READ_RELAYING`。直到请求方撤掉 `valid`，通道才清除占用标记并回到 `IDLE`。写请求走对应的两级状态，但不返回读数据。

### 4.3 八拍等待花在哪里

下图取自原版矩阵加法，跟踪核 0 的 lane 0 在 PC 6 的第一次加载。横轴沿用测试从 0 开始的周期编号，每列是该拍信号稳定后的采样值。

![加载请求从 LSU 经过顶层寄存器到外部内存，完成信号沿相反方向返回，核在第 84 拍进入执行](load-handshake.png)

图 2：LSU 是核内端口，GPU 是控制器面向核的一侧，MEM 是外部端口。三条 `valid` 和三条 `ready` 分别取对应端口的第 0 位。

第 77 拍，LSU 拉高 `valid`。第 78 拍，顶层寄存器把请求送到控制器。第 79 拍，四条外部通道同时请求地址 0、1、2、3。第 80 拍，测试内存已经给出 `ready`。

但核还不能写回。第 81 拍，控制器把 `ready` 交给请求方；第 82 拍，信号经过顶层寄存器回到 LSU；第 83 拍，LSU 锁存数据、撤掉 `valid` 并进入 `DONE`。调度器看到四条 lane 都结束后，第 84 拍才进入 `EXECUTE`，第 85 拍进入 `UPDATE`。

所以第 76 到 83 拍的 8 拍 `WAIT` 包含发请求、仲裁、转接和确认。把它直接记作外部内存的读延迟，会把核和控制器的时间也算进去。

### 4.4 一条慢请求的影响范围

如果外部存储器只拖慢一条通道，先拿到数据的三条 lane 能先执行下一条指令吗？`scheduler.sv` 在 `WAIT` 里检查的是每个 LSU 的状态，而不是外部端口上有几位 `ready`。下面按 `sv2v` 转换后的执行顺序，把等待标志的清零单独列出来：

```systemverilog
any_lsu_waiting = 1'b0;
for (int i = 0; i < THREADS_PER_BLOCK; i++) begin
    if (lsu_state[i] == 2'b01 || lsu_state[i] == 2'b10) begin
        any_lsu_waiting = 1'b1;
        break;
    end
end
if (!any_lsu_waiting) begin
    core_state <= EXECUTE;
end
```

`01` 是 `REQUESTING`，`10` 是 `WAITING`。停用的 lane 保持 `00`，已经拿到数据的 lane 处在 `11`，两者都不阻塞。只要有一条 lane 还在准备或等待请求，取指器就不会替这个核取下一条指令。

`probe.py` 的 `skew` 用例仍用原来的 8 个线程和 4 条数据通道，只把第一次读 `A[1]` 的确认推迟 12 拍。测试在 `Memory.run()` 之后、`ReadOnly()` 采样之前调用下面的函数。它保留测试内存原来的约定：没有被延迟的有效读都立即应答。

```python
def hold_address_one(dut, remaining):
    valid = int(dut.data_mem_read_valid.value)
    addresses = int(dut.data_mem_read_address.value)
    for channel in range(len(dut.data_mem_read_valid)):
        address = (addresses >> (8 * channel)) & 0xff
        if valid & (1 << channel) and address == 1:
            dut.data_mem_read_ready.value = valid & ~(1 << channel)
            return remaining - 1
    return remaining
```

这个循环按 8 位切出每条通道的地址，命中地址 1 才扣掉一拍延迟；`remaining` 减到 0 后，测试不再调用它。第 80 拍原本是 `valid = 1111`、`ready = 1111`，现在 `ready` 变成 `1101`。第 83 拍核 0 的四个 LSU 按 lane 0 到 3 排列为 `[3, 2, 3, 3]`。三条已经完成，只有 lane 1 在等，核 0 整体仍处于 `WAIT`。

**核停住了，空闲的内存通道却可以接别的核的请求。** 第 86 拍，四个通道的 `current_consumer` 按通道 0 到 3 排列为 `[4, 1, 5, 6]`。通道 1 还在服务核 0，其余三条已经转给核 1。于是核 1 的 lane 1，也就是请求方 5，这次走的是通道 2。通道号和 lane 号没有固定对应关系。

第 90 拍核 1 的 LSU 状态是 `[3, 3, 3, 2]`，最后一个请求方 7 还在等。第 93 拍通道 0 接走它。第 95 拍核 0 的四条 lane 全部完成，核 1 要等到第 97 拍。`current_consumer` 在通道空闲时也可能保留旧编号，判断它是否还在工作要结合通道状态或 `valid`，不能光看编号。

| 观测点 | 原版加法 | 只延迟 A[1] |
| --- | ---: | ---: |
| 核 0 在 PC 6 的 WAIT | 第 76～83 拍 | 第 76～95 拍 |
| 核 1 在 PC 6 的 WAIT | 第 81～90 拍 | 第 81～97 拍 |
| 核 1 全程的 FETCH | 83 拍 | 86 拍 |
| 核 1 全程的 WAIT | 38 拍 | 46 拍 |
| 内核完成 | 178 拍 | 189 拍 |

为什么局部多等 12 拍，总时间只多了 11 拍？两次都是核 1 最后完成。它的三次访存等待从 `10、9、9` 变成 `17、10、9`，合计多 8 拍。其余 10 条指令各经过 1 拍 `WAIT`，所以整段程序的 `WAIT` 从 38 拍增至 46 拍。

另外 3 拍花在取 PC 7 的指令上。原来两核分别在第 86、93 拍开始取指，错开 7 拍，各用 6 拍。慢读使核 0 推迟 12 拍，核 1 只推迟 7 拍。现在它们分别在第 98、100 拍开始取指，只错开 2 拍。共用的程序通道还在服务核 0，核 1 从第 100 拍等到第 108 拍，取指用了 9 拍。其余取指合计不变，整段程序多了 `8 + 3 = 11` 拍。

## 5. 矩阵运算的周期账

### 5.1 矩阵加法与通道数

原版 `test_matadd.py` 的两组输入都是 0 到 7。每个核执行 13 条指令，PC 6 和 8 各加载一次，PC 9 相加，PC 11 存储，PC 12 返回。默认配置下，输出地址 16 到 23 依次为 `0, 2, 4, 6, 8, 10, 12, 14`。

固定两个核、每核四条 lane、程序和输入，用 Icarus 的顶层参数覆盖分别改变程序通道数和数据通道数。测试内存的端口数跟着改，响应逻辑不变。下表是从仓库测试循环开始到观察到 `done` 的总周期数，8 组输出都逐项核对过。

| 数据通道数 | 1 条程序通道 | 2 条程序通道 |
| --- | ---: | ---: |
| 1 | 266 | 266 |
| 2 | 206 | 204 |
| 4 | 178 | 176 |
| 8 | 174 | 169 |

为什么保留 1 条程序通道时，把数据通道从 4 条加到 8 条，只省了 4 拍？先看默认配置。核 0 在第 79 拍发出第一批读请求。虽然第 80 拍内存就给出了响应，但通道还得等核 0 撤销请求，第 86 拍才能发出核 1 的请求。两批请求相隔 7 拍。

两核第一次取指就错开了 5 拍。到 PC 6，它们分别在第 76、81 拍进入 `WAIT`，核 1 只需多等 `7 - 5 = 2` 拍。到 PC 8 和 11，两个核进入 `WAIT` 的时间各相差 6 拍，所以核 1 每次只多等 1 拍。换成 8 条通道后，核 1 可以直接用另外四条通道，第一次读请求在第 84 拍就能发出。

分别统计 PC 6、8、11 停在 `WAIT` 的拍数，核 0 两种配置都是 `8、8、8`。最后完成的核 1 则从 `10、9、9` 变成 `8、8、8`。三次等待正好少了 **2 + 1 + 1 = 4 拍**。再加通道也消不掉每条指令自身的状态转换。

### 5.2 矩阵乘法与重复读取

`test_matmul.py` 只启动 4 个线程，恰好占一个核。两个输入矩阵都是 `[[1, 2], [3, 4]]`。每个线程负责输出的一个元素，用全局编号整除 2 得到行号，再从全局编号中减去行号乘以 2，得到列号。

以线程 1 为例，它计算第 0 行、第 1 列。第一轮读地址 0 和 5，得到 `1 × 2`；第二轮读地址 1 和 7，得到 `2 × 4`。R8 累加得到 10，最后写到地址 9。四条 lane 的结果在地址 8 到 11，依次为 `7, 10, 15, 22`。

这里没有专用的矩阵乘法单元。`test_matmul.py` 把内积拆成普通整数指令。R6、R7 保存行列号，R9 是循环变量 `k`。PC 12～15 在 R10 里算 `2 × R6 + R9 + baseA`，再用加载值覆盖这个地址。PC 16～19 对 R11 做同样的事，地址换成 `2 × R9 + R7 + baseB`。接下来的五条指令完成乘加和循环控制：

| PC | 指令字 | 执行效果 |
| --- | --- | --- |
| 20 | `0x5CAB` | R12 取 R10 与 R11 的乘积低 8 位 |
| 21 | `0x388C` | `ADD R8, R8, R12`，将乘积加到累加器 |
| 22 | `0x3991` | `ADD R9, R9, R1`，用 R1 里的 1 递增 k |
| 23 | `0x2092` | `CMP R9, R2`，比较 k 和内积长度 2 |
| 24 | `0x180C` | `BRn` 检查标志，命中就回到 PC 12 |

PC 21 的 R8 既是源又是目的。和加载覆盖地址寄存器一样，先在 `REQUEST` 锁存旧值，再在 `UPDATE` 覆盖它。因此线程 1 的 R8 先从 0 变成 2，再从 2 变成 10。乘积和累加器都只有 8 位，输入变大时，这段内核不会保留高位。

第一轮，四条数据通道读取 A 的地址是 `0, 0, 2, 2`，读取 B 的地址是 `4, 5, 4, 5`。控制器按请求方编号去重，不按地址去重。两个线程读同一个地址，仍然占两条通道。连续地址也没有合并成一次宽读。

乘法程序有 28 个指令字，PC 12 到 24 的 13 条指令执行两次，共执行 41 条。单核独占程序通道时，41 次取指共 246 拍；其余五个阶段每条先算 1 拍；4 次加载和 1 次存储各多等 7 拍。加上测试循环里启动、收尾的 5 拍，正好是 `246 + 41 × 5 + 5 × 7 + 5 = 491` 拍。

## 6. 同一个 PC 的两个边界条件

### 6.1 不满四个线程的尾块

6 个线程分成两块，分派器给第二块写入的有效线程数确实是 2。`core.sv` 用 `i < thread_count` 使能每条 lane 的寄存器、ALU、LSU 和 PC 单元。前两条 lane 在执行，后两条停在复位值。

问题出在 `scheduler.sv` 第 104 行。对于非 `RET` 指令，调度器固定用 `next_pc[THREADS_PER_BLOCK-1]` 更新 `current_pc`。默认永远取 lane 3。第二块执行完第一条乘法时，四个候选地址是 `[1, 1, 0, 0]`，选中的恰好是一个没工作的单元。于是下一次又去取地址 0。

把 `pc.sv` 的顺序执行路径和 `scheduler.sv` 的非返回路径放在一起，能看到缺的是哪一个条件：

```systemverilog
// pc.sv：每条 lane 的候选值，复位时为 0
if (reset)
    next_pc <= 0;
else if (enable && core_state == 3'b101 && !decoded_pc_mux)
    next_pc <= current_pc + 1;

// scheduler.sv：每个核只提交一个候选值
if (core_state == UPDATE && !decoded_ret)
    current_pc <= next_pc[THREADS_PER_BLOCK-1];
```

上半段按 `enable` 决定哪些 lane 更新候选值，下半段没有检查被选中的 lane 是否启用。它也没有像 `WAIT` 那样扫描所有 lane。这个问题不需要遇到条件分支就会触发。

去掉所有访存和乘法，只留下 `CONST R0, 42` 和 `RET`，启动三个线程，照样能复现。第 13 拍，活动线程的 R0 已经是 42，PC 却仍为 0。

![三个线程时，原版选停用的 lane 3，PC 停在 0；对照版选活动的 lane 0，PC 前进到 1](tail-pc.png)

图 3：上三行是原版信号；下两行分别是原版选 lane 3 和对照版选 lane 0 的共享 PC。两次仿真使用相同输入。

在单独的源码副本中，只把共享 PC 的来源改为 `next_pc[0]`。非空块一定启用 lane 0。两条指令的小程序从 1,000 拍内未结束变成 27 拍结束；6 线程加法在 178 拍结束，前六个输出为 `0, 2, 4, 6, 8, 10`。这项对照只解决了选到停用 lane 的问题。

### 6.2 分支分歧与比较标志

即使四条 lane 都启用，也可能给出不同的下一条地址。要判断是哪条 lane 选错了路，得先弄清楚分支到底在检查什么。矩阵乘法在 PC 23 比较循环计数 `k` 和 2，PC 24 用 `BRn` 跳回 12。示例跑对了，但 `BRn` 真能判断小于吗？

```systemverilog
// alu.sv：CMP 的结果
alu_out_reg <= {5'b0, (rs - rt > 0),
                      (rs - rt == 0),
                      (rs - rt < 0)};

// pc.sv：分支路径，nzp 是前一条 CMP 保存的标志
if ((nzp & decoded_nzp) != 3'b0)
    next_pc <= decoded_immediate;
else
    next_pc <= current_pc + 1;
```

PC 24 的指令字 `0x180C` 拆开后，位 11:9 是 `100`，低 8 位是 `0x0C`。所以跳转成功时直接装入十进制 12，不是从 24 再往前或往后数 12 条。

`alu.sv` 把无符号的 `rs - rt` 分别与 0 做大于、等于、小于比较，按这个顺序放进结果的位 2、1、0。`pc.sv` 在 `UPDATE` 保存这三位，遇到分支时与指令掩码按位与，结果非零就跳转。`BRn` 检查的是最高位，也就是这里的“大于零”。而无符号减法下溢会回绕，差不会成为负数。

单独驱动经 `sv2v` 转换的 ALU，遍历两个 8 位输入的全部 65,536 种组合，256 对相等输入给出 `010`，其余 65,280 对全是 `100`。`1` 和 `2` 比，结果是 `100`；`3` 和 `2` 比，结果仍是 `100`。

**这个版本的 `BRn` 在上述比较后判断的是不等，而不是小于。** 矩阵乘法恰好只依次比较 `1` 和 `2`、`2` 和 `2`。第一次跳，第二次退出。在这两个输入上，小于和不等的答案相同，所以结果断言没有暴露问题。

再看 `branch` 用例。四条 lane 各自比较局部编号和常数 1，得到 `[100, 010, 100, 100]`。PC 2 的分支掩码是 `100`、目标为 4，所以四个候选地址是 `[4, 3, 4, 4]`。核采纳 lane 3 的地址，直接跳到 PC 4 的 `RET`，lane 1 本来要在 PC 3 执行的 `CONST R1, 42` 就被跳过了。

换成 lane 0 仍然会跳到 4。尾块的问题是选中了停用的 lane，分支分歧的问题则是两条路径上都有活动的 lane。要执行完两条路径，调度器还得记录每条路径对应的活动线程和待执行的 PC，当前设计只保存了一个 `current_pc`。

## 7. 仿真复现

本次使用 Python 3.10、cocotb 1.9.2、sv2v 0.0.13 和 Icarus Verilog 11.0。仓库的 Makefile 先把 SystemVerilog 转成 Verilog，再用 Icarus 编译，最后由 cocotb 驱动时钟和外部存储器。这里测的是这套模型的周期数，不能据此推算芯片频率或实际显存带宽。

激活安装了 cocotb 的 Python 环境，确保 `make`、`sv2v`、`iverilog`、`vvp` 和 `cocotb-config` 都在 `PATH` 中。在指定提交的仓库根目录运行原始测试，日志在 `test/logs/`。两个 Python 文件里的测试函数都叫 `test_matadd`，区分它们要看测试模块名。

```bash
mkdir -p build test/logs
make test_matadd && make test_matmul
```

把文末两个实验附件放到 tiny-gpu 仓库根目录，与 `Makefile` 并列。`probe.py` 的 `RESULT` 行依次给出用例名、程序通道数、数据通道数、周期数和完成状态。`tail`、`partial` 最多采样 1,000 拍，`done 0` 表示没有完成。`cmp_probe.sv` 单独穷举比较指令。

```bash
make compile && python3 probe.py
iverilog -g2012 -s cmp_probe -o build/cmp.vvp build/alu.v cmp_probe.sv
vvp build/cmp.vvp
```

`WATCH` 行只跟踪核 1 的 lane 1，`R4:R7` 按寄存器编号递增排列。`LOAD skew` 行里的 `lsu` 按 lane 编号排列，`owners` 按物理通道编号排列，`ext_valid` 和 `ext_ready` 则把通道 0 放在最右边。`FIRST_LOAD_WAIT` 给出两核第一次加载的等待区间，`CORE` 汇总各核的取指和等待拍数，`FETCH_PC7` 列出 PC 7 对应的每一拍取指记录。

要复现图 3 的对照，在另一份检出中只替换 `scheduler.sv` 第 104 行右侧的数组下标为 `0`，重新运行 `make compile` 和 `python3 probe.py`。对照两次 `tail` 的 `UPDATE` 和 `RESULT`，就能区分“某条 lane 已经写回”和“整个核已经前进”。

## 参考资料

- [Adam Majmudar：tiny-gpu，本文使用的源码版本与架构说明](https://github.com/adam-maj/tiny-gpu/tree/02b6c2ce223f606051a6d3a35ca942fbb1dffde2)
- [顶层连线与 LSU 转接](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/gpu.sv#L76)；[块分派与回收](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/dispatch.sv#L29)
- [计算核与 lane 使能](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/core.sv#L134)；[调度器与 PC 选择](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/scheduler.sv#L97)
- [线程总数寄存器](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/dcr.sv#L16)；[取指状态机](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/fetcher.sv#L39)；[指令字段与控制信号](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/decoder.sv#L64)
- [寄存器读写和写回选择](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/registers.sv#L66)；[LSU 顶层转接寄存器](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/gpu.sv#L171)；[调度器的等待条件](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/scheduler.sv#L77)
- [访存单元](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/lsu.sv#L49)；[通道仲裁与响应](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/controller.sv#L67)
- [ALU 的比较逻辑](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/alu.sv#L39)；[分支判断](https://github.com/adam-maj/tiny-gpu/blob/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/src/pc.sv#L41)；[上游关于比较标志的讨论](https://github.com/adam-maj/tiny-gpu/pull/53)
- [原始矩阵测试和外部存储器模型](https://github.com/adam-maj/tiny-gpu/tree/02b6c2ce223f606051a6d3a35ca942fbb1dffde2/test)
- 本文实验附件：[通道与控制流实验 probe.py](https://yangyang233333.github.io/posts/tiny-gpu-architecture/probe.py)；[ALU 比较穷举 cmp_probe.sv](https://yangyang233333.github.io/posts/tiny-gpu-architecture/cmp_probe.sv)
