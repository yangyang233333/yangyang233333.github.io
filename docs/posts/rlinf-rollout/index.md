---
title: "RLinf 源码解析：48 个动作块，为什么要发 49 条消息？"
date: 2026-12-22
tags: ["RLinf", "强化学习", "具身智能", "PPO", "AI Infra"]
description: "沿着 π₀.₅ 在 LIBERO 中的一轮采样，追踪 RLinf 如何传递观测、拼接轨迹，以及最后一条消息怎样影响 PPO 训练。"
---

从机器人采样时多发的一条消息，看 RLinf 如何把动作和奖励拼成训练轨迹。

假设机械臂要把杯子放进托盘。模型看一眼桌面，给出接下来 5 步的动作。等机械臂走完这 5 步，模拟器才把结果发回来：杯子到底有没有放进去？

RLinf 的 LIBERO 示例每轮采样安排了 240 步，模型只需要给出 48 个动作块（action chunk），环境却要向推理端发 **49 条消息**。最后一条只交回执行结果，不再请求动作。一次训练步要收齐 8 轮数据，哪怕只漏掉最后一轮的收尾消息，训练端也拿不到完整轨迹。

## 1. 一次 PPO 训练的分工

RLinf 是一个分布式强化学习框架，既能训练调用工具的语言模型，也能训练控制机器人的策略。仓库提交 `7f0c90f` 里的 `libero_spatial_ppo_openpi_pi05.yaml` 用近端策略优化（PPO）训练视觉语言动作模型 π₀.₅。下文只讨论这份配置对应的同步训练路径：使用 Hugging Face 推理后端，采样和策略更新不重叠，环境与推理进程之间按固定路线通信。

这条路径有三组工作进程。**Env** 运行模拟器，执行动作并记录奖励。**Rollout** 用策略模型推理，决定下一步怎么动。**Actor** 用采回的轨迹更新模型参数。

### 1.1 进程和 GPU

`train_embodied_agent.py` 的 `main` 先解析进程和设备的对应关系，再启动各组进程。以 Rollout 为例：

```python
rollout_placement = component_placement.get_strategy("rollout")
rollout_worker_cls = get_rollout_backend_worker(cfg)
rollout_group = rollout_worker_cls.create_group(cfg, component_placement).launch(
    cluster,
    name=cfg.rollout.group_name,
    placement_strategy=rollout_placement,
)
```

示例继承了 `cluster/collocated.yaml`。其中 `actor,env,rollout: all` 把三组进程放到同一组 GPU 上。三种职责不需要各占一张卡。

![四张 GPU 上，模拟器与策略推理交替工作，采样完成后进入训练](collocate.png)

图 1. RLinf 官方文档中的共置示意图。横向是时间，红色是环境，蓝色是推理，黄色是训练。四张卡只用来说明布局。

### 1.2 三条数据通道

进程启动后，`EmbodiedRunner._run_steps` 负责协调训练。它调用 `env.interact`，随后就启动推理，不必先等环境把一轮跑完。否则环境正等第一组动作，推理端却还没开始工作。

```python
env_handle: Handle = self.env.interact(
    input_channel=self.env_channel,
    rollout_channel=self.rollout_channel,
    reward_channel=self.reward_channel,
)
rollout_handle: Handle | None = None
if self.session_server is None:
    rollout_handle = self._rollout_data_worker.generate(
        input_channel=self.rollout_channel,
        output_channel=self.env_channel,
        actor_channel=self.actor_channel,
    )
```

这里的 `Channel` 按接收方命名。`rollout_channel` 把观测送到 Rollout，`env_channel` 把动作送回 Env。`actor_channel` 把策略输出和环境反馈拼成轨迹，再送到训练端。示例直接用环境奖励，不另起奖励模型，所以 `reward_channel` 为空。

这正是 RLinf 把工作流分成宏观和微观两层的意思，论文称之为 M2Flow。Runner 规定哪几组进程在什么时候通信，至于一批观测发给哪些进程、回来的数据怎么合并，则交给设备布局和通道处理。Runner 不用亲自接收每一帧图像。

## 2. 第 49 条消息

