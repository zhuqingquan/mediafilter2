# 执行模型与 Executor

> 本文描述 Graph 的线程所有权、四种 profile、源节拍、线程亲和性与实时优先级。
> 内存/引用计数见 [buffer-design.md](buffer-design.md)；
> 采集实现见 [display-capture.md](display-capture.md)。

## 1. 目标

节点保持无线程、可单测；**所有线程由 Graph 的 `graph_executor` 创建、回收**。
`mediafilter_graph` 不直接持有 `std::thread`，源节点内部也不创建线程。

当前实现四种 profile：

| Profile | 线程 | 调度 |
| --- | --- | --- |
| `serial` | 每媒体 1 条驱动 + 每个阻塞源 1 个 worker | 驱动线程按拓扑序处理整条链（默认） |
| `inline` | 1 条线程 | 整图在一个线程里 `inlinePump()`，无队列交接 |
| `pool` | 1 个 scheduler + N 个 pool worker + 每个源 1 个 worker | scheduler 把就绪的非源 stage 投递给 pool |
| `per-stage` | 每个节点 1 个 worker | 每个节点独立处理/搬运，分支天然并行 |

节点只暴露 `push/process/pull/produce`；线程策略完全由 Executor 决定。

## 2. 结构

```
mediafilter_graph
  └── graph_executor
        ├── serial:    video driver / audio driver / source workers
        ├── inline:    1 个 inline thread（源+节点+搬运）
        ├── pool:      source workers + scheduler + pool workers
        └── per-stage: node worker * nodeCount
```

- 源节点声明阻塞 worker：

```cpp
bool isSource() const override { return true; }
bool needsDedicatedWorker() const override { return true; }
int sourceFps() const override { return fps; }
```

- `ScreenCaptureFilter`、`AsyncVideoSourceFilter`：阻塞源，Serial/Pool 下用独立
  source worker；Inline/PerStage 下由对应节点 worker 直接 `produce()`；
- 测试图案/音频源：`needsDedicatedWorker=false`；Serial 下由媒体驱动内联产帧，
  Pool/PerStage/Inline 下由 source worker/stage worker 按 `sourceFps()` 驱动。

## 3. 配置

JSON：

```json
{
  "executor": {
    "profile": "pool",
    "threads": 4,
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

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `profile` | `serial` | `serial` / `inline` / `pool` / `per-stage` |
| `threads` | 0 | Pool worker 数；0 = `max(2, hardware/2)` |
| `videoCpu` | -1 | Serial 视频驱动 / Inline 线程绑核；-1 不绑 |
| `audioCpu` | -1 | Serial 音频驱动绑核 |
| `sourceCpu` | -1 | source worker 绑核；多个源使用 `sourceCpu + index` |
| `poolCpuStart` | -1 | Pool worker / PerStage 节点线程绑核起始 CPU（scheduler 不绑） |
| `realtime` | false | 全局 SCHED_FIFO 开关，等价于所有角色同时开启 |
| `videoRealtime` / `audioRealtime` / `sourceRealtime` / `poolRealtime` | false | 按角色覆盖 |
| `priority` | 50 | 全局优先级；也可用 video/audio/source/poolPriority 覆盖 |

P0 起，`graph_executor::Config` 内部使用 `ThreadOptions video/audio/source/pool`；
JSON 里的旧 `videoCpu/sourceCpu/...` 会自动映射到对应角色。

编程接口：

```cpp
graph_executor::Config config;
config.profile = graph_executor::Profile::Pool;
config.poolThreads = 4;
graph.executor().setConfig(config);   // 必须在 start() 前
```

`setConfig()` 在运行中调用无效。亲和性/实时优先级失败不会中止图，错误通过
`graph.executor().warnings()` 返回（例如缺少 `CAP_SYS_NICE`）。

RuntimePolicy（throughput/realtime/playback、batch、队列丢弃、EOS）见
[runtime-policy.md](runtime-policy.md)。

## 4. 生命周期

### start

```
graph.start()
  1. 设置 m_stop=false、m_dirty=false、m_running=true
  2. 对每个节点调用 startNode()   // 只准备资源，不创建线程
  3. 组装 videoLoop/audioLoop、SourceTask、StageSet
  4. executor.start(...) 按 profile 创建线程
     - 线程入口先 applyThreadOptions(cpu)
  5. 失败：m_stop=true、notify、stopNode、m_running=false
```

`StageSet` 提供节点级回调：

```cpp
ready(index)     // 输入/输出是否有空间；源还检查 nextSourceUs/Clock
step(index)      // produce 或 process + transfer
transfer(index)  // Pool 中源输出的搬运
stopNode(index)  // worker 退出时在正确线程停节点
inlinePump()     // Inline 整图一次 pass
```

### stop

```
graph.stop()
  1. m_stop=true、notify_all、executor.wake()
  2. executor.stop()（两阶段）
       a. stop=true，通知并 join 媒体/池/stage 消费线程
       b. stopSources=true，通知并 join source worker
          source worker 退出时才 node->stopNode() 销毁采集后端
  3. 兜底对所有节点 stopNode()（节点实现必须幂等）
  4. m_running=false
