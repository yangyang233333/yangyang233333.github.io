---
title: "Rust异步原理"
date: 2026-12-29
tags: ["Rust", "异步编程", "Future", "Tokio"]
description: "从一个 .await 到一万个任务，理解 Rust 如何保存执行状态，以及 Tokio 如何唤醒和调度任务。"
---

从一个 `.await` 到一万个任务，看 Rust 如何保存执行进度，Tokio 如何唤醒和调度任务。

## 1. 一个 `.await` 的暂停与恢复

```rust
use tokio::time::{Duration, sleep};

async fn fn1() -> u32 {
    println!("进入 fn1");
    sleep(Duration::from_millis(100)).await;
    10
}
```

### 1.1 Future 的创建与定时器的启动

运行下面的 `main()`，会先看到「进入 fn1」，还是「已创建 Future」？

```rust
fn main() {
    let runtime = tokio::runtime::Runtime::new().unwrap();
    let future = fn1();
    println!("已创建 Future");

    let result = runtime.block_on(future);
    println!("结果：{result:?}");
}
```

输出顺序是：

```text
已创建 Future
进入 fn1
结果：10
```

`let future = fn1();` 得到的是一个 `Future<Output = u32>`，还不是 `10`。此时 `fn1` 的函数体还没执行，定时器也没有开始计时。

`runtime.block_on(future)` 开始驱动这个 `Future` 时，`fn1` 才会打印「进入 fn1」，然后创建定时器。约 100 ms 后，`block_on` 返回 `10`，`main()` 打印结果。

### 1.2 第二次 `poll` 的起点

Tokio 调用 `poll()` 来推进 Future。暂时无法继续时，Future 返回 `Pending`；算出结果后，它返回 `Ready(结果)`。假设第一次检查定时器时还没到期，第二次检查时已经到期：

| 时刻 | `fn1` 做了什么 | `fn1` 的 `poll()` 返回值 |
|---|---|---|
| 约 0 ms | 打印「进入 fn1」，创建 `Sleep`，发现时间还没到 | `Pending` |
| 约 100 ms | 再次检查同一个 `Sleep`，发现已到期，继续执行并返回 `10` | `Ready(10)` |

第一次返回 `Pending` 时，`fn1` 的 Future 保存了**当前的执行位置和正在等待的定时器**。定时器到期后，Tokio 再次调用 `poll()`，`fn1` 从 `.await` 处继续，既不会重新打印消息，也不会再等 100 ms。

一个 `.await` 并不意味着一定要调用两次 `poll()`。**只有子 Future 返回 `Pending` 时，当前函数才会暂停。** 如果子 Future 立即返回 `Ready`，当前函数就会在同一次 `poll()` 里继续执行。

---

## 2. 两个 `.await` 之间的状态

沿用第一节的 `fn1()`，去掉用来观察执行顺序的 `println!`。再加一个等待 200 ms 后返回 `20` 的 `fn2()`，让 `demo()` 依次等待它们：

```rust
async fn fn2() -> u32 {
    sleep(Duration::from_millis(200)).await;
    20
}

async fn demo() -> (u32, u32) {
    let a = fn1().await;
    let b = fn2().await;
    (a, b)
}
```

把 `main()` 中的 `let future = fn1();` 换成 `let future = demo();`，约 300 ms 后就会得到 `(10, 20)`。

### 2.1 跨暂停点的局部变量

第一节里，`10` 是最终结果。现在 `demo()` 拿到 `10` 后，会在同一次 `poll()` 里把它赋给 `a`，接着创建并检查 `fn2()` 的 Future。

| 时刻 | `demo()` 执行到哪里 | 如果此时暂停，需要保存什么？ |
|---|---|---|
| 约 0 ms | 等待 `fn1()`，`a` 还没有值 | `fn1()` 的 Future |
| 约 100 ms | 得到 `a = 10`，开始等待 `fn2()` | `a = 10` 和 `fn2()` 的 Future |
| 约 300 ms | 得到 `b = 20`，返回 `(a, b)` | 已完成，无需再保存 |

如果 `fn2` 的 Future 返回 `Pending`，`demo` 的这次 `poll()` 也会返回，栈帧不再保留。可最后一行 `(a, b)` 还要用到 `a`，所以编译器会把 `a` 保存在 `demo` 的 Future 里。

### 2.2 编译器生成的状态机

把每个等待位置和它需要保存的数据放在一起，就能用一个枚举表示 `demo()` 的状态：

```rust
enum DemoFuture {
    Start,

    WaitingFn1 {
        future1: Fn1Future,
    },

    WaitingFn2 {
        a: u32,
        future2: Fn2Future,
    },

    Completed,
}
```

这里的 `Fn1Future` 和 `Fn2Future` 代表编译器为对应异步函数生成的匿名类型。

图中 `Pending` 的回环表示保留当前状态，先返回执行器，等下一次 `poll()` 时再检查，不是在原地反复轮询。

```text
              调用 demo()
                   │
                   ▼
            ┌─────────────┐
            │    Start    │
            └──────┬──────┘
                   │ 创建 fn1 Future
                   ▼
            ┌─────────────┐
       ┌───►│ WaitingFn1  │
       │    │             │
       │    │  future1    │
       │    └──────┬──────┘
       │           │
       │ Pending   │ Ready(10)
       └───────────┤
                   │ 保存 a = 10
                   │ 创建 fn2 Future
                   ▼
            ┌─────────────┐
       ┌───►│ WaitingFn2  │
       │    │             │
       │    │  a = 10     │
       │    │  future2    │
       │    └──────┬──────┘
       │           │
       │ Pending   │ Ready(20)
       └───────────┤
                   ▼
            ┌─────────────┐
            │  Completed  │
            └──────┬──────┘
                   │
                   ▼
             Ready((10,20))
```

`WaitingFn2` 里有 `a`，却没有 `b`。等待时 `b` 还没产生；一旦拿到 `b`，就能直接返回 `(a, b)`，不需要再跨过任何暂停点。

---

## 3. Future 的执行过程

前面看到，`demo` 可以在同一次 `poll()` 里结束对 `fn1()` 的等待，接着开始等待 `fn2()`。`poll()` 是怎么在这些状态之间切换的？

### 3.1 `Future` 与 `Poll`

