---
title: "Rust 协程与异步 I/O：一次 TCP 读取如何暂停和恢复"
date: 2026-12-12
tags: ["Rust", "Tokio", "异步 I/O", "Linux"]
description: "用分两段到达的 TCP 帧头串起 Rust Future、Tokio 调度与 Linux epoll，并对比阻塞线程池和 io_uring 的完成通知。"
---

用一次 TCP 读取串起 Rust 协程、Tokio 调度和内核 I/O 通知。

## 1. Rust 协程的暂停状态

假设一个协议头有 4 字节，TCP 对端先发来 2 字节。`stream.read_exact(&mut header).await` 已经读走这 2 字节，却还不能返回。等待期间，谁记得已经读了多少？工作线程又能去做什么？

### 1. `async fn` 与 `Future`

调用 `async fn` 会构造一个 `Future`。调用时参数照常求值，但函数体要等到第一次 `poll` 才开始执行。下面例程里的 `read_header` 会在 Future 中持有 socket；走到 `read_exact` 这一处暂停点后，还要保留 4 字节数组和正在等待的子 Future。`ReadExact` 内部的 `ReadBuf` 记录已填了几个字节。

可以把编译器的产物理解为一个**无栈状态机**：记录当前走到哪一处暂停点，只保留恢复所需的状态。暂停时不保留一套独立的线程调用栈；运行 `poll` 时，代码还是用工作线程的栈。直接 `.await` 一个子 Future 也不需要为它新建任务或单独分配堆内存。

### 2. `poll`、`Waker` 与 `Pin`

`.await` 先通过 `IntoFuture` 得到要等待的 Future，再在父 Future 的 `poll` 中用同一个 `Context` 推进它。如果子 Future 返回 `Poll::Ready(value)`，父 Future 可以在**同一次 `poll`** 中继续往下走。若返回 `Poll::Pending`，这里的父 Future 保存暂停状态，也返回 `Pending`。第一批 2 字节可能已经从 socket 取走，所以 `Pending` 不等于没做事。

返回 `Pending` 时，Future 要安排在可以继续时用本次 `Context` 提供的 `Waker` 通知执行器。`wake()` 请求执行器再 `poll` 一次，不直接执行 Future，也不保证下一次就返回 `Ready`。同一项任务的多次唤醒可能合并。

`poll` 接收 `Pin<&mut Self>`，因为暂停状态有时会借用自身里的数据。例子中，外层 Future 保存着 `header`，尚未结束的 `ReadExact` 同时借用它。如果整个外层 Future 在暂停期间被搬到另一地址，这个内部引用就可能失效。`Pin` 约束的是被固定的 `!Unpin` 值不能再被安全地搬走；移动指向它的 `Pin<Box<_>>` 并不会移动该值。

## 2. Tokio 的任务调度

### 1. 从 Future 到任务

`tokio::spawn(read_header(stream))` 把这个 Future 交给 Tokio，作为一项可独立调度的任务。任务除了保存 Future，还保存调度状态和结果，调用者拿到 `JoinHandle`。直接 `.await` 子 Future 仍在当前任务里推进它；`join!` 也在同一任务内轮流推进分支，不会为每个分支启动一个 worker。

调度器取出可运行的任务，为 `poll` 提供关联到该任务的 `Waker`。如果 `poll` 返回 `Pending`，worker 可以去跑其他任务，不必继续盯着这个 Future。资源到位后，`wake()` 通知调度器安排它再次运行，必要时叫醒休眠的 worker。若通知发生在任务还在 `poll` 时，Tokio 会记录通知，等本轮 `poll` 结束再决定是否重新排队，不会让两个 worker 同时 `poll` 同一个 Future。

### 2. Worker 与协作式让出

Tokio 的 `current_thread` 调度器由调用 `Runtime::block_on` 的线程驱动。多线程调度器有 worker 本地队列和全局注入队列。外部线程提交的任务可进入全局队列，空闲 worker 也可以从其他 worker 的本地队列窃取任务。`tokio::spawn` 要求 Future 和输出都满足 `Send + 'static`：它们可以跨线程转移，也不能带有寿命不够长的借用。`'static` 不等于任务要一直活到进程退出。