```

- Serial/Pool 的 source worker 退出时调用 `node->stopNode()`；屏幕采集的
  EGL/CUDA-GL 资源在采集 worker 线程释放；
- Inline 退出时在该线程停所有节点；
- PerStage 每个节点 worker 退出时停自己的节点；
- `graph.stop()` 的兜底调用对已停止节点必须幂等。

## 5. 源节拍与背压

- Graph 的 `Node::nextSourceUs` + `media_clock` 统一控制所有 profile 的源
  deadline；`sourceDue()` / `produceSource()` / `markSourceProduced()` 由
  RuntimePolicy 决定 asap/realtime/playback-rate；
- Source worker 不再自己按 fps sleep，只做 1ms 短轮询；避免 Graph 与 Executor
  双重限速；
- `mediafilter::produce()` 输出满按 `QueuePolicy` 返回 BUSY 或丢旧帧；
- 源达到帧数上限后 `sourceEnded()` 为 true，Graph 在队列排空后进入 EOS；
- Pool 的 scheduler 只负责搬源输出和调度非源 stage；源产帧永远在 source worker；
- PerStage 的源 worker 同时负责 produce/transfer；输出满时仍会尝试 transfer；
- `graph_executor::wake()` 在外部 push/pull、上游 transfer 完成后唤醒等待线程。

## 6. 线程参数

Linux 下使用：

- `pthread_setaffinity_np()` 设置 CPU 亲和性；
- `pthread_setschedparam(SCHED_FIFO, priority)` 设置实时优先级。

失败处理：

- 亲和性失败（CPU 不在 cpuset、参数非法）记录 warning，线程继续运行；
- `SCHED_FIFO` 失败（无 `CAP_SYS_NICE`）记录 warning，线程回落到普通调度；
- 不因为权限不足中止 Graph。

## 7. 测试与验证

`tests/test_executor.cpp`：

- `graph_executor_owns_threads`：Serial 线程数/源 worker 数，停止后清零；
- `graph_executor_profiles`：Inline/Pool/PerStage 线程数与输出帧数；
- `graph_executor_profiles_external_push`：Inline/Pool 下外部 push/pull；
- `graph_executor_parallel_branches`：两个 3ms 慢分支，PerStage/Pool 明显快于
  Serial（实测约 0.123/0.124s vs 0.247s，40 帧）；
- `graph_executor_thread_affinity_config`：CPU 亲和性配置解析与运行；
- `async_source_has_no_internal_producer`：节点内部无线程；
- `mediafilter_produce_respects_output_capacity`：源输出背压。

屏幕采集 + 编码 + 显示：

```bash
# 预览窗口默认与采集区域错开，避免同屏自采集
./build-rel/mediafilter2_screen_display_demo \
    examples/configs/screen_nvenc_display.json /tmp/out.h264 300
```

`video.display` 是验证节点：设备帧做一次 D2H 后用 `XShmPutImage`（不可用时
分块 `XPutImage`）显示；节点无线程，由 Executor worker 驱动。`params.width/
height` 可指定窗口尺寸，非 0 时用最近邻软件缩放（采集/编码仍是原始分辨率）；
不指定则窗口跟随首帧尺寸。XComposite 会跳过已注册的预览窗口，XShm 无法
排除 root 内容。也可以在 `params.display` 指定另一个 X display
（例如 `":3"`）把预览放到独立 X server，避免预览窗口被采集。

实测（1280×720 屏，Xephyr/XShm，采集右半屏 640×360、预览窗口在左）：

| Profile | 线程数 | 120 帧耗时 | fps |
| --- | --- | --- | --- |
| serial | 2 | 1.99 s | 60.4 |
| inline | 1 | 2.06 s | 58.2 |
| pool(2 worker) | 4 | 1.99 s | 60.4 |
| per-stage | 3 | 2.05 s | 58.7 |

四个 profile 均完成 `displayed=120 / encoded=120`。xcomposite 路径同样验证过：
pool 60.1 fps、per-stage 58.5 fps、inline 53.4 fps（预览在独立 X display）。

## 8. 当前限制

- Serial 仍是一条媒体驱动线程；Inline 单线程执行整图；
- Pool 的阻塞源固定占用独立 worker，不进入池；池大小应 >= 非源并行 stage 数；
- PerStage 每节点一条线程，小图线程数可能偏多；
- 没有边级延迟预算/动态丢帧；队列仍是节点输入/输出容量；
- 没有跨平台线程参数（当前 Linux pthread）；
- 没有 GPU 渲染线程；`video.display` 是验证节点，D2H + XShmPutImage/XPutImage。
