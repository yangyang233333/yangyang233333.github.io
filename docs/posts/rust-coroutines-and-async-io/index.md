---
title: "Rust 协程与异步 I/O"
date: 2026-12-12
tags: ["Rust", "C++20", "Tokio", "异步 I/O", "Linux"]
description: "拆解 Rust 无栈协程的状态机、Tokio 调度与 Linux TCP 分段读，并对比 C++20 的协程设计方案与取舍。"
---

拆解 Rust 协程状态机、Tokio 调度与 TCP 分段读，并对比 C++20 协程设计取舍。

## 1. Rust 无栈协程 {#1-rust}

一个函数跑到一半把控制权还给调用者，下次继续时靠什么知道该从哪一句接着跑？Rust 的做法是把续跑所需的局部状态收进编译器生成的 `Future`，而不是为每个协程维护一条独立线程栈。下文所说的「协程」，指稳定版 Rust 的 `async fn` 和 `async` 块生成的可挂起计算，不是 Tokio 包装出来的任务对象。

### 1.1 调用与执行 {#1-async-fn-future}

调用 `async fn` 时，参数表达式照常求值并被捕获进返回的 `Future`，但函数体一行都不会运行。以 `compute(6)` 为例，调用它只会拿到一个实现 `Future<Output = u32>` 的值；直到外部第一次调用 `poll`，函数体才开始计算局部变量、打印日志或走到第一个 `.await`。

`poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output>` 是执行器与 `Future` 的交界。单次 `poll` 可能跑过零个、一个或多个 `.await`，最终只返回两种结果：`Ready(value)` 表示计算完成，`Pending` 表示这次先推进到这里。**写了 `.await` 不等于一定会挂起。**

### 1.2 挂起与恢复 {#2-pollwaker-pin}

执行到 `expr.await` 时，父 Future 先经由 `IntoFuture` 拿到子 Future，再在本次 `poll` 中带着同一个 `Context` 去 `poll` 它。只要子 Future 当场返回 `Ready`，父 Future 就直接取出值继续往下跑，不会让出线程。

如果子 Future 返回 `Pending`，父 Future 会记录当前停在哪个 `.await`，保留后续还要用到的局部变量和子 Future，自己也返回 `Pending`。外层若还有 `.await`，这个 `Pending` 会一路向外传播，直到控制权回到执行器，此时刚才那一层层 `poll` 调用帧已经全部退出。

下一次 `poll` 是一次全新的函数调用。入口根据保存的状态标签直接分支到上次挂起的位置，**先继续 poll 原来的子 Future**。子 Future 仍可能再次返回 `Pending`；只有它交出 `Ready`，控制流才会越过那句 `.await`。这既不是切回旧的线程栈，也不是重跑函数开头或重新求值 `expr`。

### 1.3 无栈状态机 {#stackless-state-machine}

下面这个例子只依赖标准库，不引入 Tokio。`pause_once` 第一次被 `poll` 返回 `Pending`，第二次返回 `Ready(())`；`compute` 在 A、B 两处挂起点各等待一次。`poll_fn` 把闭包包装成 `Future`，闭包借用的 `first` 用来记住当前这次 `pause_once` 是否已经让出过。示例中的 `pin!` 与 `Waker` 细节会在 1.4 和 1.5 节展开；`pause_once` 里调用 `wake_by_ref()` 是为了遵守「返回 `Pending` 前安排唤醒」的 `Future` 约定。

```rust
use std::future::{Future, poll_fn};
use std::pin::pin;
use std::task::{Context, Poll, Waker};

async fn pause_once() {
    let mut first = true;
    poll_fn(|cx| {
        if std::mem::take(&mut first) {
            // 仅为演示：本轮让出，下轮就能继续。
            cx.waker().wake_by_ref();
            Poll::Pending
        } else {
            Poll::Ready(())
        }
    })
    .await;
}

async fn compute(input: u32) -> u32 {
    let right = {
        let left = input + 1;
        println!("start: {left}");
        pause_once().await; // 挂起点 A
        left * 2
    };
    println!("after A: {right}");
    pause_once().await; // 挂起点 B
    println!("after B");
    right + 1
}

fn main() {
    let mut future = pin!(compute(6));
    println!("created");
    // 调用方知道一共要 poll 三次，不等真正的唤醒。
    let mut cx = Context::from_waker(Waker::noop());
    for (i, expected) in [Poll::Pending, Poll::Pending, Poll::Ready(15)]
        .into_iter()
        .enumerate()
    {
        let result = future.as_mut().poll(&mut cx);
        println!("poll #{}: {result:?}", i + 1);
        assert_eq!(result, expected);
    }
}
```

保存为 `coroutine.rs`，使用支持 Rust 2024 edition 的工具链（`rustc 1.85+`）运行 `rustc --edition=2024 coroutine.rs && ./coroutine`。这里用空实现的 `Waker::noop()`，由 `main` 手动发起三次 `poll`；真实运行时不会预先假定一个 Future 几次能结束。

```text
created
start: 7
poll #1: Pending
after A: 14
poll #2: Pending
after B
poll #3: Ready(15)
```

| 状态 | 需要保留的值 | 下一次 `poll` 做什么 |
| --- | --- | --- |
| 刚创建 | `input` | 执行函数开头，创建 A 的子 Future |
| 停在 A | `left` 与 A 的子 Future | 再 poll A；若完成，同一轮算出 `right` 并走到 B |
| 停在 B | `right` 与 B 的子 Future | 再 poll B；若完成，返回 `right + 1` |
| 已完成 | 不再保留恢复状态 | 调用方不应再 poll |