Tokio 不会抢占正在执行的 Rust 代码。部分 Tokio I/O 和同步操作会消耗协作预算，预算耗尽时可以让当前任务返回 `Pending`，把机会交给别的任务。纯计算循环不会自动检查这份预算，`.await` 一直得到 `Ready` 也不保证让出。若要跑长计算，可以交给限制了并发量的计算线程池；同步阻塞调用则可以用 `spawn_blocking` 隔离。

## 3. Linux socket 的就绪通知

### 1. 就绪与读取

下面以 Linux 上常规配置的 Tokio 1.53.1 和 Mio 1.2.3 为例。socket 设为非阻塞，经 Mio 用 `epoll_ctl` 把感兴趣的事件注册进 epoll。内核维护关注列表和就绪列表：TCP 数据到达接收缓冲区后，内核可以把 socket 标成可读；驱动调用 `epoll_wait`，取回一批就绪事件。

**可读事件里没有应用层的 4 字节。** Tokio 仍要调用非阻塞的 `recv` 一类接口，从内核 socket 缓冲区复制数据。读到 2 字节就只能推进 2 字节。暂时无数据时可能收到 `EAGAIN` 或 `EWOULDBLOCK`，Rust 表现为 `WouldBlock`；对端有序关闭且数据已经读尽时，非空缓冲区上的读取返回 0，`read_exact` 会把未填满的情况报告为 `UnexpectedEof`。

### 2. 驱动与调度器的交接

`ReadExact::poll` 调 `TcpStream::poll_read`，后者通过 `PollEvented::poll_read` 检查 Tokio 缓存的可读标记。没有标记时，`ScheduledIo::poll_readiness` 会保存当前 `Waker`，再查一次，避免错过第一次检查之后、登记 Waker 之前到达的事件。

驱动的 `Driver::turn` 拿到 Mio 事件后，定位对应的 `ScheduledIo`，先更新可读标记，再调用等待者的 `Waker`。任务下一次被 `poll` 才继续读。若标记已过时，实际读取返回 `WouldBlock`，Tokio 会清掉这次事件对应的标记并重新等待。

Mio 在 Linux 上使用边沿触发（`EPOLLET`），不能指望旧的可读事件一直重复送达。对这个 TCP 读路径，Tokio 也把正数短读视为读尽了当时可取的数据：请求 4 字节却只返回 2 字节，就可以清掉这次事件的标记，等新的可读事件，不必再发一次 `recv` 来确认 `EAGAIN`。

![TCP 帧头分两段到达：Future 暂停后，Linux 通过 epoll 通知 Tokio 驱动，调度器再次 poll 同一任务](tcp-readiness.png)

图从第一次成功读到 2 字节开始。没有可运行的任务时，驱动可以在 `epoll_wait` 里休眠，等事件或超时。等数据的任务不各占一个线程，驱动也不用在用户态反复扫描每个 socket。

## 4. 单线程复现

用 `cargo new --edition 2024 tokio-tcp-demo` 创建项目，把这行放进 `Cargo.toml` 的 `[dependencies]`：

```toml
tokio = { version = "=1.53.1", features = ["rt", "macros", "net", "io-util", "time"] }
```

将 `src/main.rs` 替换为下面的程序。发送、读取、定时器这三项 Tokio 任务共享一个运行时线程；socket 只绑定本机回环地址。