Rust 标准库的 `Future` trait 定义如下：

```rust
pub trait Future {
    type Output;

    fn poll(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<Self::Output>;
}
```

它只有一个核心方法：`poll()`。

`poll()` 的返回值有两种：

```rust
pub enum Poll<T> {
    Ready(T),
    Pending,
}
```

调用 `poll()` 相当于询问这个 Future：

> 现在给你一次执行机会，你能不能继续往下运行？

它有两种回答：

| 返回值 | 含义 |
|---|---|
| `Poll::Ready(value)` | 计算已完成，返回结果 |
| `Poll::Pending` | 暂时无法继续，等有进展时再通知执行器 |

Future 的执行就是由一次次 `poll()` 推进的。

### 3.2 手写 `demo` 状态机

下面用伪代码模拟 `demo()` 的状态转换，省略 `Pin` 投影、借用检查和具体匿名类型。

```rust
impl Future for DemoFuture {
    type Output = (u32, u32);

    fn poll(
        &mut self,
        cx: &mut Context<'_>,
    ) -> Poll<Self::Output> {
        loop {
            match self {
                Start => {
                    *self = WaitingFn1 {
                        future1: fn1(),
                    };
                }

                WaitingFn1 { future1 } => {
                    match future1.poll(cx) {
                        Poll::Pending => {
                            return Poll::Pending;
                        }

                        Poll::Ready(a) => {
                            *self = WaitingFn2 {
                                a,
                                future2: fn2(),
                            };
                        }
                    }
                }

                WaitingFn2 { a, future2 } => {
                    match future2.poll(cx) {
                        Poll::Pending => {
                            return Poll::Pending;
                        }

                        Poll::Ready(b) => {
                            let result = (*a, b);

                            *self = Completed;

                            return Poll::Ready(result);
                        }
                    }
                }

                Completed => {
                    panic!("Future already completed");
                }
            }
        }
    }
}
```

这里的 `loop` 让已经就绪的状态可以在同一次 `poll()` 中继续向下执行。

遇到 `Pending` 就直接返回，不会忙等。

---

## 4. `demo()` 的三次轮询

把第二节的 `demo()` 交给 Tokio：

```rust
#[tokio::main(worker_threads = 2)]
async fn main() {
    let handle = tokio::spawn(demo());

    let result = handle.await.unwrap();

    println!("{:?}", result);
}
```

这里有两个 Worker 线程。假设两个定时器都在首次检查时返回 `Pending`，到期后任务各被唤醒一次。

### 4.1 第一次 `poll`：0 ms

Tokio 选择 Worker 1 来执行这个任务。

```text
Worker 1
    │
    └── demo.poll(cx)
            │
            └── fn1.poll(cx)
                    │
                    └── sleep(100ms).poll(cx)
```

`Sleep` 发现时间还没有到，于是：

1. 向 Tokio 的定时器系统注册定时事件。
2. 保存用于唤醒当前任务的 Waker。
3. 返回 `Pending`。

然后 `Pending` 逐层向上传递：

```text
sleep.poll()
    │
    └── Pending
            │
            ▼
       fn1.poll()
            │
            └── Pending
                    │
                    ▼
               demo.poll()
                    │
                    └── Pending
                            │
                            ▼
                     Tokio 调度器
```

此时 `DemoFuture` 的状态为：

```text
DemoFuture {
    state: WaitingFn1,

    future1: {
        state: WaitingSleep,

        sleep: {
            deadline: 100ms,
            ...
        }
    }
}
```

然后 Worker 1 就可以去执行别的任务了。

**这里暂停的是 Future，而不是线程。**

Worker 1 并没有睡眠 100ms，也不需要保留刚刚执行 `demo()` 时的函数调用栈。

---

### 4.2 第二次 `poll`：约 100 ms

100ms 后，Tokio 的定时器发现之前注册的时间到了。

于是它通过 Waker 通知调度器：

```text
这个 Task 可以继续执行了。
```

调度器重新安排该任务。

这次假设由 Worker 2 执行。

```text
Worker 2
    │
    └── demo.poll(cx)
            │
            └── fn1.poll(cx)
                    │
                    └── sleep.poll(cx)
                            │
                            └── Ready(())
```

注意，此时 `demo()` 的状态已经是：

```rust
WaitingFn1 { future1 }
```

所以不会重新创建 `fn1()`，而是继续执行之前保存的 `future1`。

这次结果为：

```rust
fn1.poll(cx) -> Ready(10)
```

接下来：

```rust
let a = 10;
```

然后状态机继续向下执行：

```rust
let b = fn2().await;
```

于是创建 `fn2()` 的 Future，并立即调用它的 `poll()`：

```text
demo.poll(cx)
    │
    └── fn2.poll(cx)
            │
            └── sleep(200ms).poll(cx)
                    │
                    └── Pending
```

此时状态机变为：

```text
DemoFuture {
    state: WaitingFn2,

    a: 10,

    future2: {
        state: WaitingSleep,

        sleep: {
            deadline: 300ms,
            ...
        }
    }
}
```

再次返回：

```rust
Poll::Pending
```

Worker 2 又可以去执行其他任务了。

---

### 4.3 第三次 `poll`：约 300 ms

第二个定时器到期，再次唤醒 Task。

Tokio 又一次调用：

```rust
demo.poll(cx)
```

此时状态是：

```rust
WaitingFn2 {
    a: 10,
    future2,
}
```

所以直接执行：

```rust
future2.poll(cx)
```

得到：

```rust
Poll::Ready(20)
```

然后：

```rust
let b = 20;

return Poll::Ready((10, 20));
```

整个 Future 执行结束，Tokio 将 Task 标记为已完成，并使等待它的 `JoinHandle` 可以获得结果。

### 4.4 完整时间线

```text
时间       0ms               100ms                 300ms
           │                   │                     │
           ▼                   ▼                     ▼

demo       poll #1             poll #2               poll #3
           │                   │                     │
           fn1                 fn1 Ready(10)          fn2 Ready(20)
           │                   │                     │
           sleep               fn2                   return
           │                   │                     (10,20)
           │                   sleep
           │                   │
           Pending             Pending               Ready
           │                   │                     │
           └───────────────────┴─────────────────────┘
                 等待 100ms              等待 200ms

Worker 1   [执行] [其他任务......] [其他任务............]

Worker 2   [其他任务............] [执行] [其他任务...] [执行]
```