`left` 只在挂起点 A 之后用来计算 `right`，停在 B 时已离开作用域，不必继续占着状态机空间。这就是编译器把 `async fn` 降低成近似枚举状态机的含义：各挂起点只保留跨过该点仍然存活的值，没有为每个协程单独切一块固定大小的栈。

对比有栈协程（如 goroutine 或传统 fiber），有栈方案为每个协程保留独立调用栈，挂起时切换寄存器和栈指针，旧调用帧原样留在协程栈里。Rust 的无栈模型始终借用当前 OS 线程的栈运行，直接 `.await` 子 Future 只是把子状态机内联进父状态机，不要求另起任务，也不必额外做一次堆分配。

这也决定了普通同步函数无法在深层调用里突然让出：它的栈帧没有被改造成可恢复状态。把 `std::thread::sleep` 写进 `async fn`，睡死的依然是当前执行 `poll` 的工作线程。

### 1.4 `Pin` 与挂起状态的地址 {#pin-address}

在 `pause_once` 里，`poll_fn` 闭包借用了局部变量 `first`。第一次挂起后，生成的 `Future` 同时持有 `first` 和借用它的闭包，构成了自引用结构。一旦整个 `Future` 在内存中被移动，内部指针就会悬空，指向已经失效的旧地址。

`poll` 的接收者因此设计为 `Pin<&mut Self>`，而不是允许调用方随意 `mem::swap` 的 `&mut Self`。对不实现 `Unpin`（即 `!Unpin`）的类型，一旦被 `Pin` 固定，安全代码就不能再搬走它的底层内存；实现 `Unpin` 的类型不受地址限制。

固定地址不等于必须分配在堆上。上面的示例用 `pin!` 把 Future 直接固定在当前栈帧里；堆上的 `Pin<Box<F>>` 移动的只是指针本身，`F` 所在地址没变。Tokio 把任务换到另一个 worker 线程再 `poll` 时，换的是执行线程，堆上 `Future` 的地址同样保持不动。

### 1.5 `Waker` 与再次 `poll` {#waker-contract}

状态机只解决了「下次从哪里接着跑」，还没解决「什么时候值得再试一次」。`Future` 返回 `Pending` 时，必须确保外部条件具备后有人通知调用方，通常做法是把本次 `Context` 里的 `Waker` 存进等待队列或 I/O 注册表。如果后续 `poll` 传入了新的 `Waker`，应覆盖旧值，只保留最近一次的唤醒句柄。

`Waker::wake` 只负责请求执行器重新安排一次 `poll`，既不传递业务返回值，也不在当前调用栈上直接执行 `.await` 后面的代码。多次唤醒可以合并成一次 `poll`，而且这次 `poll` 依然可能返回 `Pending`。等待外部资源时不要像演示里的 `pause_once` 那样反复自唤醒，否则只会空转烧 CPU。

## 2. Tokio 的任务调度 {#2-tokio}

标准库只规定了 `Future` 和 `Waker` 接口，没有提供执行器。以 Tokio 1.53.1 为例，看任务如何入队、唤醒与跨线程调度。

### 2.1 任务与运行循环 {#1-future}

`tokio::spawn(future)` 把顶层 Future 包装成一项独立调度的任务，放上堆并标记为可运行。任务内部还保存调度状态、结果槽和唤醒信息；返回给调用方的 `JoinHandle` 用来等待任务产出，并不负责去 `poll` 任务本体。`spawn` 不会在当前栈帧上同步跑完第一次 `poll`，但多线程运行时里的其他 worker 可能立刻接走它。

在任务内部直接 `child().await` 则是另一回事：子 Future 随当前任务的 `poll` 一同推进，复用当前任务的 `Waker`。即使嵌套十层 `async fn`，也只有一个可调度任务在排队。`join!` 用来在同一任务内并发推进多个分支；只有需要把分支拆成可独立窃取、并行运行的调度单元时，才应该用 `spawn`。

worker 的主循环围绕四件事运转：取一个可运行任务，用该任务的 `Waker` 构造 `Context`，调用顶层 Future 的 `poll`，再按返回值收尾。收到 `Ready` 就写入输出并唤醒等待 `JoinHandle` 的任务；收到 `Pending` 且期间没有新通知，任务暂不回队。轮次间隙，运行时还会驱动 I/O 和定时器；无事可做时线程休眠，等待新任务或内核事件。

### 2.2 唤醒和运行状态 {#task-notification}

Tokio 1.53.1 用原子状态位协调并发唤醒与执行，核心标志包括 `RUNNING` 和 `NOTIFIED`。`NOTIFIED` 表示「存在待处理的调度通知」，并不意味着任务此刻一定已经躺在队列里。调用 `Waker::wake_by_ref` 会进入 `Harness::wake_by_ref`，由原子状态转换决定是否真的向调度器提交任务。

![Tokio 任务状态：等待时的 wake 会安排调度，运行中收到的 wake 先记 NOTIFIED](task-notification.png)

| `wake` 到达时 | Tokio 怎么处理 |
| --- | --- |
| 任务空闲，且没有待处理通知 | 置位 `NOTIFIED`，提交一个可运行通知 |
| 已有待处理通知 | 合并掉重复唤醒，不再提交第二次 |
| 正在 `poll`，且没有待处理通知 | 先置位 `NOTIFIED`；若本轮返回 `Pending`，由当前 worker 安排再调度 |
| 已完成 | 忽略通知，不再调度 |

