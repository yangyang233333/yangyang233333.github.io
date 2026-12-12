---
title: "Rust 协程与异步 I/O"
date: 2026-12-12
tags: ["Rust", "Tokio", "异步 I/O", "Linux"]
description: "从 Rust 无栈协程的状态机和挂起恢复机制出发，详解 Tokio 的唤醒与调度，最后跟踪一次 Linux TCP 分段读取。"
---

先拆开 Rust 协程的挂起与恢复，再看 Tokio 如何调度，最后跟踪一次 TCP 读取。

## 1. Rust 无栈协程 {#1-rust}

一个函数跑到一半就把控制权还给了调用者。下次继续时，谁知道该从哪一句开始？Rust 的做法是把续跑所需的信息放进 `Future`，而不是留在原来的线程栈上。这里的「协程」指稳定 Rust 的 `async fn` 和 `async` 块生成的可挂起计算，不是 Tokio 的任务对象。

### 1. 调用与执行 {#1-async-fn-future}

调用 `async fn` 时，参数表达式照常求值，参数被捕获到编译器生成的 Future 里；函数体并不在这时运行。用 `compute(6)` 举例，它返回一个实现 `Future<Output = u32>` 的值。首次 `poll` 才会计算局部变量、打印日志，或者碰到第一个 `.await`。

`poll(self: Pin<&mut Self>, cx: &mut Context<'_>) -> Poll<Self::Output>` 是执行器与 Future 的交界。一次 `poll` 可以执行不少代码，经过零个、一个或多个 `.await`。它最终要么给出 `Ready(value)`，要么给出 `Pending`，表示这次调用先到这里，结果还没出来。**写了 `.await` 不等于一定挂起。**

### 2. 挂起与恢复 {#2-pollwaker-pin}

遇到 `expr.await`，先用 `IntoFuture` 得到子 Future，再在父 Future 的本次 `poll` 里用同一个 `Context` 推进它。子 Future 若返回 `Ready`，父 Future 当场取到值，继续往下执行。

子 Future 返回 `Pending` 时，编译器安排父 Future 记录当前挂在哪个 `.await`，保存还用得上的局部状态和子 Future，然后父 Future 的 `poll` 也返回 `Pending`。如果还有外层 `.await`，这个过程会继续向外传，直至控制权回到执行器。此时原来的 `poll` 调用帧已经退出。

下次 `poll` 是一次新调用。入口按 Future 保存的状态分支，找到上次挂起的那一段，**先继续 poll 原来的子 Future**。它仍可能返回 `Pending`。只有子 Future 给了 `Ready`，代码才走过那句 `.await`。这既不是恢复旧的线程栈，也不是重跑函数开头或重新求值 `expr`。

### 3. 无栈状态机 {#stackless-state-machine}

下面这个例子只用标准库，不用 Tokio。`pause_once` 第一次被 `poll` 返回 `Pending`，第二次返回 `Ready(())`；`compute` 在 A、B 两个地方各调用一次。`poll_fn` 把闭包包装成 Future，闭包借用的 `first` 用来记住当前这次 `pause_once` 是否已经让出过。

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
        pause_once().await; // 暂停点 A
        left * 2
    };
    println!("after A: {right}");
    pause_once().await; // 暂停点 B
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

保存为 `coroutine.rs`，运行 `rustc --edition=2024 coroutine.rs && ./coroutine`。这个演示用不做事的 `Waker::noop()`，由 `main` 人为发起三次 `poll`。真正的运行时不会假定一个 Future 三次就能完成。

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
| 停在 A | `left` 与 A 的子 Future | 再 poll A；若完成，则同一轮继续算出 `right` 并走到 B |
| 停在 B | `right` 与 B 的子 Future | 继续等 B，完成后返回 `right + 1` |
| 已完成 | 不再需要用于恢复的状态 | 调用方不应再 `poll` |

这张表描述的是状态，不是 Rust 对内存布局的承诺。运行 `rustc --edition=2024 --emit=mir coroutine.rs`，生成的 MIR 里，`compute` 的 Future 按状态判别值分派。A 保留 `left`，B 保留 `right`，两处也各自保留正在等待的子 Future。跨挂起点仍需析构的值也要保留，不能只看后面有没有读它。