从开始到完成经过了约 300 ms，其中大部分时间都在等待定时器。

### 4.5 一次实际运行的记录

这次实验用 Tokio 1.54.1，在 `demo()` 外包装一层 `poll_fn`，记录每次 `poll` 的时间、线程 ID 和返回值。

实际输出：

```text
ThreadId(3) poll at 29.083µs
Pending

ThreadId(2) poll at 102.501333ms
fn1 ready: 10
fn2 started
Pending

ThreadId(2) poll at 308.670458ms
Ready((10, 20))
```

和刚才的推演一致：

| 执行次数 | 时间 | 线程 | 返回值 |
|---|---:|---|---|
| 第一次 poll | 0.029ms | Thread 3 | Pending |
| 第二次 poll | 102.50ms | Thread 2 | Pending |
| 第三次 poll | 308.67ms | Thread 2 | Ready((10, 20)) |

**第一次 `poll` 在 Thread 3 上执行，第二次却在 Thread 2 上执行。**

`tokio::spawn` 要求提交的 Future 及其输出实现 `Send`，因为任务可能在不同线程上继续执行。

当然，三次 `poll` 是这个例子在本次运行中的结果，并不是两个 `.await` 永远对应三次 `poll`。

---

## 5. `.await` 的执行语义

再看这一行：

```rust
let a = fn1().await;
```

它在语义上大致等价于：

```rust
let mut future = fn1();

let a = loop {
    match future.poll(cx) {
        Poll::Ready(value) => {
            break value;
        }

        Poll::Pending => {
            yield Poll::Pending;
        }
    }
};
```

这里的 `yield` 是帮助理解的伪代码，表示保存状态并把控制权交还给外层执行者。Rust 编译器负责生成实际的状态机代码。

所以 `.await` 的本质不是：

```text
阻塞当前线程，直到函数返回。
```

而是：

```text
尝试执行子 Future。

如果完成：
    取出结果，继续执行。

如果没有完成：
    保存当前状态，返回 Pending。

将来再次被 poll：
    继续尝试执行之前的子 Future。
```

### 5.1 立即就绪的 Future

下面这段代码：

```rust
async fn demo() {
    fn1().await;
    fn2().await;
    fn3().await;
}
```

并不意味着一定会发生三次任务切换。

假设：

```rust
async fn fn1() -> u32 {
    10
}
```

第一次 `poll()` 就会返回：

```rust
Poll::Ready(10)
```

那么 `.await` 会直接获得结果，继续向下执行。

甚至整个 `demo()` 里的所有 `.await` 都有可能在一次 `poll()` 里面执行完成。

**`.await` 是潜在的让出执行权的位置，而不是强制切换任务的指令。**

---

## 6. Waker 与任务唤醒

假设有 10000 个 Future：

```text
Future 1       Pending
Future 2       Pending
Future 3       Pending
...
Future 10000   Pending
```

Tokio 怎么知道哪个 Future 可以继续执行了？

难道不断遍历它们吗？

```rust
loop {
    for future in all_futures {
        future.poll(cx);
    }
}
```

这种方式理论上可以推动 Future，但会产生大量无效轮询，浪费 CPU。

Tokio 通常依靠事件通知来安排下一次轮询。

### 6.1 `Context` 和 `Waker`

重新看 `poll()` 的函数签名：

```rust
fn poll(
    self: Pin<&mut Self>,
    cx: &mut Context<'_>,
) -> Poll<Self::Output>
```

这里的 `cx` 是 Tokio 等执行器传给 Future 的上下文。

通过它可以得到：

```rust
let waker = cx.waker().clone();
```

**Waker 是通知执行器再次调度当前任务的句柄。**

如果通知后不再需要这个 Waker，可以调用 `wake()`，它会消耗这个句柄：

```rust
waker.wake();
```

如果还要保留句柄，则改用只借用它的 `wake_by_ref()`：

```rust
waker.wake_by_ref();
```

调用它并不意味着 Future 会立即执行，而是告诉执行器：

> 这个任务可能有新的进展了，请安排它再次执行。

### 6.2 异步定时器的实现

以一个只保存截止时间的 `SleepFuture` 为例：

```rust
struct SleepFuture {
    deadline: Instant,
}
```

它的 `poll()` 大致是：

```rust
impl Future for SleepFuture {
    type Output = ();

    fn poll(
        self: Pin<&mut Self>,
        cx: &mut Context<'_>,
    ) -> Poll<()> {
        if Instant::now() >= self.deadline {
            return Poll::Ready(());
        }

        timer.register(
            self.deadline,
            cx.waker().clone(),
        );

        Poll::Pending
    }
}
```

这里的 `timer.register()` 是伪代码，真实实现还需要处理重复注册、更新 Waker、并发竞争和取消等问题。

定时器系统内部可以概念化为：

```text
Timer
┌──────────────┬────────────────┐
│ 到期时间      │ Waker          │
├──────────────┼────────────────┤
│ 100ms        │ Task A Waker   │
│ 150ms        │ Task B Waker   │
│ 300ms        │ Task C Waker   │
│ 500ms        │ Task D Waker   │
└──────────────┴────────────────┘
```

当时间到达 100ms：

```rust
task_a_waker.wake();
```

Task A 就会被重新调度。

### 6.3 唤醒路径

```text
                 Tokio Scheduler
                        │
                        │ poll()
                        ▼
                  ┌───────────┐
                  │ DemoFuture│
                  └─────┬─────┘
                        │
                        ▼
                  ┌───────────┐
                  │ Fn1Future │
                  └─────┬─────┘
                        │
                        ▼
                  ┌───────────┐
                  │   Sleep   │
                  └─────┬─────┘
                        │
                        │ 注册 Waker
                        ▼
                  ┌───────────┐
                  │   Timer   │
                  └─────┬─────┘
                        │
                        │ 100ms 后
                        │ waker.wake()
                        ▼
                  ┌───────────┐
                  │ 就绪队列   │
                  └─────┬─────┘
                        │
                        ▼
                 Tokio Scheduler
                        │
                        └── 再次 poll()
```