这套状态机挡住了经典的竞态窗口：子 Future 刚把 `Waker` 登记到 socket，外层任务还没来得及返回 `Pending`，数据就已经到达并触发 `wake`。worker 开始 `poll` 前会先清掉旧的 `NOTIFIED` 并置位 `RUNNING`；期间新来的 `wake` 只置位 `NOTIFIED` 而不重复入队，等本轮 `poll` 退出、原子清除 `RUNNING` 时再检查 `NOTIFIED` 决定是否重排。这样既不会丢通知，也不会让两个 worker 同时 `poll` 同一个 Future；若本轮已返回 `Ready`，自然无需再排。

### 2.3 本地队列、注入队列与工作窃取 {#2-worker}

`current_thread` 调度器只靠调用 `Runtime::block_on` 的那条线程驱动。`spawn` 出的任务可以交替推进，但不会在多个 CPU 核上同时跑；它也区分本地队列和全局队列，但没有其他 worker 可供窃取，也不用下面的 LIFO 槽。

在 Tokio 1.53.1 的多线程调度器（`rt-multi-thread`）里，每个 worker 拥有一条容量为 `256` 的本地队列，整个运行时共享一条全局注入队列。来自线程池外部的唤醒和提交进入全局队列，池内唤醒优先走当前 worker 的本地路径。本地队列装满时会把一半任务溢出到全局队列，worker 也会按固定间隔检查全局队列，防止外围任务饿死。两边都空时，worker 会从其他 worker 的本地队列窃走一半任务。被窃取的是可运行的任务对象，不是运行到一半的线程栈。

除了本地队列，每个 worker 还配有一个单槽位的 LIFO 槽。一个任务唤醒另一个任务时，常把后者直接放进 LIFO 槽，本轮结束后就近运行，压低缓存失效和排队延迟；槽里原本的任务则退回本地队列。由于其他 worker 无法窃取 LIFO 槽，Tokio 1.53.1 把单轮调度循环（tick）内连续走 LIFO 槽的次数限制在 `3` 次（`MAX_LIFO_POLLS_PER_TICK = 3`），并且走这条捷径时不重置协作预算（见 2.4 节）。这些属于内部调度策略，业务代码不应依赖固定执行顺序。

多线程跨核窃取也解释了 `tokio::spawn` 为什么要求 Future 和输出都满足 `Send + 'static`：`Send` 保证任务可以安全移交另一条 worker 线程，`'static` 保证它不持有比任务更短命的栈上借用（不是要求任务永不结束）。若必须运行 `!Send` 的 Future，应使用 `LocalSet` 与 `spawn_local` 将其绑定在单线程内，不要强行绕过 `Send` 约束。

### 2.4 协作预算与阻塞边界 {#cooperative-scheduling}

Tokio 采用协作式调度，不会像操作系统那样抢占正在运行的 Rust 代码。源码里写满 `.await` 也不保险：如果每次 `.await` 都立刻返回 `Ready`，循环就会霸占当前 worker，饿死同队列的其他任务。

为此，Tokio 给部分 I/O、通道和同步原语加入了协作预算，每次 `poll` 的初始预算为 `128`（`Budget::initial()`）。每次有进展的就绪检查会扣减预算；预算归零后，操作会主动安排一次后续唤醒并返回 `Pending`，把线程让给其他任务。

预算不是 CPU 时间片，拦不住纯计算死循环或同步系统调用。耗时 CPU 计算应拆批让出或交给定容计算池，同步文件读写和阻塞库调用则要用 `spawn_blocking` 隔离。只有在任务数有界、单次 `poll` 能在有界时间内返回的前提下，Tokio 的公平性才成立；它既不保证 FIFO，也不保证 `yield_now().await` 之后一定会先切去跑别的任务。排查尾延迟时，必须把「内核资源何时就绪」和「`wake` 发出后多久轮到 `poll`」拆成两段量测。

## 3. TCP 分段读取 {#3-linux-socket}

用一个固定 4 字节帧头的 TCP 连接，把前面两章的机制串起来。发送端先发 `01 02`，等接收任务确认「已读到前 2 字节、下一次读返回 `Pending`」后，再发 `03 04`。收发两个任务跑在同一个 `current_thread` 运行时上，用 `oneshot` 通道精确同步两段发送，不靠 `sleep` 赌时序。

### 3.1 非阻塞 socket 与 epoll {#1}

以下路径对应 Linux、Tokio 1.53.1 和 Mio 1.2.3。Mio 通过 `epoll_ctl` 将非阻塞 socket 以**边沿触发（`EPOLLET`）**模式注册进 epoll：内核只在状态发生变化时上报一次事件，因此 Tokio 会在用户态为每个 socket 缓存一份就绪标记。内核收到网卡数据后，字节仍留在 socket 接收缓冲区里，`epoll_wait` 只把可读等事件上报给用户态。**epoll 给的是就绪通知，不是数据载荷，也不会替应用凑满 4 字节。** 应用真正拿到字节，靠的是随后发起的非阻塞 `recv`。

内核接收缓冲区为空时，非阻塞读返回 `EAGAIN` 或 `EWOULDBLOCK`，在 Rust 中映射为 `ErrorKind::WouldBlock`。另一种常见结果是短读，例如请求 4 字节却只返回 2 字节，这不代表连接结束。只有对端有序关闭写端且内核接收缓冲区已读空时，传入非空用户切片（长度大于 `0`）的读调用才会返回 `0`。TCP 是字节流，两次 `write_all` 并不保证对应两次 `read`；示例中的 `oneshot` 只确保后半段不会提前发出。