### 2.1 动作块与采样轮次

`EnvWorker.__init__` 用每轮的环境步数除以一个动作块包含的步数：

```python
self.n_train_chunk_steps = (
    self.train_assignment.cfg.max_steps_per_rollout_epoch
    // self.model_cfg.num_action_chunks
)
```

`libero_spatial.yaml` 给出每轮 240 步，π₀.₅ 的示例把 `num_action_chunks` 设为 5。这个字段的名字有点绕，它在这里是除数，表示一次下发 5 步动作。算出来的 48 才是每轮的块数。

这份配置并行运行 64 个训练环境。一个环境进程（`env_rank`）可以把自己负责的环境再分成几批，分批和模型交互，用 `stage_id` 区分。示例只有一个阶段，`stage_id` 固定为 0。

把一个 `(env_rank, stage_id)` 称为一个**采样来源**。下表数的是单个来源在一轮采样中发出的逻辑消息，不是网络包数或模型前向次数。一条消息可以带上整批观测，不需要再乘并行环境数。块编号从 0 开始。

| 消息 | 带回的执行结果 | 向 Rollout 请求的动作 |
| --- | --- | --- |
| 第 1 条 | 只有初始观测 | 块 0 |
| 第 2 条 | 块 0 的结果 | 块 1 |
| 第 48 条 | 块 46 的结果 | 块 47 |
| 第 49 条 | 块 47 的结果 | 不再请求 |

### 2.2 一条消息里的两个编号

开头，`EnvWorker._send_train_bootstrap` 给第一个请求分配块号 0。机械臂还没动过，`policy_input.env_parts` 里只有一个 `None`。

```python
policy_input.env_parts = [None]
self._send_policy_input(
    rollout_channel,
    policy_input,
    stage_id,
    key,
)
```

执行完一个动作块后，`_publish_step` 要同时处理两件事。刚拿到的奖励属于当前块，下一次动作请求属于下一块。代码用 `key` 和 `next_key` 区分两者。前者记录训练步、采样轮次、环境进程、环境批次和动作块的编号。

```python
key = TrajectoryKey(
    self._trajectory_step, epoch_id, self._rank, stage_id, chunk_id
)
source = TrajectorySource(key=key, size=self.train_num_envs_per_stage)
is_last = chunk_id == self.n_train_chunk_steps - 1
```

只有后面还有动作要执行时，才会生成下一块的 `next_key`：

```python
next_key = None
if not is_last:
    next_key = TrajectoryKey(
        self._trajectory_step,
        epoch_id,
        self._rank,
        stage_id,
        chunk_id + 1,
    )
```

环境把本次执行结果封装成 `EnvPart`，随新观测一起发出去。到了块 47，`next_key` 留空，发送照常进行。

```python
policy_input.env_parts = [env_part]
policy_input.is_last = is_last
self._send_policy_input(
    rollout_channel,
    policy_input,
    stage_id,
    next_key,
)
```

### 2.3 轮次结束与任务终止

Rollout 的 `MultiStepRolloutWorker._serve_step` 把同一批输入分成两组。普通请求放进 `requests`，收尾消息放进 `finals`，并把对应来源还欠的收尾消息数减一。

```python
for env_rank, item in zip(peers, received):
    if not item.is_last:
        requests.append(item)
        request_ranks.append(env_rank)
        continue
    # The final message closes the last chunk without requesting actions.
    finals.append(item)
    final_ranks.append(env_rank)
    left[env_rank] -= 1
self._publish_final_inputs(finals, final_ranks, actor_channel)
if not requests:
    continue
```

如果这批全是收尾消息，程序就跳过后面的动作请求处理。**不回动作，仍然可能要跑模型。** PPO 用状态价值估计从当前状态出发，未来还能拿到多少折扣后的奖励。`_publish_env_part` 处理需要估值的反馈时，有现成的结果就复用，否则调用 `_predict_bootstrap`：

```python
result = (
    bootstrap_result
    if bootstrap_result is not None
    else self._predict_bootstrap(next_obs, policy_kwargs)
)
values = result.get("prev_values")
```