**即使是最底层的 Sleep 保存了 Waker，它唤醒的也不是 Sleep 自己，而是最外层正在被调度的 Task。**

因为在这个例子中：

```text
demo.poll(cx)
    └── fn1.poll(cx)
            └── sleep.poll(cx)
```

在这个例子中，子 Future 逐层传递同一个任务上下文。Tokio 1.54.1 的 `runtime/task/harness.rs` 中，`Harness::poll_inner` 在调用任务的 Future 之前，用任务头构造 Waker，再把它放进 `Context`：

```rust
let header_ptr = self.header_ptr();
let waker_ref = waker_ref::<S>(&header_ptr);
let cx = Context::from_waker(&waker_ref);
let res = poll_future(self.core(), cx);
```

因此再次被调度之后，执行仍然从最外层 Future 的 `poll()` 进入，再根据各自的状态机，逐层找到需要继续执行的地方。

---

## 7. Future 和 Tokio Task

**Future 是计算单元，Task 是调度单元。**

### 7.1 一个任务中的多个 Future

例如：

```rust
tokio::spawn(async {
    let result = demo().await;
    println!("{:?}", result);
});
```

这里创建了一个 Task。

但是内部有很多 Future：

```text
Task A
│
└── async block Future
        │
        └── DemoFuture
                │
                ├── Fn1Future
                │       │
                │       └── SleepFuture
                │
                └── Fn2Future
                        │
                        └── SleepFuture
```

这是逻辑上的调用关系，并不意味着这些 Future 一直同时存在。

Tokio 调度器通常只关心最外层的 Task A。

它并不知道也不需要知道：

- `demo()` 有几个 `.await`。
- `fn1()` 返回什么。
- `fn2()` 什么时候被创建。
- 状态机中的变量 `a` 保存在哪里。

这些全部由编译器生成的 Future 实现负责处理。

### 7.2 `tokio::spawn` 与任务状态

执行以下调用时：

```rust
let handle = tokio::spawn(demo());
```

概念上可以理解为：

```rust
let future = demo();

let task = Task::new(future);

scheduler.schedule(task);
```

这个 Task 可以简化成下面这样的结构：

```rust
struct Task {
    state: AtomicUsize,

    future: FutureStorage,

    scheduler: SchedulerHandle,

    join_waker: Option<Waker>,
}
```

真实的 Tokio 内部实现要更复杂，涉及引用计数、原子状态、类型擦除和 UnsafeCell 等。

但是逻辑可以理解为：

```text
┌──────────────────────────────────────┐
│                Task                  │
│                                      │
│  ┌────────────────────────────────┐  │
│  │ 调度状态                        │  │
│  │ RUNNING / NOTIFIED / COMPLETE  │  │
│  └────────────────────────────────┘  │
│                                      │
│  ┌────────────────────────────────┐  │
│  │ Future                         │  │
│  │                                │  │
│  │  DemoFuture                    │  │
│  │    state: WaitingFn2           │  │
│  │    a: 10                       │  │
│  │    future2: ...                │  │
│  └────────────────────────────────┘  │
│                                      │
│  调度器引用 / 引用计数 / Join 信息     │
└──────────────────────────────────────┘
```

注意这里实际上存在**两套不同的状态机**。

| 状态机 | 负责管理什么 | 谁负责 |
|---|---|---|
| Future 状态机 | 函数执行到了哪里，局部变量是什么 | Rust 编译器 |
| Task 调度状态机 | 是否运行中、是否被通知、是否已完成 | Tokio |

这两个状态机协同工作。

例如：

```text
Task 状态：等待唤醒
Future 状态：WaitingFn2
Future 数据：a = 10
```

当 Waker 被调用：

```text
Task 状态：等待调度
Future 状态：WaitingFn2
Future 数据：a = 10
```

当 Worker 开始执行：

```text
Task 状态：运行中
Future 状态：WaitingFn2
Future 数据：a = 10
```

直到 Future 返回 `Ready`：

```text
Task 状态：完成
Future 状态：Completed
运行结果：(10, 20)
```

---

## 8. Tokio 多线程调度器

下面的程序把 `demo()` 提交给 Tokio 一万次：

```rust
#[tokio::main(worker_threads = 4)]
async fn main() {
    let mut handles = Vec::new();

    for _ in 0..10000 {
        handles.push(tokio::spawn(demo()));
    }

    for handle in handles {
        handle.await.unwrap();
    }
}
```

这里创建了：

- 10000 个 Tokio Task。
- 4 个 Tokio 异步 Worker 线程。

注意，不是创建 10000 个操作系统线程。

### 8.1 Runtime 的组成

Tokio 多线程运行时的主要结构可以概括为：

```text
                         Tokio Runtime
┌──────────────────────────────────────────────────────────────┐
│                                                              │
│                     Global Queue                             │
│              [T1][T2][T3][T4][T5] ...                        │
│                        │                                     │
│        ┌──────────┬────┴─────┬──────────┐                    │
│        ▼          ▼          ▼          ▼                    │
│                                                              │
│   ┌────────┐ ┌────────┐ ┌────────┐ ┌────────┐               │
│   │Worker 1│ │Worker 2│ │Worker 3│ │Worker 4│               │
│   │        │ │        │ │        │ │        │               │
│   │ Local  │ │ Local  │ │ Local  │ │ Local  │               │
│   │ Queue  │ │ Queue  │ │ Queue  │ │ Queue  │               │
│   │        │ │        │ │        │ │        │               │
│   │ T101   │ │ T201   │ │ T301   │ │ T401   │               │
│   │ T102   │ │ T202   │ │ T302   │ │ T402   │               │
│   │ T103   │ │ T203   │ │ T303   │ │ T403   │               │
│   └────────┘ └────────┘ └────────┘ └────────┘               │
│                                                              │
│             ┌────────────┐   ┌────────────┐                 │
│             │ I/O Driver │   │Timer Driver│                 │
│             └──────┬─────┘   └────────────┘                 │
└────────────────────┼─────────────────────────────────────────┘
                     │
                     ▼
                Operating System
```

Tokio Runtime 主要包含：