有栈协程通常为每个协程保留自己的栈，挂起时保存恢复执行所需的寄存器和栈指针，已有的调用帧留在协程栈里。Rust 的这套无栈机制没有每协程一份独立调用栈：运行时照样用当前线程的栈，挂起后留下的是编译器生成的 Future。如果一个子 Future 还有自己的暂停点，它也用自己的状态保存进度。直接 `.await` 不要求为子 Future 另起一个任务或另分配一块堆内存。

这也解释了为什么普通同步函数不能在任意一层调用里突然让出：它的调用帧没有被改造成可恢复状态。把 `std::thread::sleep` 包进 `async fn`，sleep 仍会阻塞执行本次 `poll` 的线程。

### 4. `Pin` 与挂起状态的地址 {#pin-address}

`pause_once` 内部的闭包借用 `first`。第一次挂起后，生成的 Future 既持有 `first` 又持有借用它的闭包。整个值若在这时被搬走，内部引用就可能仍指向旧地址。`poll` 的 receiver 因此是 `Pin<&mut Self>`，而不是允许直接把值换走的 `&mut Self`。

`!Unpin` 指不实现 `Unpin` 的类型。这样的值一旦被 `Pin` 固定，就不能再通过安全接口把它搬走；实现 `Unpin` 的类型不受这条地址约束。示例用 `pin!` 就地固定，不需要将 Future 放在堆上。移动 `Pin<Box<F>>` 这个指针也不等于把堆上的 `F` 搬走。Tokio 换一个 worker 再 `poll` 时，换的是执行线程，Future 的地址可以不变。

### 5. `Waker` 与再次 `poll` {#waker-contract}

挂起只解决「从哪里继续」，还得解决「什么时候再试」。返回 `Pending` 的 Future 要安排在有进展机会时通知调用者，例如把本次 `Context` 里的 `Waker` 存进等待对象。后续 `poll` 传进来的 Waker 可能不同，应更新为最近一次调用提供的那一个。自己再 `wake` 也行，`pause_once` 就用这一招；等外部资源时不要反复自唤醒空转。

`wake` 请求执行器再试一次，不搬运结果，也不直接执行 `.await` 后面的代码。多次唤醒可以合并成一次 `poll`，而这次 `poll` 也可能再次返回 `Pending`。

## 2. Tokio 的任务调度 {#2-tokio}

### 1. 任务与运行循环 {#1-future}

`tokio::spawn(future)` 把 Future 交给 Tokio，建成一项独立调度的任务，初次置为可运行。任务还保存调度状态、输出等信息；`JoinHandle` 用来等待这项任务结束，不是负责轮询任务本体。Tokio 不会在调用 `spawn` 的栈上同步执行它的第一次 `poll`，但多线程运行时上的另一个 worker 可以很快取到它。

对比 `child().await`：子 Future 由当前任务的 `poll` 推进，通常用的是这项任务的 Waker。即使有多层 `async fn`，也不意味着要为每一层排一次队。`join!` 可以在同一任务里推进多个分支；要让分支分别成为可调度的单位，才用 `spawn`。

一次运行循环是：取一个可运行的任务，用该任务的 Waker 构造 `Context`，`poll` 它的顶层 Future，然后处理返回值。`Ready` 时记录结果，有需要就唤醒等待 `JoinHandle` 的任务。`Pending` 且这轮没有收到新通知时，任务暂不重新入队。运行时也会在轮次之间驱动 I/O 和定时器；没有可运行任务时可以休眠，等新工作或事件。

### 2. 唤醒和运行状态 {#task-notification}

下面用 Tokio 1.53.1 的实现说明。任务状态中有 `RUNNING` 和 `NOTIFIED` 等标记。`NOTIFIED` 表示有待处理的调度通知，不保证对象此刻已经躺在某个队列里。`Waker::wake_by_ref` 走到任务的 `Harness::wake_by_ref`，由原子状态变更判定是否需要把通知交给调度器。

![Tokio 任务状态：等待时的 wake 会安排调度，运行中收到的 wake 先记 NOTIFIED](task-notification.png)