### 3.2 从前两字节到帧头读满 {#2}

接收任务 `read_header`（完整可运行代码见 3.3 节）维护 4 字节数组 `header` 与已读偏移 `filled`，读满前 2 字节后的挂起与恢复分五步：

![Linux TCP 分段读：任务读到前 2 字节后挂起，epoll 报告新事件，调度器重新 poll 同一任务](tcp-readiness.png)

1. worker `poll` 接收任务，推进 `read_header`，进而调用 `socket.read(&mut header[0..])`。Tokio 经由 `TcpStream::poll_read` 进入事件包装层 `PollEvented::poll_read`；若当前没有缓存的可读标记，就先进入等待。此次跟踪中，首次 `recvfrom` 短读 2 字节，`read_header` 把 `filled` 更新为 `2`。即便前半段被拆成两次读到，循环也会把偏移累加到 `2`。
2. 同一轮 `poll` 接着尝试读取 `header[2..]`。因为在 Linux `EPOLLET` 路径上，正数短读意味着当下内核接收缓冲区已读空，`PollEvented` 会直接清掉本次事件对应的缓存就绪标记，省去再发一次 `recv` 等 `EAGAIN` 的系统调用。若实际读返回 `WouldBlock`，同样会清标记并复查。
3. 缺少可读标记时，socket 对应的状态对象 `ScheduledIo::poll_readiness` 会登记接收任务的 `Waker`，随后再检查一次就绪标记，避免漏掉检查与登记之间刚到的事件。读操作返回 `Pending`，示例里的观察包装层借机通过 `oneshot` 放行发送任务，接收任务随之返回 `Pending`。它的 Future 完整保留着 `header`、`filled` 和挂起中的读状态，worker 转去运行发送任务。
4. 后 2 字节到达。I/O 驱动 `Driver::turn` 从 Mio 拿到 epoll 事件，按标识定位对应的 `ScheduledIo`，先更新缓存的就绪位，再调用接收任务登记的 `Waker`。`Waker` 只把接收任务重新排回调度器，并不替它调用 `recv`。
5. worker 再次 `poll` 接收任务。状态机直接跳回挂起的那句 `.await`，继续发起剩下的 2 字节读取。`filled` 变为 `4`，`read_header` 返回 `Ready(Ok(0x01020304))`，等待它的 `main` 从 `JoinHandle` 取出最终结果。

### 3.3 单线程复现 {#4}

使用 `rustc 1.88+`（示例用到了 Rust 2024 edition 的 `if ... && let` 链式匹配）执行 `cargo new --edition 2024 tokio-tcp-demo`，在 `Cargo.toml` 的 `[dependencies]` 下加入：

```toml
tokio = { version = "=1.53.1", features = ["rt", "macros", "net", "io-util", "sync"] }
```

将下面的代码写入 `src/main.rs`。其中的 `poll_fn` 只用来观测读操作何时返回 `Pending`，真实协议解码不需要这层包装。传入 `--half-eof` 会让发送端发完 2 字节就关闭写端，用来区分「数据还没到」和「连接提前结束」。

```rust
use std::future::{Future, poll_fn};
use std::{io, net::Ipv4Addr, pin::pin};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::oneshot;

async fn read_header(mut socket: TcpStream, signal: oneshot::Sender<()>) -> io::Result<u32> {
    let mut header = [0; 4];
    let mut filled = 0;
    let mut signal = Some(signal);

    while filled < header.len() {
        let n = {
            let mut read = pin!(socket.read(&mut header[filled..]));
            poll_fn(|cx| {
                let result = read.as_mut().poll(cx);
                // 只在已读到前半段、且确实挂起时放行发送端。
                if result.is_pending()
                    && filled == 2
                    && let Some(signal) = signal.take()
                {
                    println!("reader: Pending, filled = {filled}");
                    let _ = signal.send(());
                }
                result
            })
            .await?
        };
        if n == 0 {
            return Err(io::ErrorKind::UnexpectedEof.into());
        }
        filled += n;
    }
    Ok(u32::from_be_bytes(header))
}

#[tokio::main(flavor = "current_thread")]
async fn main() -> io::Result<()> {
    let half_eof = std::env::args().any(|arg| arg == "--half-eof");
    let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).await?;
    let addr = listener.local_addr()?;
    let (signal, resume) = oneshot::channel();

    let sender = tokio::spawn(async move {
        let mut peer = TcpStream::connect(addr).await?;
        peer.write_all(&[1, 2]).await?;
        resume.await.map_err(io::Error::other)?;
        if half_eof {
            println!("sender: close after first 2 bytes");
            return peer.shutdown().await;
        }
        println!("sender: write last 2 bytes");
        peer.write_all(&[3, 4]).await
    });

    let (socket, _) = listener.accept().await?;
    let reader = tokio::spawn(read_header(socket, signal));
    let result = reader.await?;
    sender.await??;
    println!("header = {:#010x}", result?);
    Ok(())
}
```

运行 `cargo run` 会依次打印 `reader: Pending, filled = 2`、`sender: write last 2 bytes` 和 `header = 0x01020304`。运行 `cargo run -- --half-eof` 则在打印同一行 `Pending` 后返回 `UnexpectedEof`。还可以用 `strace` 对照底层系统调用：

```bash
strace -tt -e trace=epoll_wait,recvfrom,sendto,write \
  ./target/debug/tokio-tcp-demo
```

