# 运行时策略（RuntimePolicy）

> P0 的第一版：吞吐 / 实时 / 倍速三种业务模式共用的**调度、时钟、队列、批处理和 EOS**。
> Executor profile（serial/inline/pool/per-stage）决定线程结构；RuntimePolicy
> 决定“什么时候跑、跑多快、队列满了怎么办”。

## 1. 三种模式

| 模式 | 时间基 | 源 pacing | 队列/丢弃 | 适用 |
| --- | --- | --- | --- | --- |
| `throughput` | 无墙钟 | ASAP，不等待 | 深队列，通常 `block` | 文件转码、离线处理 |
| `realtime` | `media_clock` rate=1 | 按源 fps 的绝对 deadline | 浅队列，通常 `drop-oldest` | 采集、直播 |
| `playback` | `media_clock` rate=N | deadline = 媒体 PTS / rate | 浅队列，drop/补帧 | 本地倍速播放 |

关键点：

- 三种模式**不是三个 Executor**，同一个 profile 可以配不同模式；
- 三种模式**不是节点内部 sleep**，源由 Graph 的 `produceSource()` 调度；
- `throughput` 下源不被 fps 限制，`video.source` 可以远快于实时。

## 2. 配置

```json
{
  "executor": {
    "profile": "per-stage"
  },
  "runtime": {
    "mode": "realtime",
    "clock": "realtime",
    "rate": 1.0,
    "latencyBudgetMs": 80,
    "batch": 1,
    "queue": {
      "capacity": 2,
      "policy": "drop-oldest"
    }
  }
}
```

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `mode` | `realtime` | `throughput` / `realtime` / `playback` |
| `clock` | `realtime` | `realtime` / `media`（P0 两者同源，预留音频主时钟） |
| `rate` | 1.0 | 仅 `playback` 生效；0.5=慢放，2=快放 |
| `latencyBudgetMs` | 0 | 源落后超过预算时重置 deadline（0=不重置） |
| `batch` | 8 | 每节点每次 process 的最大帧数 |
| `queue.capacity` | 0 | >0 时覆盖所有节点输入/输出容量 |
| `queue.policy` | `block` | `block` / `drop-oldest` / `drop-newest` |
| `queue.backend` | `auto` | `auto` / `mutex` / `spsc` / `latest` / `mpmc` |
| `queue.owner` | `node` | `node` / `graph`（Graph-owned EdgeQueue） |
| `queue.shareFanout` | false | Graph-owned fanout 零拷贝共享；默认 clone 分支 |
| `queue.edgeStats` | false | 开启才记录边级 pushed/popped/dropped/backpressure/延迟（Graph-owned） |

`queue.owner=graph`：

- 每条边一个 SPSC EdgeQueue；
- Graph 直接调用节点的 `processFrame/produceFrame`，不经过节点内部队列；
- 第一版支持：`serial/inline/per-stage`、video/audio、source、外部 push/pull、fanout、multi-input、EOS；
- 边策略取下游节点的 `queue.policy/backend`：block/latest/drop-newest；
- fanout 默认 clone，`shareFanout=true` 时共享帧（只读分支使用）；
- source pacing 以 produce 开始时间为基准，screen 阻塞采集不会叠加到下一帧间隔；
- 只支持 `block`；source/per-stage/audio 后续扩展；
- 外部 producer/consumer 必须各自单线程。

节点可覆盖全局队列设置：

```json
{
  "id": "display",
  "type": "video.display",
  "queue": { "backend": "latest", "capacity": 2 }
}
```

优先级：`节点 queue.*` > `runtime.queue.*` > 节点顶层
`inputCapacity/outputCapacity`。`queue.capacity` 同时覆盖输入/输出容量；
没有 `queue.capacity` 时保留节点独立的 `inputCapacity/outputCapacity`。

`queue.backend=auto`：

- 单输入（in-degree <= 1）且非 pool：`spsc`；`drop-oldest` 时用 `latest`；
- 多上游 2–3：`mutex`；
- 多上游 >=4：`mpmc`（4P1C 基准下 MPMC 略优于 mutex，node 输入只有一个消费者）；
- 池：`mutex`（按上述入度规则处理 4+）；
- MPMC 并非普适默认：2P/4P2C/4P4C 下 mutex 更快。

`queue.backend=latest`：