| 组件 | 作用 |
|---|---|
| Scheduler | 负责调度 Task |
| Worker | 真正执行 Future 的操作系统线程 |
| Global Queue | 多个 Worker 共享的就绪队列 |
| Local Queue | 每个 Worker 自己的就绪队列 |
| I/O Driver | 处理网络等 I/O 事件 |
| Timer Driver | 管理定时器和超时事件 |
| Waker | 将等待中的 Task 重新变成可调度状态 |

这些是逻辑组件，并不意味着每个 Driver 都有一个独立的操作系统线程。

### 8.2 Worker 的调度循环

一个 Worker 的核心逻辑可以简化为：

```rust
loop {
    let task = local_queue.pop()
        .or_else(|| global_queue.pop())
        .or_else(|| steal_from_other_workers());

    if let Some(task) = task {
        let waker = create_waker(&task);

        let mut cx = Context::from_waker(&waker);

        match task.future.poll(&mut cx) {
            Poll::Ready(result) => {
                task.complete(result);
            }

            Poll::Pending => {
                task.finish_poll();
            }
        }
    } else {
        park_or_process_events();
    }
}
```

这是简化的伪代码。

真实 Tokio 还需要定期检查全局队列和 I/O 事件，处理并发唤醒、任务取消、调度预算以及刚被唤醒任务的快速执行等逻辑。

但是最核心的逻辑就是：

```text
取出一个可运行的 Task
           │
           ▼
      调用 poll()
           │
     ┌─────┴─────┐
     ▼           ▼
   Ready       Pending
     │           │
     ▼           ▼
  完成任务     等待通知或重新调度
     │           │
     └─────┬─────┘
           ▼
      获取下一个 Task
```

Worker 每次选中一个可运行的 Task，就调用它所持有的 Future 的 `poll()`。

---

## 9. 一万个任务的调度过程

假设这 10000 个 Task 都执行第二节的 `demo()`。

### 9.1 任务创建

```text
就绪任务：

T1 T2 T3 T4 T5 T6 T7 ... T10000
```

4 个 Worker 并行获取任务：

```text
Worker 1: poll(T1) → Pending → poll(T5) → Pending → ...
Worker 2: poll(T2) → Pending → poll(T6) → Pending → ...
Worker 3: poll(T3) → Pending → poll(T7) → Pending → ...
Worker 4: poll(T4) → Pending → poll(T8) → Pending → ...
```

每个 Task 第一次被执行时，主要做的事情是：

```text
创建 fn1 Future
注册 100ms 定时器
返回 Pending
```

然后 Worker 马上去执行下一个 Task。

### 9.2 等待定时器

假设第一批执行结束后，所有 Task 都进入了等待状态：

```text
Global Queue：空

Worker 1 Local Queue：空
Worker 2 Local Queue：空
Worker 3 Local Queue：空
Worker 4 Local Queue：空
```

而定时器系统里：

```text
Timer
├── Task 1 Waker
├── Task 2 Waker
├── Task 3 Waker
├── ...
└── Task 10000 Waker
```

此时这 10000 个 Task：

- 仍然存在于内存里。
- 保存了各自的 Future 状态。
- 保存了恢复执行需要的局部变量。
- 不需要占用 10000 个线程。
- 不需要被调度器持续轮询。

如果没有其他工作，Worker 可以进入休眠或参与事件等待。

CPU 不需要为了这 10000 个等待中的 Task 一直忙碌。

### 9.3 部分任务被唤醒

假设此时只有下面几个任务的等待条件满足：

```text
Task 32
Task 89
Task 763
```

对应的 Waker 被调用：

```text
wake(Task 32)
wake(Task 89)
wake(Task 763)
```

调度器重新安排这些任务：

```text
Ready Queue

┌─────────┬─────────┬─────────┐
│ Task 32 │ Task 89 │Task 763 │
└─────────┴─────────┴─────────┘
```

Worker 获取这些任务并执行：

```text
Worker 1 → poll(Task 32)
Worker 2 → poll(Task 89)
Worker 3 → poll(Task 763)
Worker 4 → 暂时空闲
```

剩余的 9997 个 Task 不需要因为这三个事件而被重新执行。

**调度器主要处理的是当前可运行的任务，而不是反复扫描所有存活的任务。**

---

## 10. 实验：两个工作线程调度一万个任务

如果 10000 个任务都在等待，只唤醒其中 3 个，`poll()` 的总次数会增加多少？

这次实验把 Worker 数量设为 2：

```rust
#[tokio::main(worker_threads = 2)]
```

创建 10000 个 Task，每个 Task 等待一个独立的 `oneshot` Channel，并通过原子计数器记录所有这些 Task 的 `poll()` 总次数。

选择 Channel 而不是定时器，是为了精确控制哪些 Task 被唤醒。

实验执行过程：

1. 创建 10000 个 Task。
2. 每个任务第一次检查接收端得到 `Pending` 时发出就绪信号。收齐 10000 个信号后，记录初始计数。
3. 等待 100ms，期间不发送任何消息。
4. 只给其中 3 个 Task 发送消息，等这 3 个任务完成后再次读计数器。
5. 再唤醒剩余 Task，等所有任务结束后记录总次数。

实际运行输出：

```text
initial: 10000 polls, 10000 waiting

after idle 100ms: 10000 polls

after sending to three: 10003 polls, 9997 waiting

finished: 20000 polls
```

整理如下：

| 阶段 | 累计 poll 次数 | 新增 poll 次数 |
|---|---:|---:|
| 初始执行 10000 个 Task | 10000 | 10000 |
| 空闲等待 100ms | 10000 | 0 |
| 唤醒其中 3 个 Task | 10003 | 3 |
| 唤醒剩余 9997 个 Task | 20000 | 9997 |

在 100ms 的等待期间，虽然内存中存在 10000 个未完成的 Task，但是它们的 `poll` 次数没有增加。

给 3 个 Task 发送消息后，只新增了 3 次 `poll`，其余 9997 个 Task 没有被重新轮询。

这次实验直接展示了基于 Waker 的事件驱动调度。不过，实际程序可能存在额外唤醒或合并唤醒，因此不能把每次消息必然对应一次 `poll` 当成通用保证。

---

## 11. 多个 Worker 之间的协作

### 11.1 本地队列

最简单的调度器可以只使用一个全局队列：

```text
              Global Queue
                   │
       ┌───────┬───┴───┬───────┐
       ▼       ▼       ▼       ▼
      W1      W2      W3      W4
```