一次实测的关键记录如下（省去时间戳、文件描述符与次要参数）：

```text
recvfrom(..., "\1\2", 4, ...) = 2
write(..., "reader: Pending, filled = 2\n", ...) = 28
sendto(..., "\3\4", 2, ...) = 2
epoll_wait(..., [{events=EPOLLIN|...}], ...) = 1
recvfrom(..., "\3\4", 2, ...) = 2
```

日志验证了用户态的 `Pending` 与偏移量，`strace` 验证了两次 `recvfrom` 与中间的 `epoll_wait`。至于 `Waker` 存在哪里、由谁重新排进运行队列，系统调用轨迹本身看不到，需要结合第 2 章的 Tokio 状态机来理解。

### 3.4 取消后的读取进度 {#6}

所谓**取消安全（cancel-safe）**，指一个 Future 在返回 `Ready` 前被中途 `drop` 时，不会丢失已经消费的数据或内部状态。单次 `TcpStream::read` 是取消安全的：只要连接、缓冲区和 `filled` 依然保留在外部，取消尚未返回的读调用不会吞掉字节，下次可以接着填。在这个例子里，三者都放在 `read_header` 中，丢弃整个 Future 会连同 socket 一起释放。要注意，丢弃 `JoinHandle` 只是不再等待结果，后台任务仍会继续跑到结束；真要中止已 `spawn` 的任务，必须显式调用 `abort()`。

在 `tokio::select!` 分支里直接调用 `read_exact` 则是另一回事。`read_exact` **不是取消安全的**：它内部维护已读偏移，可能已经从内核读走前 2 字节却尚未凑齐 4 字节。此时若超时分支先触发，`select!` 会直接 `drop` 掉 `ReadExact`，已经读走的字节不会退回内核，内部偏移也跟着丢失，接着在同一连接上重读就会把半个帧头和正文拼错。需要超时后继续复用连接时，应把缓冲区、已读偏移和总截止时间都留在循环外，在 `select!` 分支里轮询单次 `read` 与同一个固定 deadline 的定时器，每次读到字节后立刻更新外部偏移。

### 3.5 文件 I/O 的边界 {#5}

#### 3.5.1 阻塞线程池 {#1_1}

普通磁盘文件无法靠 Linux `epoll` 等待读盘完成。常规构建下的 `tokio::fs` 把阻塞文件调用移交给独立的阻塞线程池执行：调用方的 Future 确实会挂起，但后台仍有线程在同步系统调用里等磁盘返回。

#### 3.5.2 `io_uring` 的完成通知 {#2-io_uring}

`io_uring` 走的是「先提交请求，后收取完成」模型。应用把文件、偏移和缓冲区地址写进提交队列项（SQE），内核执行完毕后把结果写回完成队列项（CQE），应用凭 `user_data` 匹配回原请求。拿到成功 CQE 时，数据已经落在提交时指定的缓冲区里，不需要再调一次 `read`。

这种模型下，原请求完成之前缓冲区必须一直有效；底层通知的语义也从「socket 可读」变成了「这笔 I/O 已完成」。不过在 Rust 生态中，上层恢复 Future 的方式依旧是通知调度器再次 `poll`。

## 4. Rust 与 C++20 的协程设计 {#rust-cpp-coroutines}

Rust 的 `async/await` 与 C++20 协程在顶层目标上很接近：两者都是**无栈协程**，都不给单个协程分配固定线程栈，也都没有把调度器或网络引擎塞进语言标准。但落到控制流方向、状态布局和取消语义上，两者押了几乎相反的注。

![Rust 与 C++20 无栈协程对比：Rust 采用拉式 poll 与内联状态机，C++20 采用推式 resume 与独立协程帧](rust-vs-cpp-coroutines.png)

| 比较维度 | Rust `async/await` | C++20 协程 |
| --- | --- | --- |
| 驱动方向 | 拉式（Pull）：执行器从顶层 `Future::poll` 逐层推进 | 推式（Push）：完成方持有 `coroutine_handle` 直接 `resume()` 或投递执行器 |
| 状态存放 | 编译期定长的匿名状态机，直接 `.await` 内联进父状态机 | 独立协程帧（含 `promise_type` 与跨挂起局部变量），经类型擦除句柄访问 |
| 堆分配特征 | 同一任务内多层 `.await` 通常零额外堆分配；`spawn`/`Box::pin` 才分配 | 默认按协程调用分配帧；可由 HALO 优化消除，或靠 `promise_type::operator new` 定制 |
| 地址稳定性 | 内联值可能被移动，需要 `Pin<&mut Self>` 保护自引用 | 协程帧地址天然稳定，移动包装对象只移动指针，不需要 `Pin` |
| 取消与清理 | 同步 `Drop` 即取消；稳定版不支持异步析构 | 句柄非智能指针，取消与销毁分离，允许等底层 I/O 完成后再异步清理 |
| 标准生态边界 | 标准库统一了 `Future` + `Waker` 协议，各运行时共享接口 | 语言只提供 `promise_type` 与 `awaiter` 钩子，`Task` 与调度器完全由库定义 |

### 4.1 拉式轮询与推式恢复 {#rust-cpp-drive-model}

Rust 选择了极简的拉式协议。整个语言与运行时之间只隔着 `Future::poll` 和 `Waker`：子 Future 挂起时往外部登记 `Waker`，资源就绪后 `Waker::wake` 只把顶层任务重新放回调度队列。恢复执行时，执行器再次从顶层任务入口调用 `poll`，沿嵌套状态机的分支逐层落回上次停住的子 Future。