- 使用 `LatestSlot`（三缓冲）实现 drop-oldest，只保留最新帧；
- 自动强制 `queue.policy=drop-oldest`；
- 只允许 serial/inline/per-stage，且节点 in-degree <= 1；
- 不保证 FIFO/帧数守恒，适合直播/预览；
- 外部 producer/consumer 仍需各自单线程。

`queue.backend=mpmc`：

- 使用 Vyukov bounded MPMC，支持多上游 fan-in / 外部多线程 push；
- 只支持 `block` / `drop-newest`，不支持 `drop-oldest`（用 latest）；
- lock-free 非 wait-free；低竞争下 4P4C 可能慢于 mutex（见 benchmark）。

`queue.backend=spsc` 当前限制：

- 只允许 `serial` / `inline` / `per-stage`；
- 只对 in-degree <= 1 的节点启用，多上游自动退回 mutex；
- 外部 push/pull 必须各自单生产者/单消费者；
- 不支持 `drop-oldest`（改用 `backend=latest` 的 LatestSlot 语义）；
- 这是迁移 Phase 1/2 的原型，不是最终 Graph-owned EdgeQueue。

P0 的 `playback.rate` 只改变**调度速度**；PTS 缩放、音频重采样/time-stretch、
seek 仍属于 P1。

## 3. 时钟与源 deadline

`media_clock` 使用 steady_clock 作为时间源，`rate` 控制媒体时间相对墙钟的速率；
`nowUs()` 走 seqlock + 整数定点 rate，热路径不加 mutex：

```text
mediaNow = base + (wallNow - wallStart) * rate
due = nextSourceUs
```

源调度：

```text
throughput:  always due
realtime:    mediaNow >= nextSourceUs
playback:    mediaNow >= nextSourceUs（rate 已由 clock 缩放）
```

`markSourceProduced()`：

```text
intervalUs = 1e6 / sourceFps
nextSourceUs = produceStartUs + intervalUs
```

- 用 `produce` 开始时间而不是结束时间，阻塞采集不会把帧间隔叠加成半速；
- 落后超过 `latencyBudgetMs` 时把 deadline 拉到当前时间，避免恢复后补帧风暴。

`video.source` / `audio.source` 不再在节点内部 sleep；`AsyncVideoSourceFilter` /
`ScreenCaptureFilter` 内部也没有 pacing。所有源节拍由 Graph 统一控制。

## 4. 队列策略

`mediafilter` 的输入/输出队列支持：

| 策略 | 输入满 | 输出满（produce） |
| --- | --- | --- |
| `block` | `MF_ERR_BUSY`，上游降速 | `MF_ERR_BUSY` |
| `drop-oldest` | 丢最旧，接纳新帧 | 丢最旧，继续产帧 |
| `drop-newest` | 丢新帧，返回成功 | 丢新帧，返回 BUSY |

所有丢弃都计入 `MediaBuffer`/节点统计的 `droppedFrames`。

Graph 的 `transferNode()` 会按下游队列策略决定是否允许搬运：

- `block`：下游满则暂停，保证不丢；
- `drop-*`：下游满仍搬运，由下游 `push()` 执行丢弃。

## 5. 批处理

`RuntimePolicy.defaultBatch` 替代全局 `kFramesPerPass=8`，写入每个节点的
`Node::batchSize`。

- `throughput` 可以 batch 16/32；
- `realtime` 通常 batch 1；
- batch 影响延迟与吞吐，是节点级参数。

## 6. EOS 与状态

源节点新增：

```cpp
virtual bool sourceEnded() const { return false; }
```

- `video.source` / `audio.source`：达到 `frames` 上限后返回 true；
- `AsyncVideoSourceFilter`：达到 `maxFrames` 后 true；
- `ScreenCaptureFilter`：达到 `maxFrames` 后 true。

Graph 状态：

```cpp
enum class PipelineState { Stopped, Running, Eos, Error };
```

当某媒体类型的所有源都已结束，且该类型所有节点的输入/输出队列为空、
没有处理中的帧，Graph 标记该类型结束；视频和音频都结束（或没有该类型源）后
进入 `Eos`。

- `graph.isEos()` / `graph.state()`
- `graph.waitForEos(timeoutMs)`

P0 的 EOS 是**状态与 drain**；EOS 帧向 sink 传播、muxer finalize 仍属于 P1。
`Error` 状态当前预留，尚未接入 Bus。