但是所有 Worker 都访问同一个队列，就会产生竞争。

因此 Tokio 为每个 Worker 维护自己的本地任务队列：

```text
Worker 1 → Local Queue 1
Worker 2 → Local Queue 2
Worker 3 → Local Queue 3
Worker 4 → Local Queue 4
```

Worker 通常优先处理自己的本地任务。

这样可以：

- 减少多个线程之间的竞争。
- 提高 CPU Cache 局部性。
- 降低任务入队和出队的成本。

### 11.2 工作窃取

假设某一时刻：

```text
Worker 1: [T1][T2][T3][T4][T5][T6]
Worker 2: []
Worker 3: [T7][T8]
Worker 4: []
```

Worker 1 很忙，Worker 2 却没有事情做。

那么 Worker 2 可以从 Worker 1 的队列中窃取一部分任务。

```text
                 窃取一部分
           ┌─────────────────┐
           │                 ▼
Worker 1: [T1][T2][T3]   Worker 2: [T4][T5][T6]
Worker 3: [T7]           Worker 4: [T8]
```

这就是 Work Stealing。

它允许负载在不同线程之间动态均衡。

第 4 节的线程 ID 说明，任务恢复时可以换一个 Worker。仅凭线程 ID 不能判断那一次是否发生了工作窃取。

### 11.3 全局队列

全局队列用于协调多个 Worker，以及接收来自运行时 Worker 外部的任务通知等。

以 Tokio 1.54.1 的多线程调度器为例：

- 每个 Worker 的本地队列最多容纳 256 个任务。
- 本地队列溢出时，会将其中一半任务转移到全局队列。
- Worker 会周期性检查全局队列。
- 当没有任务可执行时，尝试从其他 Worker 窃取任务。
- 窃取通常会转移目标队列中的一半任务。

这些是实现层面的策略，未来版本可以调整，并不是 Tokio API 的固定保证。

### 11.4 LIFO 快速槽

假设有两个 Task：

```text
Task A：接收网络数据
Task B：处理网络数据
```

Task A 收到数据后，通过 Channel 发送给 Task B。

```rust
sender.send(data).await;
```

Task B 被唤醒。

如果直接把 Task B 放到一个很长的队列末尾，那么它可能需要等待较长时间才能处理数据。

因此 Tokio 有一个优化叫做 LIFO Slot。

可以理解为每个 Worker 都有一个额外的快速执行位置：

```text
Worker 1
┌─────────────────────────────┐
│ 当前执行：Task A             │
├─────────────────────────────┤
│ LIFO Slot：Task B           │
├─────────────────────────────┤
│ Local Queue：T1 T2 T3 T4    │
└─────────────────────────────┘
```

Task A 执行结束或让出控制权之后，Worker 可以优先执行刚刚被它唤醒的 Task B。

这样能减少任务之间通信的延迟，并提高缓存命中率。

Tokio 同时对这种连续快速调度进行了限制，避免其他任务长期得不到执行机会。

---

## 12. 网络 I/O 的就绪通知

把之前的 `sleep()` 换成一次网络读取：

```rust
async fn fn1(stream: &mut TcpStream) -> u32 {
    let mut buf = [0u8; 4];

    stream.read_exact(&mut buf).await.unwrap();

    u32::from_be_bytes(buf)
}
```

假设现在 Socket 中没有数据。

### 12.1 阻塞式 I/O

```text
Thread 1
    │
    ▼
read(socket)
    │
    │ 等待网络数据
    │
    │ 线程阻塞
    │
    ▼
收到数据
    │
    ▼
继续执行
```

如果采用每个连接一个阻塞线程的模型，10000 个连接可能需要大量线程。

### 12.2 Tokio 异步 I/O

Tokio 使用非阻塞 I/O 和操作系统提供的事件通知机制。

在常见的平台上，底层可能使用：

| 操作系统 | 底层事件机制 |
|---|---|
| Linux | epoll |
| macOS | kqueue |
| Windows | IOCP |

以 Linux 上的就绪事件模型为例，可以简化理解为：

```text
Task A
    │
    ▼
尝试读取 Socket
    │
    ├── 读满 4 字节 → Ready
    │
    └── 还没读满，暂时没有更多数据
            │
            ▼
      注册感兴趣的事件和 Waker
            │
            ▼
         Pending
            │
            ▼
      Worker 执行其他任务
```

当网络数据到达：

```text
网卡收到数据
      │
      ▼
操作系统 TCP 协议栈
      │
      ▼
Socket 变为可读
      │
      ▼
epoll 返回对应的就绪事件
      │
      ▼
Tokio I/O Driver
      │
      ▼
找到对应的 Waker
      │
      ▼
waker.wake()
      │
      ▼
Task 重新进入可调度状态
      │
      ▼
Worker 再次 poll()
      │
      ▼
再次尝试读取数据
```

即使同时维护 10000 个 TCP 连接，也不需要让 10000 个线程分别阻塞在 `read()` 上。

操作系统负责提供 I/O 事件通知，Tokio 将事件映射到相应的 Task。

另外，Socket 可读只是表示可以尝试读取，并不保证一次就能读满 `read_exact` 要求的所有数据，因此同一个 `.await` 可能经历多次唤醒和 `Pending`。

---

## 13. 无栈协程的执行现场

Rust 的异步模型通常称为**无栈协程（Stackless Coroutine）**。

这里的无栈并不是说执行代码时不使用栈，而是说每个挂起的协程不需要保留一套独立的调用栈。

### 13.1 传统线程的调用栈

假设调用关系是：

```text
main()
    └── demo()
            └── fn1()
                    └── read()
```

如果 `read()` 阻塞，线程需要保留调用栈：

```text
Thread Stack
┌──────────────────┐
│ read() 栈帧       │
├──────────────────┤
│ fn1() 栈帧        │
├──────────────────┤
│ demo() 栈帧       │
├──────────────────┤
│ main() 栈帧       │
└──────────────────┘
```

线程恢复后，从之前的位置继续执行。

### 13.2 Rust Future 的状态存储

当 Rust Future 返回 `Pending` 后，刚才调用 `poll()` 形成的调用栈可以正常返回。