这套设计的红利在组合器。实现 `join!`、`select!` 或超时包装时，外层组合器只需要再包一层匿名 `Future`，在自己的 `poll` 里按规则轮询子分支即可，不需要额外堆分配，也不必为每个组合器设计回调所有权。代价是每次唤醒都要从任务顶层重走一遍分支派发；对多数业务而言这只是几次廉价的整型跳转，但遇到深层动态分发（`Box<dyn Future>`）时开销会放大。

C++20 走了另一条路：把控制权交接拆成 `promise_type` 和 `awaiter` 两套协议。`promise_type` 决定协程如何启动（`initial_suspend`）、如何交付结果或异常（`return_value`、`return_void`、`yield_value`、`unhandled_exception`）以及结束后是否停留（`final_suspend`）；`co_await` 对应的 awaiter 则通过 `await_ready`、`await_suspend(handle)` 和 `await_resume` 控制一次挂起。

当 `await_ready()` 返回 `false` 时，当前协程在进入 `await_suspend(handle)` 之前就已经完成挂起。awaiter 拿到的是指向该协程帧的 `std::coroutine_handle`，可以按返回类型决定下一步走向：

- 返回 `void` 或 `true`：把 `handle` 存进事件循环、回调或线程队列，控制权交还给外层调用者；事件完成后，完成方可以直接调用 `handle.resume()` 跳回挂起的那一帧，或者把 `handle` 投递给目标执行器。
- 返回 `false`：取消挂起，立刻继续当前协程并进入 `await_resume()`。
- 返回另一个 `std::coroutine_handle<>`：**对称转移（symmetric transfer）**。如果在 `void await_suspend` 里直接调用另一个句柄的 `resume()`，连续多个立即完成的协程会把调用栈一层层压深甚至栈溢出；返回目标句柄则允许编译器生成的恢复代码直接以尾调用方式跳转到目标协程，不叠加新的栈帧。

推式恢复省去了从任务根节点逐层向下派发，也能把控制权精准交给任意续体；但语言本身不规定统一的任务或执行器接口，每一套库都得自己约定调度、异常传播与线程切换规则。

### 4.2 内联状态机与独立协程帧 {#rust-cpp-state-layout}

Rust 为每个 `async fn` 生成具体且编译期定长的匿名类型。任务内部直接 `.await` 子 `async fn` 时，子状态机直接嵌入父状态机的对应变体中。因此，一条 `tokio::spawn` 出来的任务即使串了五层 `async fn`，整个调用链也往往只在 `spawn` 入口做一次堆分配，中间没有按调用次数增长的小块内存分配。

为了换取这种「编译期扁平内联」，Rust 付出了两笔复杂度账单：其一是第 1.4 节讲过的 `Pin`，用来防止内联状态机里的自引用在移动后失效；其二是类型擦除必须显式进行，递归 `async fn` 或 trait 里的动态分发往往要借 `Pin<Box<dyn Future>>` 把大小隐藏到堆后面。

C++20 的做法正好相反：每个协程默认拥有自己独立的**协程帧（coroutine frame）**，里面放着 `promise_type`、参数副本、挂起点索引以及跨挂起存活的局部变量；调用方拿到的只是经过类型擦除、指针大小的 `std::coroutine_handle`。因为帧本身躺在固定地址上，移动外层的 `Task` 包装对象只是搬动一个句柄指针，帧内的局部变量指针不会失效，所以 C++20 不需要引入 `Pin` 这层类型约束。

不过，把 C++20 概括成「每次调用必然堆分配」也不准确。在编译器能够内联调用且证明子协程生命周期严格嵌套在父协程内部时，Clang/LLVM 和 GCC 支持 **HALO（Heap Allocation eLision Optimization）**，可以直接把子协程帧放进父帧或栈上，省掉 `operator new`；即便如此，用户代码也无法直接移动协程帧本身，父帧地址依然稳定，因此仍不需要 `Pin`。但 HALO 只是优化手段，不是语言标准给出的保证；一旦跨越独立编译单元、虚函数或类型擦除边界，协程帧通常会回退到动态分配，高吞吐系统往往需要重载 `promise_type::operator new` 接入内存池或 arena。

### 4.3 C++20 状态机对照示例 {#rust-cpp-minimal-example}

用纯标准 C++20 重写第 1.3 节的 `compute(6)`，可以直观对照两套协议的差异。这段程序不依赖第三方库，展示 `promise_type`、`PauseOnce` awaiter、`coroutine_handle::resume()` 与析构 `destroy()` 的完整闭环：