```rust
use std::{io, net::Ipv4Addr, time::Duration};
use tokio::io::{AsyncReadExt, AsyncWriteExt};
use tokio::net::{TcpListener, TcpStream};
use tokio::time::sleep;

async fn read_header(mut stream: TcpStream) -> io::Result<u32> {
    let mut header = [0; 4];
    stream.read_exact(&mut header).await?;
    Ok(u32::from_be_bytes(header))
}

#[tokio::main(flavor = "current_thread")]
async fn main() -> io::Result<()> {
    let listener = TcpListener::bind((Ipv4Addr::LOCALHOST, 0)).await?;
    let addr = listener.local_addr()?;

    let sender = tokio::spawn(async move {
        let mut peer = TcpStream::connect(addr).await?;
        peer.write_all(&[0, 0]).await?;
        // 给接收端留出读取前半段的时间。
        sleep(Duration::from_millis(150)).await;
        peer.write_all(&[1, 2]).await
    });

    let (stream, _) = listener.accept().await?;
    let reader = tokio::spawn(read_header(stream));
    let timer = tokio::spawn(async {
        sleep(Duration::from_millis(30)).await;
        println!("timer tick");
    });

    println!("header = {}", reader.await??);
    sender.await??;
    timer.await?;
    Ok(())
}
```

`reader.await??` 的第一个 `?` 处理任务失败（例如 panic），第二个处理读取错误。运行 `cargo run`，本机输出如下。两个间隔用来方便观察，不保证调度顺序。

```text
timer tick
header = 258
```

在 Linux 上，还可以直接跟踪已经编译好的二进制：

```bash
strace -tt -e trace=epoll_ctl,epoll_wait,recvfrom,sendto,write ./target/debug/tokio-tcp-demo
```

下面摘出一次实际跟踪中的关键行，省掉了文件描述符和地址：

```text
recvfrom(..., "\0\0", 4, ...) = 2
epoll_wait(...) = 0
write(..., "timer tick\n", ...) = 11
...
epoll_wait(...) = 1
recvfrom(..., "\1\2", 2, ...) = 2
...
write(..., "header = 258\n", ...) = 13
```

第一次 `recvfrom` 请求 4 字节，第二次只请求 2 字节。中间 `epoll_wait` 超时返回，本轮没有 I/O 事件，定时器仍然跑了。跟踪能看见系统调用和读了多少字节；`Pending`、Waker 登记和可读标记的变化发生在用户态，需要用上一节的代码路径来解释。

## 5. 普通文件与完成通知

| 路径 | 等待的是什么 | 何时可以使用读结果 |
| --- | --- | --- |
| TCP + epoll | socket 的就绪事件 | 应用再调用非阻塞读取时 |
| `tokio::fs` 常规路径 | 阻塞线程上的文件调用返回 | 阻塞调用完成后 |
| `io_uring` 单次读请求 | 该请求的完成项 | 应用取到该读请求的成功完成项时 |

### 1. 阻塞线程池

普通磁盘文件不能用 epoll 等待「盘上的这一块读好了」；`epoll_ctl` 通常会对普通文件返回 `EPERM`。在 Tokio 1.53.1 的常规构建中，`tokio::fs` 通过 `spawn_blocking` 把阻塞文件操作放到另一个线程池。调用者的 Future 可以暂停，文件调用仍可能占住池子里的一个线程。Tokio 另有不稳定的 `io-uring` 支持，不是给 `File::read` 写上 `.await` 就会启用。

### 2. `io_uring` 的提交与完成

以一次普通文件读为例：应用向提交队列（SQ）发布一个 SQE，描述文件、偏移、长度、目标缓冲区地址和标识 `user_data`。内核取走请求，执行读取，再把结果写进完成队列（CQ）。应用用 CQE 里的 `user_data` 找回对应请求，`res` 给出字节数或负的错误码；成功也可能是短读。这里的通知是「这笔读的结果出来了」，不用再为拿这笔数据调用一次 `read`。

这两个环由应用和内核共享。常规模式可以用一次 `io_uring_enter` 通知内核取走多条提交。应用可以批量收割完成项，没有结果时再睡眠等待。驱动按 `user_data` 找到对应的等待者，不用逐个检查 Future。共享的是请求和结果的描述，不代表数据读写一定零拷贝。