还要区分 `is_last` 和 `done`。前者看采样轮次的块号，后者来自各个环境的执行结果。机械臂可能提前把杯子放进托盘，但这不会把当前块的编号变成 47。

## 3. Actor 通道里的轨迹拼接

### 3.1 同一个动作的两半

在第 2 条消息到达时，Rollout 已经知道块 0 的执行结果，也能预测块 1 的动作。`_serve_policy_inputs` 先把新产生的策略数据 `PolicyPart` 写进 Actor 通道，再处理消息带回的环境数据：

```python
actor_channel.put(trajectory_part, async_op=True)
# Attached parts close previously executed chunks.
self._publish_env_parts(
    policy_input, forward_inputs, actor_channel, dict(policy_fields)
)
```

这样一来，Actor 通道里相邻的两份数据可能是**块 1 的策略输出和块 0 的环境反馈**。如果按到达顺序两两配对，奖励就会算到下一组动作头上。

`EmbodiedRunner` 创建通道时指定了收集器 `collector` 和分发器 `dispatcher`。这里唯一的生产者是 Rollout 进程组，环境的反馈也由它转交。

```python
self.actor_channel = Channel.create(
    "Actor",
    collector=select_trajectory_collector(self.cfg),
    dispatcher=select_trajectory_dispatcher(self.cfg),
    cfg=self.cfg,
    producers=[self._rollout_data_worker],
    consumers=[self.actor],
)
```

`embodied_trajectory.py` 里的 `ChunkJoiner._try_complete` 按同一个 `TrajectoryKey` 查两张表。策略侧有动作和旧策略的对数概率等信息，环境侧有奖励和终止标志。少了任意一半，就先不交付这个块。

```python
policy = self._policy_parts.get(key)
env = self._env_parts.get(key)
if policy is None or env is None:
    return None
```

如果同一批环境的数据在路由时又被切成几片，还要先恢复批内顺序。`_merge_fragments` 按偏移量排序，检查各片能否首尾相接。

```python
fragments.sort(key=lambda item: item.sources[0].offset)
offsets = [item.sources[0].offset for item in fragments]
sizes = [item.sources[0].size for item in fragments]
if any(offset != sum(sizes[:index]) for index, offset in enumerate(offsets)):
    raise ValueError(f"Non-contiguous trajectory fragments: {offsets}.")
```

仓库的乱序测试让偏移 1 的动作 `11` 先到，偏移 0 的动作 `10` 后到。收到这两片还没有输出。等环境反馈到了，断言检查动作顺序为 `10, 11`。这里验证的是**同一块内的批次分片**，不能据此推断不同时间的动作块也能任意乱序。

### 3.2 一个块和一条轨迹

`TrajectoryCollector.collect` 拿到配好的块后，先交给输出模块，再调用 `acknowledge` 从两张表中删除这一对。这里确认的是收集器已经处理了这个块，不代表 Actor 已经收到轨迹。

```python
for chunk in self._joiner.push(item):
    # Commit join state only after accumulation/materialization succeeds.
    outputs = list(self._output.emit(chunk))
    self._joiner.acknowledge(chunk.key)
    yield from outputs
```

普通训练用 `RolloutOutput`。它继承的 `emit` 方法把块存进累加器。只要块数还没达到预期，就直接返回，Actor 此时拿不到分片。

```python
self._append_chunk(accumulator, chunk)
self._completed_keys.add(chunk.key)

if self._scope_key_count(scope) != self._expected_key_count(scope):
    return
```

`_expected_key_count` 计算一个来源在一次训练步里要交齐多少块：

```python
return spec.cfg.rollout_epoch * self._geometry.chunk_count(env_rank)
```

示例的 `rollout_epoch` 是 8。所以同一个来源要交齐 `8 × 48 = 384` 个块，才会把轨迹切成分片发给 Actor。**第 49 条消息只结束第一轮采样，不触发一次 PPO 更新。** 其他来源可以各自凑齐、各自交付。

### 3.3 少发一条消息的对照实验