```cpp
#include <cassert>
#include <coroutine>
#include <cstdint>
#include <exception>
#include <iostream>
#include <optional>
#include <utility>

struct Task {
    struct promise_type {
        std::optional<uint32_t> value;
        std::exception_ptr error;

        Task get_return_object() noexcept {
            return Task{std::coroutine_handle<promise_type>::from_promise(*this)};
        }
        std::suspend_always initial_suspend() const noexcept { return {}; }
        std::suspend_always final_suspend() const noexcept { return {}; }
        void return_value(uint32_t v) noexcept { value = v; }
        void unhandled_exception() noexcept { error = std::current_exception(); }
    };

    using Handle = std::coroutine_handle<promise_type>;
    Handle handle;

    explicit Task(Handle h) noexcept : handle(h) {}
    Task(Task&& other) noexcept : handle(std::exchange(other.handle, {})) {}
    Task(const Task&) = delete;
    Task& operator=(const Task&) = delete;
    Task& operator=(Task&&) = delete;
    ~Task() {
        if (handle) handle.destroy();
    }

    bool done() const noexcept { return handle.done(); }
    void resume() { handle.resume(); }
    uint32_t result() const {
        if (handle.promise().error) std::rethrow_exception(handle.promise().error);
        return *handle.promise().value;
    }
};

struct PauseOnce {
    bool await_ready() const noexcept { return false; }
    // 挂起当前协程，把控制权交还给调用 resume() 的一方。
    void await_suspend(std::coroutine_handle<>) const noexcept {}
    void await_resume() const noexcept {}
};

Task compute(uint32_t input) {
    uint32_t right = 0;
    {
        uint32_t left = input + 1;
        std::cout << "start: " << left << '\n';
        co_await PauseOnce{}; // 挂起点 A
        right = left * 2;
    }
    std::cout << "after A: " << right << '\n';
    co_await PauseOnce{}; // 挂起点 B
    std::cout << "after B\n";
    co_return right + 1;
}

int main() {
    auto task = compute(6);
    std::cout << "created\n";
    for (int i = 1; i <= 3; ++i) {
        task.resume();
        if (task.done()) {
            uint32_t out = task.result();
            std::cout << "resume #" << i << ": done(" << out << ")\n";
            assert(out == 15);
        } else {
            std::cout << "resume #" << i << ": suspended\n";
        }
    }
}
```

保存为 `coroutine.cpp`，使用 `g++ -std=c++20 -Wall -Wextra -Werror -fsanitize=address,undefined coroutine.cpp -o coroutine && ./coroutine` 编译运行，输出如下：

```text
created
start: 7
resume #1: suspended
after A: 14
resume #2: suspended
after B
resume #3: done(15)
```

对照第 1.3 节的 Rust 版本，四处设计分歧一目了然：

1. **惰性启动的实现方式不同**：Rust 的 `async fn` 天生惰性，调用只返回状态机；C++20 则靠 `initial_suspend()` 返回 `std::suspend_always` 才把首次执行推迟到第一次 `resume()`，若改成 `std::suspend_never` 就会变成调用即启动（eager）。
2. **结果交付路径不同**：Rust 通过 `Poll::Ready(15)` 直接把结果随返回值交出；C++20 先在 `co_return` 时把结果写进 `promise_type`，再停在 `final_suspend()`，等外层所有者取完值后在析构函数里显式调用 `handle.destroy()` 回收帧。
3. **固定地址的责任方不同**：Rust 在 `main` 里显式写了 `pin!(compute(6))`；C++20 的 `task` 直接拿着指向稳定协程帧的句柄，移动 `task` 不会触碰帧地址。
4. **控制流推进方式不同**：Rust 每次从外层传入 `Context` 做 `poll`；C++20 的 `PauseOnce::await_suspend` 直接拿到 `coroutine_handle`，真实异步库会把这枚句柄交给 reactor，等事件回来再直接 `resume()` 或投递给目标执行器。

### 4.4 取消机制与 I/O 模型 {#rust-cpp-cancel-and-io}

取消语义是两种方案在工程上分叉最深的地方，尤其在面对完成式 I/O 时表现得最明显。

Rust 的取消模型是**同步 Drop**：只要不再 `poll` 某个 `Future` 并将其 `drop`，状态机当前变体里的所有局部变量就会同步执行 `Drop`，协程立刻在最后一次 `.await` 处终止。这套机制让 `select!` 和超时取消非常轻量，但也带来一条硬约束：如果把局部缓冲区的可变借用 `&mut [u8]` 交给了 `io_uring`、用户态 NVMe 轮询框架 SPDK 或 Windows 完成端口（IOCP），在内核或硬件完成 DMA 之前就把 `Future` `drop` 掉，缓冲区就会被释放甚至复用，后续写入便会踩坏内存。

正因如此，基于 `io_uring` 的 Rust 运行时（如 `tokio-uring`、`monoio`、`compio`）普遍改为**转移缓冲区所有权**：提交读请求时把 `Vec<u8>` 或 `Box<[u8]>` 交给运行时持有，哪怕上层取消等待，缓冲区也会等 CQE 返回后才由运行时回收。

C++20 不会自动取消协程。`std::coroutine_handle` 本质上是裸指针语义：如果事件循环或线程池手里还握着某个句柄等待回调，所有者却提前调用 `handle.destroy()`，后续的 `resume()` 就是未定义行为（释放后使用）。因此，成熟的 C++20 异步框架（例如 Boost.Asio 的 `asio::awaitable` 与 `cancellation_slot`，以及正在走向 C++26 标准的 `std::execution` Sender/Receiver 模型）普遍把「发出取消信号」和「销毁协程帧」拆成两步：

1. 调用方向在途 I/O 发出取消请求（例如向 `io_uring` 提交 `IORING_OP_ASYNC_CANCEL` 或取消 socket 等待）。
2. 底层操作以取消错误（如 `operation_aborted`）完成并回调，协程恢复执行局部清理逻辑（支持在清理路径中继续 `co_await` 完成异步收尾）。
3. 所有在途回调退出后，协程到达 `final_suspend` 并由所有者安全销毁帧。

这种「完成驱动」的取消模型与 `io_uring`、远程直接内存访问（RDMA）、SPDK 等异步硬件队列天然契合，因为协程帧和其中的局部缓冲区会一直存活到硬件或内核交回完成项。代价则落在内存安全上：C++ 没有借用检查器，协程参数若按引用捕获临时对象（例如把 `const std::string&` 或短命 lambda 捕获带过挂起点），一旦调用方先返回，恢复时就会直接踩到悬垂引用。