| `wake` 到达时 | Tokio 怎么处理 |
| --- | --- |
| 任务空闲，且没有待处理通知 | 设置 `NOTIFIED`，提交一个可运行通知 |
| 已有待处理通知 | 不再提交第二个通知 |
| 正在 `poll`，且没有待处理通知 | 先设置 `NOTIFIED`；如果本轮以 `Pending` 结束，由当前执行者安排再调度 |
| 已完成 | 不再调度这项任务 |

资源可能在子 Future 登记 Waker 之后、外层任务返回 `Pending` 之前就准备好了。Tokio 先记下通知，等这轮结束再处理。这样不会因为任务正在运行而漏掉通知，也不会让另一个 worker 同时 `poll` 它。如果这轮已经 `Ready`，就不必再 poll。

### 3. 本地队列、注入队列与工作窃取 {#2-worker}

`current_thread` 调度器由调用 `Runtime::block_on` 的线程驱动，`spawn` 出的任务可以交替运行，但不会在两个 worker 上并行。它也区分本地队列和全局队列，但没有别的 worker 可窃取，也不用下面的 LIFO 槽。

在 Tokio 1.53.1 的多线程调度器里，每个 worker 有自己的本地队列，另有共享的全局注入队列。来自池外的通知放进全局队列，让池内 worker 接手；池内唤醒优先走当前 worker 的本地路径。本地队列满了会转出一批任务到全局队列，worker 也会定期查全局队列，不能只顾本地。两边都没找到可运行任务时，worker 可以从别的 worker 本地队列窃走一批。被窃取的是可运行的任务，不是执行到一半的调用栈。

还有一个单独的 LIFO 槽。一个任务在 worker 上唤醒另一个任务时，常可先把后者放进这个槽，当前任务结束这一轮后就近运行后者。槽里原来有任务则退回本地队列。这样有机会减少一次排队等待，但其他 worker 偷不到这个槽里的任务，因此实现限制了连续使用，并且不在走这个快捷路径时重置协作预算。这是该版本的实现策略，不是业务代码可以依赖的执行顺序。

`tokio::spawn` 要求 Future 和输出都满足 `Send + 'static`。`Send` 让独立任务可以跨线程交给另一个 worker；`'static` 表明它不能依赖比任务短命的外部借用，不是要求任务永远活着。需要把 `!Send` Future 绑定到一个线程时，使用 `LocalSet` 和 `spawn_local`，而不是绕过 `Send`。

### 4. 协作预算与阻塞边界 {#cooperative-scheduling}

Tokio 不会抢占正在运行的 Rust 代码。光看源文件里有很多 `.await` 也不够：如果每次都立即拿到 `Ready`，循环可能始终不把控制权交回调度器。Tokio 给一部分 I/O 和同步操作加了协作预算检查。以 socket 的就绪检查为例，正常有进展会消耗预算；预算用完时，检查可以安排一次后续唤醒并返回 `Pending`，让当前任务先退出。

预算不是 CPU 时间片，不能中断死循环或同步系统调用。长计算可以分块让出，或交给有并发上限的计算池；同步文件或阻塞库调用可以用 `spawn_blocking` 隔离。在任务总数有上界且单次 `poll` 能在有界时间内返回的前提下，Tokio 的公平性保证才适用；它也不保证 FIFO、不保证 `yield_now().await` 之后一定先跑另一个任务。排查延迟时，「资源何时就绪」和「通知发出后多久才轮到 poll」是两段不同的时间。

## 3. TCP 分段读取 {#3-linux-socket}

一个连接上的帧头固定 4 字节。发送端先发 `01 02`，等接收任务确认「已经读到这两字节，下一次读返回 `Pending`」才发 `03 04`。发送和接收是同一个 `current_thread` 运行时上的两个任务，用单次通知通道（`oneshot`）隔开两段发送，不靠 sleep 猜时序。

### 1. 非阻塞 socket 与 epoll {#1}