这个 CPU 实验只保留一个采样来源、一个环境和一个 Actor 分片，仍然采 8 轮，每轮 48 块。实验从固定版本提取 `_send_train_bootstrap`、`_publish_step` 和 `_serve_step`，用内存列表代替网络，记录普通请求和收尾消息。再把合成的策略输出和环境结果交给同版本的 `TrajectoryCollector`。两次输入只差最后一条消息。

| 检查项 | 完整输入 | 去掉末条 |
| --- | --- | --- |
| 环境发出的逻辑消息 | 392 | 391 |
| 请求动作的消息 | 384 | 384 |
| 收尾消息 | 8 | 7 |
| 收集器输出的轨迹分片 | 1 | 0 |
| 缺少环境反馈的策略块 | 0 | 1 |

少掉的那一半属于第 8 轮的块 47。Rollout 仍在等一次收尾，收集器也缺这块的环境反馈。这个实验只检查消息分流和轨迹拼接，没有启动 Ray、仿真器或 GPU 训练，也不测试网络故障恢复。

## 4. 从轨迹到策略更新

Actor 的 `recv_rollout_trajectories` 按预期的分片数收数据。它拿到的是 `Trajectory`，不用再配对 `PolicyPart` 和 `EnvPart`。

```python
for _ in range(self._rollout_geometry.shards_per_actor()):
    trajectory: Trajectory = await input_channel.get(async_op=True).async_wait()
    trajectories[trajectory.env_name].append(trajectory)
```

PPO 要知道某个动作比原先预期好多少，这个差别叫优势。示例按块汇总奖励，用广义优势估计（GAE）计算优势。沿用刚才的单环境实验，把 8 轮采样并排放到批次维度上。奖励张量的形状是 `[48, 8]`，状态价值和终止标志的形状却都是 `[49, 8]`。第一个维度表示时间，第二个维度的 8 表示 8 轮采样。

这是因为 48 个动作块有 49 个边界。最左边是初始状态，最右边是块 47 执行后的状态。`Trajectory.from_steps` 记录每块开始前的估值，在轮末再追加一个执行后的估值：

```python
for step in steps:
    if step.prev_values is not None:
        values.append(step.prev_values)
    if step.final_prev_values is not None:
        values.append(step.final_prev_values)
```

`advantages.py` 的 `compute_gae_advantages_and_returns` 从后往前算。这里模型有价值头，走 `else` 分支。先算块 47，下面的 `step + 1` 正好指向第 49 个状态。

```python
if critic_free:
    delta = rewards[step]
else:
    delta = (
        rewards[step]
        + gamma * values[step + 1] * (~dones[step + 1])
        - values[step]
    )

gae = delta + gamma * gae_lambda * (~dones[step + 1]) * gae
```

假设最后一块奖励为 1，执行前估值为 0.4，执行后估值为 0.5，折扣系数 `gamma` 为 0.99。如果下一状态还没终止，差值是 `1 + 0.99 × 0.5 − 0.4 = 1.095`。如果 `done` 为真，后一项估值被屏蔽，差值是 `1 − 0.4 = 0.6`。即使估值被屏蔽，最后一块的奖励和终止标志仍得送回来。

最后一块的 `gae` 从零开始累加，所以归一化前的优势就等于这个差值。再往前算块 46 时，如果中间没有终止，就把块 47 的优势乘上 `gamma × gae_lambda`，加到块 46 自己的差值上。这样，杯子最终有没有放稳，也会影响对之前那次抓取动作的评价。

同步路径上，Runner 等 Actor 收完数据、Rollout 结束，再计算优势和回报，随后启动训练：

```python
actor_recv_handle.wait()
rollout_handle.wait()
```

```python
with self.timer("cal_adv_and_returns"):
    actor_rollout_metrics = (
        self.actor.compute_advantages_and_returns().wait()
    )

# actor training.
with self.timer("actor_training"):
    actor_training_handle: Handle = self.actor.run_training()
```

## 5. GPU 布局与采样吞吐

训练要等采样，能不能让模拟器和推理各用一部分 GPU，同时处理不同批次？RLinf 的混合布局就是这样安排的。采样时两组进程通过队列交换数据，训练时 Actor 再用全部 GPU。

![混合布局中，两张卡运行模拟器，两张卡进行策略推理，训练时使用全部四张卡](hybrid.png)