### 4.5 常见误区与工程取舍 {#rust-cpp-tradeoffs}

落地选型时，两条常见判断经不起细查：

- **误区一：「Rust 零堆分配，C++20 必然每次堆分配」**。如 4.2 节所述，Rust 省掉的是同任务内直接 `.await` 的分配，`spawn` 与 `Box<dyn Future>` 仍要走堆；C++20 也能靠 HALO 或自定义分配器消除通用堆开销。
- **误区二：「C++20 协程更底层，所以吞吐一定更高」**。两种语言层协议都只规定状态机与挂起交接，真正决定 IOPS 与尾延迟的，是运行时调度（工作窃取 vs 每核独立事件循环、不跨核共享队列的 share-nothing 绑核）和底层 I/O 后端（`epoll`、`io_uring` 或用户态轮询 SPDK）。

按实际系统边界做取舍，可以对照三条线：

- **常规网络服务、RPC 与协议状态机**：优先选 Rust。编译期借用检查、统一 `Future` 生态和轻量组合器（`select!`、`join!`）能把跨挂起点的悬垂引用挡在编译期，团队协作下限更稳。
- **新建 `io_uring` / SPDK 高吞吐数据面**：两边都能跑出接近硬件极限的吞吐，核心分歧在接口形态。Rust 通过转移缓冲区所有权（如 `monoio`、`compio`）换来编译期内存安全，但需要围绕 owned buffer 设计缓冲池；C++20 直接复用帧内或外部缓冲配合完成驱动取消，零拷贝接入现有 C/C++ 存储与 RDMA SDK 更顺手，但生命周期约束全靠约定与测试兜底。
- **既有 C++ 核心引擎**：C++20 协程的稳定帧、对称转移和完成驱动取消能直接贴合既有硬件队列，但不要低估存量回调代码向 `co_await` 改造的接口染色成本，且 `std::execution`（C++26）在生产编译器与生态中尚未普及；落地时应固定单一库封装（如 Boost.Asio 或自研 Task）、强制按值传参，并用 ASan/UBSan 覆盖取消与异常路径。

## 参考资料 {#_1}

- [Rust Reference：`async fn`](https://doc.rust-lang.org/reference/items/functions.html#async-functions)、[`.await` 的近似展开](https://doc.rust-lang.org/reference/expressions/await-expr.html#approximate-desugaring)、[rustc 的协程 MIR 变换](https://doc.rust-lang.org/nightly/nightly-rustc/rustc_mir_transform/coroutine/index.html)
- [Rust 标准库：`Future::poll`](https://doc.rust-lang.org/std/future/trait.Future.html#tymethod.poll)、[`Waker`](https://doc.rust-lang.org/std/task/struct.Waker.html#method.wake)、[`Pin`](https://doc.rust-lang.org/std/pin/index.html)
- [Tokio 1.53.1：运行时调度](https://docs.rs/tokio/1.53.1/tokio/runtime/index.html#detailed-runtime-behavior)、[协作预算](https://docs.rs/tokio/1.53.1/tokio/task/coop/index.html)、[任务状态源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/task/state.rs)、[任务唤醒源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/task/harness.rs)、[多线程队列与 LIFO 策略源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/scheduler/multi_thread/worker.rs)
- [Tokio 1.53.1 源码：`PollEvented`](https://docs.rs/crate/tokio/1.53.1/source/src/io/poll_evented.rs)、[`ScheduledIo`](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/scheduled_io.rs)、[I/O driver](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/driver.rs)、[Mio 的 epoll 后端](https://docs.rs/crate/mio/1.2.3/source/src/sys/unix/selector/epoll.rs)
- [Linux 手册：epoll(7)](https://man7.org/linux/man-pages/man7/epoll.7.html)、[recv(2)](https://man7.org/linux/man-pages/man2/recv.2.html)、[io_uring(7)](https://man7.org/linux/man-pages/man7/io_uring.7.html)
- [Tokio 1.53.1：`select!` 的取消安全](https://docs.rs/tokio/1.53.1/tokio/macro.select.html#cancellation-safety)、[`JoinHandle`](https://docs.rs/tokio/1.53.1/tokio/task/struct.JoinHandle.html)、[`tokio::fs` 的线程池](https://docs.rs/tokio/1.53.1/tokio/fs/index.html)、[`tokio-uring` 完成式接口](https://docs.rs/tokio-uring/latest/tokio_uring/)
- [C++20 草案 N4861：协程定义与 promise](https://timsong-cpp.github.io/cppwp/n4861/dcl.fct.def.coroutine)、[`co_await` 等待协议](https://timsong-cpp.github.io/cppwp/n4861/expr.await)、[`coroutine_handle` 语义](https://timsong-cpp.github.io/cppwp/n4861/coroutine.handle)
- [LLVM 文档：Coroutines 与堆分配消除（HALO）](https://llvm.org/docs/Coroutines.html)
- [Boost.Asio：C++20 协程支持（`co_await` 与取消槽）](https://www.boost.org/doc/libs/release/doc/html/boost_asio/overview/composition/cpp20_coroutines.html)、[C++26 `std::execution`（P2300）](https://www.open-std.org/jtc1/sc22/wg21/docs/papers/2024/p2300r10.html)
- [相关文章：C++20 协程：理解 co_await、promise 与生命周期](https://yangyang233333.github.io/posts/cpp20-coroutines-lifetime-and-await/)