以下路径以 Linux、Tokio 1.53.1 和 Mio 1.2.3 为例。Mio 把非阻塞 socket 经 `epoll_ctl` 注册到 epoll。内核收到数据后先把数据留在 socket 接收缓冲区，再把可读等事件交给 `epoll_wait`。**事件里是就绪标记，不是 payload，也没有「已经读满 4 字节」的承诺。** 应用真正拿到字节，是再次发起非阻塞 `recv` 时。

没数据时，非阻塞读可以返回 `EAGAIN` 或 `EWOULDBLOCK`，Rust 表示为 `WouldBlock`。还有一种结果是短读，例如请求 4 字节只收到 2 字节，并不表示 EOF。对端有序关闭并且数据已读尽时，用非空缓冲区读会得到 0。TCP 提供字节流，两次 `write_all` 不保证两次 `read` 就能读完；实验的信号只保证后半段不会提前发送。

### 2. 从前两字节到帧头读满 {#2}

![Linux TCP 分段读：任务读到前 2 字节后挂起，epoll 报告新事件，调度器重新 poll 同一任务](tcp-readiness.png)

1. worker `poll` 接收任务，推进 `read_header`，再推进 `socket.read(&mut header[0..])`。Tokio 的 `Read::poll` 通过 `TcpStream::poll_read` 进入 `PollEvented::poll_read`。如果尚无可读标记，就先等待。这次跟踪中，首次 `recvfrom` 短读 2 字节，`read_header` 把 `filled` 更新为 2。即便前半段分成两次读到，循环也会把偏移累加到 2。
2. 同一轮继续尝试读 `header[2..]`。在这条 Linux 边沿触发路径上，`PollEvented` 会把正数短读当作当时可取的数据已读尽，清掉这次事件对应的缓存标记。因此这里不必再发一次 `recv` 去等 `EAGAIN`。若实际读取返回 `WouldBlock`，也会清掉对应的标记并重新检查。
3. 没有可读标记时，`ScheduledIo::poll_readiness` 保存当前读者的 Waker，再查一次标记，避免漏掉检查与登记之间到来的新事件。读返回 `Pending`，实验代码通过 `oneshot` 放行发送任务，然后接收任务也返回 `Pending`。它的 Future 保留着 `header`、`filled` 和等待中的读取，worker 可以去运行发送任务。
4. 后半段到达。`Driver::turn` 从 Mio 取得事件，用事件标识找到 socket 对应的 `ScheduledIo`，先更新缓存的就绪状态，再调用等待读者的 Waker。Waker 通知调度器重新安排接收任务，并不替它调用 `recv`。
5. worker 再次 `poll` 接收任务，Future 回到同一个 `.await`，继续尝试原来的读，这次只请求剩下 2 字节。`filled` 变成 4，`read_header` 返回 `Ready(Ok(0x01020304))`。等待它的 `main` 随后从 `JoinHandle` 取出结果。

### 3. 单线程复现 {#4}

用 `cargo new --edition 2024 tokio-tcp-demo` 建项目。在 `Cargo.toml` 的 `[dependencies]` 下写入：

```toml
tokio = { version = "=1.53.1", features = ["rt", "macros", "net", "io-util", "sync"] }
```

把以下程序放进 `src/main.rs`。`poll_fn` 只用来观察读操作何时返回 `Pending`；协议代码不必这样包一层。`--half-eof` 让发送端到一半就关闭写端，用来区分「暂时没数据」和真正的 EOF。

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

`cargo run` 会按顺序打印 `reader: Pending, filled = 2`、`sender: write last 2 bytes`、`header = 0x01020304`。`cargo run -- --half-eof` 则在记录同一次 `Pending` 后报 `UnexpectedEof`。可以用 `strace` 对照实际的系统调用：

```bash
strace -tt -e trace=epoll_wait,recvfrom,sendto,write \
  ./target/debug/tokio-tcp-demo
```

一次实测的关键行如下，省去了时间戳、文件描述符和部分参数：

```text
recvfrom(..., "\1\2", 4, ...) = 2
write(..., "reader: Pending, filled = 2\n", ...) = 28
sendto(..., "\3\4", 2, ...) = 2
epoll_wait(..., [{events=EPOLLIN|...}], ...) = 1
recvfrom(..., "\3\4", 2, ...) = 2
```