需要保留的数据存在 Future 状态机中：

```text
Task 内存
┌──────────────────────────┐
│ DemoFuture               │
│                          │
│ state: WaitingFn1        │
│                          │
│ ┌──────────────────────┐ │
│ │ Fn1Future            │ │
│ │                      │ │
│ │ state: WaitingRead   │ │
│ │ buf: [u8; 4]         │ │
│ │ read_future: ...     │ │
│ └──────────────────────┘ │
└──────────────────────────┘
```

Worker 的线程栈就可以拿去执行其他 Future。

恢复时：

```text
Worker 的调用栈重新建立

Worker
    └── demo.poll()
            └── fn1.poll()
                    └── read.poll()
```

不需要恢复之前完整的 CPU 寄存器和独立协程栈来完成这种任务切换。

所以，一个挂起的 Rust 异步任务主要只需要保存：

- Future 状态机。
- 跨暂停点存活的数据。
- Tokio 的任务调度元数据。
- 对应资源的等待注册信息。

不过，不要理解成 Future 永远很小。如果跨 `.await` 保存了很大的数组，那么对应 Future 也可能很大。

---

## 14. `Pin` 与 Future 的地址稳定性

再看 `Future::poll` 的签名：

```rust
fn poll(
    self: Pin<&mut Self>,
    cx: &mut Context<'_>,
) -> Poll<Self::Output>
```

为什么不能简单地写成：

```rust
fn poll(&mut self, cx: &mut Context<'_>)
```

原因之一就是异步状态机可能产生**自引用结构**。

例如：

```rust
async fn demo() {
    let data = String::from("hello");

    let reference = &data;

    fn1().await;

    println!("{}", reference);
}
```

因为 `reference` 在 `.await` 后还要被使用，所以编译器生成的状态机可能需要同时保存：

```text
DemoFuture
┌──────────────────────────┐
│ data: String             │◄─────┐
│                          │      │
│ reference: &String ──────┼──────┘
│                          │
│ future1: Fn1Future       │
└──────────────────────────┘
```

如果这个 Future 在建立内部引用之后，被直接移动到另一个内存地址：

```text
旧地址：0x1000

data       位于 0x1000
reference  指向 0x1000

              移动对象
                 │
                 ▼

新地址：0x2000

data       位于 0x2000
reference  仍然指向 0x1000
```

内部引用就可能失效。

`Pin` 用来约束这类依赖稳定内存地址的对象，防止它们在被固定后被不安全地移动。

这里要区分两个概念：

**Future 在不同线程上执行，不等于 Future 对象在内存中被移动。**

例如：

```text
              Task 所在堆内存
                 0x1000
                    ▲
                    │
          ┌─────────┴─────────┐
          │                   │
       Worker 1            Worker 2
       第一次 poll          第二次 poll
```

两个线程可以先后访问同一个固定地址上的 Future。

- `Pin` 解决的是地址稳定性问题。
- `Send` 解决的是跨线程转移安全性问题。
- Tokio 的 Task 调度状态保证不会有两个 Worker 同时对同一个 Task 的 Future 执行 `poll()`。

---

## 15. Tokio 的协作式调度

**Tokio 主要采用协作式调度。**

这与操作系统对线程的抢占式调度不同。

例如：

```rust
async fn bad_task() {
    loop {
        do_some_calculation();
    }
}
```

这个 Future 一旦进入 `poll()`，就可能永远不返回。

Worker 就无法继续获取其他 Task。

```text
Worker 1
    │
    ▼
poll(bad_task)
    │
    ▼
无限循环
    │
    │ 无法返回
    │
    ▼
其他 Task 无法在这个 Worker 上执行
```

如果只有一个 Worker，就可能导致整个异步运行时无法继续推进其他任务。

即便使用 `.await`，也不一定能避免这个问题，因为 `.await` 可能立即返回 Ready。

为了解决部分场景下的饥饿问题，Tokio 实现了 Cooperative Scheduling，也就是协作式调度预算。

部分 Tokio 异步资源会消耗任务的操作预算，当预算耗尽时，主动让任务将控制权交还给调度器。

但 Tokio 无法依靠这个机制强制打断任意纯 CPU 循环。

对于较长时间的 CPU 密集型计算，可以考虑：

```rust
tokio::task::spawn_blocking(|| {
    heavy_calculation()
}).await.unwrap();
```

或者合理限制 CPU 计算的并发度，使用专门的计算线程池。

对于需要主动让出执行权的异步循环，可以使用：

```rust
async fn task() {
    loop {
        do_some_calculation();

        tokio::task::yield_now().await;
    }
}
```

**尽量让每一次 `poll()` 都快速返回。**

---

## 16. 串行等待、并发与并行

再看第二节中依次调用 `fn1()` 和 `fn2()` 的 `demo()`：

```rust
async fn demo() -> (u32, u32) {
    let a = fn1().await;
    let b = fn2().await;
    (a, b)
}
```

虽然它是异步函数，但是内部的两个操作是串行的。

```text
fn1  ██████████
                fn2  ████████████████████

      100ms              200ms

总耗时 ≈ 300ms
```

原因是只有当 `fn1()` 完成后，状态机才会创建并执行 `fn2()`。

如果两个函数之间没有依赖关系，可以使用：

```rust
async fn demo() -> (u32, u32) {
    tokio::join!(fn1(), fn2())
}
```

这时：

```text
fn1  ██████████

fn2  ████████████████████

总耗时 ≈ 200ms
```

### 16.1 `join!` 的并发执行

可以把它理解成生成了一个新的组合 Future：

```rust
struct JoinFuture {
    future1: Fn1Future,
    future2: Fn2Future,

    result1: Option<u32>,
    result2: Option<u32>,
}
```

每次被 `poll()` 时，它都会尝试推进尚未完成的子 Future。

概念上：

```rust
fn poll(&mut self, cx: &mut Context<'_>) -> Poll<(u32, u32)> {
    if self.result1.is_none() {
        if let Poll::Ready(a) = self.future1.poll(cx) {
            self.result1 = Some(a);
        }
    }

    if self.result2.is_none() {
        if let Poll::Ready(b) = self.future2.poll(cx) {
            self.result2 = Some(b);
        }
    }

    match (self.result1, self.result2) {
        (Some(a), Some(b)) => Poll::Ready((a, b)),
        _ => Poll::Pending,
    }
}
```