## 7. 每角色线程参数

`executor` 配置从“全局 realtime + CPU”改为每角色：

```json
{
  "executor": {
    "profile": "serial",
    "videoCpu": 2,
    "audioCpu": 3,
    "sourceCpu": 4,
    "poolCpuStart": 5,
    "videoRealtime": false,
    "audioRealtime": true,
    "sourceRealtime": true,
    "poolRealtime": false,
    "audioPriority": 60,
    "sourcePriority": 55
  }
}
```

- `videoCpu/audioCpu/sourceCpu/poolCpuStart` 绑定 CPU；
- `realtime` 仍可作为全局开关；
- `*Realtime` / `*Priority` 可按角色覆盖；
- SCHED_FIFO 失败只记录 `executor.warnings()`，不中止图。

## 8. 三种业务场景的配置

### 转码

```json
{ "executor": { "profile": "per-stage" },
  "runtime": { "mode": "throughput", "batch": 16,
               "queue": { "capacity": 16, "policy": "block" } } }
```

### 直播

```json
{ "executor": { "profile": "per-stage", "sourceRealtime": true },
  "runtime": { "mode": "realtime", "latencyBudgetMs": 80, "batch": 1,
               "queue": { "capacity": 2, "policy": "drop-oldest" } } }
```

### 倍速播放

```json
{ "executor": { "profile": "serial" },
  "runtime": { "mode": "playback", "rate": 2.0, "batch": 1,
               "queue": { "capacity": 4, "policy": "drop-oldest" } } }
```

## 9. P0 覆盖范围

已实现：

- RuntimePolicy + JSON 校验；
- 媒体时钟 + rate 调度；
- 源 pacing 集中到 Graph（asap/realtime/playback）；
- 队列 block/drop-oldest/drop-newest；
- 可配置 batch；
- EOS/drain 状态；
- 每角色 CPU/实时优先级。

仍属于 P1：

- 文件 demux/解码源、RTMP/muxer；
- PTS 缩放、seek/pause、音频重采样/time-stretch；
- 音频主时钟/A-V 同步；
- Error Bus、EOS 帧传播；
- sink 网络背压策略。

## 10. 测试

`tests/test_runtime.cpp`：

- `runtime_policy_config_applied`：mode/batch/queue 配置落到节点；
- `runtime_policy_invalid_rejected`：非法 rate/batch/policy；
- `queue_policy_block_drop_oldest_drop_newest`：三种队列策略；
- `runtime_throughput_ignores_source_fps`：fps=1 的 20 帧在 throughput 下 <2s；
- `runtime_playback_rate_is_faster_than_realtime`：4x 快于实时；
- `runtime_eos_after_source_frames`：EOS/停止/重启；
- `runtime_eos_per_stage_source`：per-stage 下的 EOS；
- `runtime_spsc_backend_serial_pipeline`：serial + SPSC；
- `runtime_spsc_backend_per_stage_pipeline`：per-stage + SPSC；
- `runtime_spsc_multi_input_falls_back_to_mutex`：多上游退回 mutex；
- `mediafilter_latest_backend_drop_oldest`：LatestSlot 运行时覆盖语义；
- `runtime_latest_backend_config`：latest backend 配置与策略；
- `runtime_mpmc_multi_input`：MPMC 多上游 fan-in；
- `runtime_per_node_queue_overrides`：节点级 backend/policy/capacity 覆盖；
- `runtime_graph_owned_edge_pipeline`：Graph-owned 外部单链路；
- `runtime_graph_owned_fanout`：Graph-owned 1→2 fanout；
- `runtime_graph_owned_multi_input`：Graph-owned 多上游；
- `runtime_graph_owned_per_stage_source`：Graph-owned per-stage source；
- `runtime_graph_owned_latest_branch`：fanout 分支独立 latest；
- `runtime_graph_owned_fanout_clones_branches`：fanout 默认 clone 隔离；
- `runtime_graph_owned_audio_source` / `runtime_graph_owned_av_sources`：音频/A-V；
- `runtime_graph_owned_edge_statistics`：内部/外部边 pushed/popped/dropped/latency；
- `runtime_auto_queue_backend`：默认 auto 选择；
- `runtime_graph_owned_rejects_source`：第一版 source 拒绝；
- `media_clock_rate`：rate 改变媒体时间速度。