应用日志直接记录了 `Pending` 和读取偏移；`strace` 证明了两次 `recvfrom` 的参数和结果，并看得到中间的内核事件。Waker 放在哪里、是谁令它重新排队，仍要看 Tokio 源码，不能从系统调用轨迹直接读出来。

### 4. 取消后的读取进度 {#6}

只取消一次尚未返回的 `TcpStream::read` 不会消费新字节。同一个 socket、数组和 `filled` 都保留时，下次可以接着填。本例把这些值都放在 `read_header` 里，丢弃整个 Future 会连 socket 一起丢掉。注意，丢弃 `JoinHandle` 只是不再等结果，任务会继续运行；要取消这个已 `spawn` 的接收任务，需要请求 `abort()`，而不是仅停止等待句柄。

在 `select!` 里临时调用 `read_exact` 则不同：它可能已消费一部分字节却还没返回结果。丢弃 `ReadExact` 会丢掉内部偏移，已经读走的字节不会退回内核。需要超时后继续读同一帧时，把连接和解析进度留在可取消的分支外，用单次 `read`，并在它成功返回后、再遇到 `.await` 之前更新偏移。

### 5. 文件 I/O 的边界 {#5}

#### 1. 阻塞线程池 {#1_1}

普通文件不能靠 epoll 等待一次磁盘读完成。Tokio 常规构建的 `tokio::fs` 把阻塞操作放到阻塞线程池。调用者的 Future 可以挂起，但另一个线程可能在同步文件调用里等结果。

#### 2. `io_uring` 的完成通知 {#2-io_uring}

一次 `io_uring` 读是「先提交，后收完成」：应用把文件、偏移、缓冲区等信息写进 SQE，内核执行请求并写回 CQE，应用按 `user_data` 找到对应结果。收到成功完成项时，数据已经写进提交时指定的缓冲区，不必再做一次 `read`。在原请求完成前，缓冲区必须保持有效。这里通知的是一笔读已完成，不是「socket 可读」；恢复 Future 的办法仍然是让调度器再 `poll`。

## 参考资料 {#_1}

- [Rust Reference：`async fn`](https://doc.rust-lang.org/reference/items/functions.html#async-functions)、[`.await` 的近似展开](https://doc.rust-lang.org/reference/expressions/await-expr.html#approximate-desugaring)、[rustc 的协程 MIR 变换](https://doc.rust-lang.org/nightly/nightly-rustc/rustc_mir_transform/coroutine/index.html)
- [Rust 标准库：`Future::poll`](https://doc.rust-lang.org/std/future/trait.Future.html#tymethod.poll)、[`Waker`](https://doc.rust-lang.org/std/task/struct.Waker.html#method.wake)、[`Pin`](https://doc.rust-lang.org/std/pin/index.html)
- [Tokio 1.53.1：运行时调度](https://docs.rs/tokio/1.53.1/tokio/runtime/index.html#detailed-runtime-behavior)、[协作预算](https://docs.rs/tokio/1.53.1/tokio/task/coop/index.html)、[任务状态源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/task/state.rs)、[任务唤醒源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/task/harness.rs)
- [Tokio 1.53.1 源码：`PollEvented`](https://docs.rs/crate/tokio/1.53.1/source/src/io/poll_evented.rs)、[`ScheduledIo`](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/scheduled_io.rs)、[I/O driver](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/driver.rs)、[Mio 的 epoll 后端](https://docs.rs/crate/mio/1.2.3/source/src/sys/unix/selector/epoll.rs)
- [Linux 手册：epoll(7)](https://man7.org/linux/man-pages/man7/epoll.7.html)、[recv(2)](https://man7.org/linux/man-pages/man2/recv.2.html)、[io_uring(7)](https://man7.org/linux/man-pages/man7/io_uring.7.html)
- [Tokio 1.53.1：`select!` 的取消安全](https://docs.rs/tokio/1.53.1/tokio/macro.select.html#cancellation-safety)、[`JoinHandle`](https://docs.rs/tokio/1.53.1/tokio/task/struct.JoinHandle.html)、[`tokio::fs` 的线程池](https://docs.rs/tokio/1.53.1/tokio/fs/index.html)