上面依然是省略 Pin 等细节的伪代码。

注意，`join!` 并不会为每个分支分别创建 Tokio Task，而是在同一个 Task 内并发推进多个 Future。

### 16.2 `spawn` 的独立调度

```rust
async fn demo() -> (u32, u32) {
    let task1 = tokio::spawn(fn1());
    let task2 = tokio::spawn(fn2());

    let a = task1.await.unwrap();
    let b = task2.await.unwrap();

    (a, b)
}
```

虽然代码先等 `task1`，再等 `task2`，但在第一次 `.await` 之前，两个任务都已经提交。等待结果有先后，任务却可以同时推进，也可以被 Tokio 调度到不同的 Worker 上并行执行。

三者对比：

| 写法 | 子操作关系 | 新增 Task 数 | 多核并行可能性 | 示例耗时 |
|---|---|---:|---|---:|
| 连续 `.await` | 串行 | 0 | 否 | 约 300ms |
| `tokio::join!` | 并发 | 0 | 同一 Task 的分支不能并行 | 约 200ms |
| `tokio::spawn` 两次 | 独立调度 | 2 | 可以 | 约 200ms |

对于以等待为主的异步 I/O，即使只有一个线程，也可以实现非常高的并发。

---

## 17. 从创建 Future 到任务完成

回到第 2 节的串行版 `demo()`，从提交任务开始，把两次等待连起来看：

```rust
let handle = tokio::spawn(demo());
```

整个生命周期如下：

```text
                    ① 调用 demo()
                          │
                          ▼
                 创建 DemoFuture
                 初始状态：Start
                          │
                          ▼
                   ② tokio::spawn
                          │
                          ▼
                创建 Tokio Task
                保存 Future 和调度状态
                          │
                          ▼
                    ③ 进入就绪队列
                          │
                          ▼
                    ④ Worker 取出
                          │
                          ▼
                    创建 Context
                    绑定 Task Waker
                          │
                          ▼
                    ⑤ demo.poll()
                          │
                          ▼
                       fn1.poll()
                          │
                          ▼
                      sleep.poll()
                          │
                          ▼
                    ⑥ 注册 Waker
                          │
                          ▼
                       Pending
                          │
                          ▼
                  保存 Future 状态
                  Worker 执行其他任务
                          │
                      ......等待......
                          │
                          ▼
                    ⑦ 定时器到期
                          │
                          ▼
                     waker.wake()
                          │
                          ▼
                    Task 重新就绪
                          │
                          ▼
                    ⑧ Worker 取出
                          │
                          ▼
                     demo.poll()
                          │
                          ▼
                    fn1 Ready(10)
                          │
                          ▼
                       保存 a=10
                          │
                          ▼
                      fn2.poll()
                          │
                          ▼
                       Pending
                          │
                      ......等待......
                          │
                          ▼
                    ⑨ 再次唤醒
                          │
                          ▼
                     demo.poll()
                          │
                          ▼
                    fn2 Ready(20)
                          │
                          ▼
                  Ready((10, 20))
                          │
                          ▼
                    ⑩ Task 完成
                          │
                          ▼
                   通知 JoinHandle
```

---

## 18. Tokio 源码阅读路径

以下路径对应 Tokio 1.54.1。

| 阅读顺序 | 关键源码 | 重点理解 |
|---|---|---|
| 1 | `tokio/src/task/spawn.rs` | Task 是如何创建的 |
| 2 | `tokio/src/runtime/task/harness.rs` | 谁调用了 Future 的 poll |
| 3 | `tokio/src/runtime/task/waker.rs` | Waker 是如何绑定 Task 的 |
| 4 | `tokio/src/runtime/task/state.rs` | 如何管理并发唤醒和运行状态 |
| 5 | `tokio/src/runtime/scheduler/multi_thread/worker.rs` | Worker 如何执行调度循环 |
| 6 | `tokio/src/runtime/time/entry.rs` | 定时器如何注册 Waker |

可以先读 `harness.rs` 和 `worker.rs`：前者负责轮询任务，后者决定接下来执行哪个任务。

---

## 19. 异步执行中的关键概念

| 概念 | 本质 |
|---|---|
| `async fn` | 创建 Future 的函数 |
| Future | 保存执行进度和必要数据的状态机 |
| `.await` | 尝试推进子 Future，必要时暂停 |
| `poll()` | 推动状态机继续执行 |
| `Pending` | 暂时无法继续，将控制权交还执行器 |
| `Ready` | 当前 Future 已经执行完成 |
| `Waker` | 通知执行器重新调度 Task |
| `Task` | 被 Tokio 独立调度的执行单元 |
| `Worker` | 真正执行代码的操作系统线程 |
| `Scheduler` | 决定哪个 Worker 执行哪个 Task |
| `Driver` | 将 I/O、定时器事件转换成任务通知 |
| `Work Stealing` | 在多个 Worker 之间动态平衡负载 |

回到第一个例子，定时器到期后，「进入 fn1」没有再打印一次。执行进度保存在 Future 里；等任务再次得到执行机会，线程从挂起的 `.await` 处继续。

## 参考资料

- [Rust 标准库：Future 与 poll](https://doc.rust-lang.org/std/future/trait.Future.html)
- [Rust 语言参考：await 表达式](https://doc.rust-lang.org/reference/expressions/await-expr.html)
- [Tokio 教程：Async in depth](https://tokio.rs/tokio/tutorial/async)
- [Tokio 教程：Spawning](https://tokio.rs/tokio/tutorial/spawning)
- [Tokio 1.54.1：Runtime 的调度机制](https://docs.rs/tokio/1.54.1/tokio/runtime/index.html)
- [Tokio 1.54.1：协作式调度](https://docs.rs/tokio/1.54.1/tokio/task/coop/index.html)
- [Tokio 1.54.1：join!](https://docs.rs/tokio/1.54.1/tokio/macro.join.html)
- [Tokio 1.54.1 源码：任务的 Waker 与 Context](https://github.com/tokio-rs/tokio/blob/b53b2001ed2ccfd9b87e32a0c6da1a1eebdc80b8/tokio/src/runtime/task/harness.rs#L207-L210)