图 2. RLinf 官方文档中的混合布局。灰色是数据队列。对同一台机械臂，下一次观测仍然要等上一次动作执行完。

OSDI 2026 论文第 5.1.3 节给出了两组方向相反的结果。吞吐按每次迭代完成的环境步数除以整次迭代耗时计算，包含训练时间。以下是论文数据，不是前面 π₀.₅ 示例的实测值。

**ManiSkill 上，混合布局更快。** OpenVLA 使用 256 个并行环境，每次迭代各走 80 步。在 8、16、32 张 GPU 的实验中，混合布局比按时间共享 GPU 的布局吞吐高 52.2% 至 69.1%。作者把优势归因于显存：给模拟器单独分卡后，模拟器和模型不必在同一张卡上争显存，可以容纳更多并行环境。

**LIBERO 上，按时间共享 GPU 更快。** OpenVLA-OFT 使用 512 个并行环境，每次迭代各走 64 步。这里模拟器更吃 CPU。论文报告，把环境限制在部分 GPU 对应的进程上，反而没能用足 CPU 核心，混合布局的采样更慢。

所以，看到 `actor_recv_handle.wait()` 耗时长，先按来源核对收尾消息和轨迹分片。如果 384 次动作请求都到了，收尾却只有 7 次，给推理再加一张卡也补不上最后一块反馈。消息齐全，再对照环境步进耗时、推理耗时和 CPU 利用率，决定值不值得拆卡。

## 参考资料

代码摘自 RLinf，Copyright 2025、2026 The RLinf Authors。两幅图由项目原始 SVG 转为 PNG。代码与原图采用 Apache License 2.0。

- [RLinf 项目与固定版本 7f0c90f](https://github.com/RLinf/RLinf/tree/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e) · [许可证全文](https://yangyang233333.github.io/posts/rlinf-rollout/rlinf-license.txt)
- [π₀.₅ 的 PPO 配置](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/examples/embodiment/config/libero_spatial_ppo_openpi_pi05.yaml#L1-L57) · [环境步数](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/examples/embodiment/config/env/libero_spatial.yaml#L1-L9) · [默认布局](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/examples/embodiment/config/cluster/collocated.yaml#L1-L3)
- [工作进程的启动](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/examples/embodiment/train_embodied_agent.py#L143-L182) · [Actor 通道](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/runners/embodied_runner.py#L118-L141) · [同步训练主循环](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/runners/embodied_runner.py#L665-L753)
- [Env 的动作块数](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/env/env_worker.py#L220-L225) · [初始请求和后续反馈](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/env/env_worker.py#L1130-L1359)
- [Rollout 的写入顺序](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/rollout/hf/huggingface_worker.py#L1369-L1422) · [请求和收尾分流](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/rollout/hf/huggingface_worker.py#L1583-L1637) · [轮末估值](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/rollout/hf/huggingface_worker.py#L915-L978)
- [收集器和按键配对](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/data/schema/embodied_trajectory.py#L218-L392) · [普通轨迹的输出条件](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/data/schema/embodied_trajectory.py#L437-L561) · [乱序与异常测试](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/tests/unit_tests/test_data.py#L2455-L2536)
- [Actor 接收轨迹](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/workers/actor/embodied_fsdp_actor_worker.py#L419-L469) · [轨迹中的状态价值](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/data/schema/embodied_types.py#L932-L987) · [按块整理张量](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/algorithms/utils.py#L139-L204) · [GAE](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/rlinf/algorithms/advantages.py#L29-L91)
- [RLinf 官方文档：三种 GPU 布局及原图](https://github.com/RLinf/RLinf/blob/7f0c90ffb4adf23826d20b3950297d73e9b4ac6e/docs/source-en/rst_source/concepts/execution_modes.rst#L30-L107)
- [Chao Yu 等，RLinf: Flexible and Efficient Large-Scale Reinforcement Learning via Macro-to-Micro Flow Transformation，OSDI 2026，第 840–841 页，图 14、15](https://www.usenix.org/system/files/osdi26-yu-chao.pdf#page=13)