区别也落在缓冲区上。等待 epoll 可读时，还没有一笔内核读请求持有这个目标缓冲区。提交普通 `io_uring` 读之后，则要让缓冲区保持有效，直到原请求完成；SQ 槽位已经腾出来，或应用不想再等，都不表示内核已停止访问它。像 `tokio-uring` 这样的封装会接管读缓冲区，在交付完成结果时一并归还。`Pin` 只处理 Rust 值的地址稳定性，不代替 I/O 库管理这段在途生命周期。

## 6. 取消与排查

假设 socket 和 `header` 都在 `select!` 外面，读取分支直接创建 `read_exact(&mut header)`。如果超时分支赢了，被丢弃的是借用数组的 `ReadExact`，不是 socket。已经读到的 2 字节留在 `header` 里，不会退回内核的 socket 缓冲区，但 `ReadExact` 内部的已读计数丢了。此时在同一连接上重新从数组开头 `read_exact`，可能把后续字节误当成新帧头。

超时后不复用连接，就可以直接关闭它。如果协议允许继续这帧，把缓冲区和 `filled` 放在可被取消的 Future 外面，用取消安全的 `read(&mut buf[filled..])` 分段读取，每次成功返回后立刻累加 `filled`。这里的取消安全是指丢弃这次**尚未返回**的 `read` 不会悄悄消费数据，不是已经返回的字节会被撤销。

碰到长时间不返回的 `.await`，先确认时间花在哪：

1. 对 socket 读取，查 `epoll_wait` 有没有交付事件，下一次 `recv` 是短读、`WouldBlock` 还是 EOF。
2. 如果资源已就绪，查任务排队到 `poll` 的间隔，以及有没有计算或阻塞调用占住 worker。
3. 对普通文件，先区分阻塞线程池排队和同步调用耗时；用 `io_uring` 时，再按请求标识对应提交与完成。

## 参考资料

- [Rust Reference：`async fn` 与参数捕获](https://doc.rust-lang.org/reference/items/functions.html#async-functions)、[`.await` 的近似展开](https://doc.rust-lang.org/reference/expressions/await-expr.html#approximate-desugaring)
- [Rust 标准库：`Future::poll`](https://doc.rust-lang.org/std/future/trait.Future.html#tymethod.poll)、[`Waker`](https://doc.rust-lang.org/std/task/struct.Waker.html#method.wake)、[`Pin`](https://doc.rust-lang.org/std/pin/index.html)
- [Tokio 1.53.1：运行时调度](https://docs.rs/tokio/1.53.1/tokio/runtime/index.html#detailed-runtime-behavior)、[协作预算](https://docs.rs/tokio/1.53.1/tokio/task/coop/index.html)、[任务唤醒源码](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/task/harness.rs)
- [Tokio 1.53.1 源码：`ReadExact`](https://docs.rs/crate/tokio/1.53.1/source/src/io/util/read_exact.rs)、[`PollEvented`](https://docs.rs/crate/tokio/1.53.1/source/src/io/poll_evented.rs)、[I/O driver](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/driver.rs)、[`ScheduledIo`](https://docs.rs/crate/tokio/1.53.1/source/src/runtime/io/scheduled_io.rs)
- [Mio 1.2.3 源码：epoll 后端](https://docs.rs/crate/mio/1.2.3/source/src/sys/unix/selector/epoll.rs)
- [Tokio 1.53.1：`tokio::fs`](https://docs.rs/tokio/1.53.1/tokio/fs/index.html)、[`select!` 的取消安全说明](https://docs.rs/tokio/1.53.1/tokio/macro.select.html#cancellation-safety)
- [Linux 手册：epoll(7)](https://man7.org/linux/man-pages/man7/epoll.7.html)、[epoll_ctl(2)](https://man7.org/linux/man-pages/man2/epoll_ctl.2.html)、[recv(2)](https://man7.org/linux/man-pages/man2/recv.2.html)、[io_uring(7)](https://man7.org/linux/man-pages/man7/io_uring.7.html)
- [tokio-uring 0.5.0：`File::read_at` 与读缓冲区所有权](https://docs.rs/tokio-uring/0.5.0/tokio_uring/fs/struct.File.html#method.read_at)
