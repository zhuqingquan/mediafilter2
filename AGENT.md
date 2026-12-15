# AGENT.md — mediafilter2 开发入口

> 面向新加入的开发者与编码代理。先读本文件，再按需要跳转到
> [README.md](README.md) 和 `docs/` 下的专题文档。
>
> 本文件描述**当前设计**，不是历史提案。历史设计、审查过程见
> [lockfree-architecture.md](docs/lockfree-architecture.md)、
> [lockfree-design-review.md](docs/lockfree-design-review.md)、
> [lockfree-retrospective.md](docs/lockfree-retrospective.md)。

## 0. 三分钟快速开始

```bash
# 普通开发构建（可选 CUDA/X11 能力）
cmake -S . -B build -G Ninja
cmake --build build
./build/mediafilter2_tests
ctest --test-dir build --output-on-failure

# 性能构建
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel

# 明确关闭 CUDA（CUDA/NVENC 测试会跳过）
cmake -S . -B build-nocuda -G Ninja -DMEDIAFILTER2_WITH_CUDA=OFF
cmake --build build-nocuda
./build-nocuda/mediafilter2_tests
```

- 当前测试规模：CUDA+X11 可用时 **163 个**；关闭 CUDA 时 **153 个**。
- CUDA/X11/NVENC 不可用、或缺少 `DISPLAY` 时，相关测试会打印 skip，不应当作失败。
- 仅修改文档不需要构建；修改并发/队列/buffer 代码时，至少同时跑 CUDA 与 no-CUDA 两个测试目标。
- 性能数字只在 Release 构建、同一机器/驱动/电源状态下比较；不要把某次 benchmark 当协议保证。

## 1. 项目是什么

`mediafilter2` 是一个 C++17 音视频节点库：

- 节点 = `mediafilter<VideoData>` 或 `mediafilter<AudioData>`；
- **节点内部不创建线程、不启动定时器、不阻塞等待**；
- `mediafilter_graph` 通过 JSON 在运行时建图；
- 线程全部由 Graph 的 `graph_executor` 创建和回收；
- 数据面使用 `MediaBuffer` / `MediaBufferPool`，支持 Host / CUDA / NvBufSurface / GL Texture；
- 已支持屏幕采集、NVENC H.264 编码、显示/预览和基础音频处理；
- 提供不依赖第三方音视频库的 MP4/MOV/AVI demux 与裸流拆分独立模块
  （H.264/H.265 Annex-B、AAC ADTS、MP3、MJPEG、MPEG-4、WAV/PCM），尚未接入 Graph。

两条数据面并存，但职责不同：

| 路径 | 地位 | 队列 |
| --- | --- | --- |
| **Graph-owned** | `serial` / `inline` / `per-stage` 的默认主路径 | 每边 `GraphEdgeQueue<T>`：SPSC 或 LatestSlot |
| **Node-owned** | pool 与旧 API 的兼容路径 | mutex + deque |

**新功能优先加在 Graph-owned 路径。** 不要重新扩展节点侧多 backend 配置。

## 2. 不可破坏的设计原则

### 2.1 节点无线程

- `onProcess()` 在调用者线程执行；
- 源节点由 `onProduce()` 被 Graph/Executor 的 source worker 驱动；
- 子类不得在构造、`onStart()`、`onProcess()` 或 `onProduce()` 中创建长期后台线程；
- 唯一允许“阻塞”的地方是 **声明了 `needsDedicatedWorker()` 的源节点在 `onProduce()` 内执行采集**；
  阻塞源由 Executor 安排独立 worker，不能阻塞普通处理节点所在线程。

### 2.2 Graph-owned 是主路径

- `serial` / `inline` / `per-stage`：默认 `queue.owner=graph`；
- `pool`：自动使用 node mutex 路径；
- `queue.owner=node` 只是 legacy 兼容；
- 不要给 node 路径继续添加新的队列后端、Auto 策略或 per-node backend；
- 节点级覆盖只保留：

```json
"queue": { "policy": "drop-oldest", "capacity": 2 }
```

`queue.backend` 已移除；`Auto`、node SPSC/Latest/MPMC 后端已移除。

### 2.3 队列语义必须可推理

| Policy | Graph-owned 实现 | 行为 |
| --- | --- | --- |
| `block` | SPSC FIFO | 满则背压，不丢帧 |
| `drop-newest` | SPSC FIFO | 满则拒绝新帧并计数 |
| `drop-oldest` | LatestSlot | 保留最新帧，覆盖旧帧 |

- 不要新增“隐藏的自动后端选择”；
- MPMC 原语仍在仓库中并保留测试/benchmark，但**不在默认运行时路径**；
- 只有出现真正的外部多生产者 fan-in 需求，并经过 profiling 证明 mutex 是瓶颈，才重新考虑 MPMC。

### 2.4 Fanout 默认拷贝，共享必须显式

Graph-owned 输出到多条边时：

- 默认除最后一条分支外 clone；
- 只读分支可以用 `queue.shareFanout=true` 共享同一个帧；
- 如果节点可能原地修改输入，**绝对不能**在共享分支上使用裸 `shareFanout`；
- 不要为了让 benchmark 更快而把默认值改成共享。

### 2.5 背压边界

- 节点内部输入队列：硬上限，满了返回 `MF_ERR_BUSY`；
- 节点内部输出队列：软上限，达到后暂停取输入，避免 1:N 节点自身丢输出；
- Graph-owned：边队列容量由下游节点 `queue.capacity`/输入容量决定，满则 `edgeOutputsHaveSpace()` 为 false；
- 不要用“悄悄丢帧”替代 `MF_ERR_BUSY`，除非 policy 明确是 drop；
- 任何丢弃都要能被 node stats 或 `edgeStats` 观测。

### 2.6 Source pacing 使用 produce 开始时间

源节点下一帧 deadline 应由 `produce` 开始时间计算：

```text
nextSourceUs = produceStartUs + 1e6 / sourceFps
```

不能用 produce 结束时间，否则阻塞采集（screen 约 15ms）会叠加到帧间隔，导致约 37fps 而不是 58fps。

### 2.7 观测默认关闭

`queue.edgeStats` 默认 `false`：

- false：不记录边计数、不调用 `steady_clock`、不做直方图原子操作；
- true：记录 internal 与 external 边的 pushed/popped/dropped/backpressure/latency；
- 不要把 stats 默认打开，也不要在关闭状态下偷偷做每帧 clock 采样。

### 2.8 Lock-free 范围

- 目标边界是 **数据面无锁、控制面可锁**；
- 建图、配置、启停、BufferPool、控制状态仍使用 mutex；
- CUDA/NVENC/X11/FFmpeg/Driver 内部锁不在本项目控制范围；
- 当前数据面锁-free 实现仅指 Graph-owned 的 SPSC/LatestSlot 边队列。

### 2.9 并发契约

- node-owned 的 `push/pull` 与 `process` 由内部 mutex 保护，可以和单一处理线程并发；
- Graph-owned 每条边是单生产者/单消费者 SPSC；Graph 负责保证 producer/consumer 归属；
- external push/pull 必须由外部保证各自单生产者/单消费者；
- `LatestSlot` 只表达“最新值”，不保证帧数守恒；
- 不要从多个线程并发调用同一个 Graph-owned 外部端口；
- `queue.shareFanout` 的共享帧必须只读；任何原地修改都要先 clone/makeWritable。

### 2.10 不要重新引入已被复审淘汰的复杂度

以下方案已经过实测/复审并回退，除非有新条件，不要直接恢复：

- node 侧 SPSC/Latest/MPMC 多 backend；
- `queue.backend`、Auto、per-node backend；
- plain/timed 两套队列；
- BufferPool 的 MPMC 指针环 + TLS cache + 瞬时重试；
- 把 edgeStats 做成默认热路径。

设计依据见 [lockfree-design-review.md](docs/lockfree-design-review.md) 和
[lockfree-retrospective.md](docs/lockfree-retrospective.md)。

## 3. 代码地图

```text
include/mediafilter2/
  filter/           mediafilter<T>、mediafilter_chain、结果码
  filters/          具体 filter 节点（video/audio/screen/nvenc/display...）
  graph/            mediafilter_graph、executor、filter_registry、runtime_policy、clock
  buffer/           MediaBuffer、MediaBufferPool、Surface、TextureRef、CUDA/GL/NVMM
  frame/            VideoData、AudioData、PictureRaw、PcmData、CodecData、clone
  avcommon/         format、metadata、membuf、allocator
  lockfree/         spsc_ring、mpmc_ring、latest_slot、edge_queue 原语
  capture/          screen capture 相关
  codec/            NVENC encoder
  demux/            独立 MP4/MOV/AVI demux / 裸流拆分（非 Graph filter）
  mediafilter2.h    聚合头文件

src/                实现
tests/              TEST_CASE 单元/集成测试
benchmarks/         性能与压测
examples/configs/   Graph JSON 示例
docs/               设计、运行时、buffer、lock-free、采集、编码文档
third_party/        少量第三方代码
```

关键实现入口：

- 节点基类：[include/mediafilter2/filter/mediafilter.h](include/mediafilter2/filter/mediafilter.h)
- Graph：[include/mediafilter2/graph/mediafilter_graph.h](include/mediafilter2/graph/mediafilter_graph.h)
- Graph 实现：[src/mediafilter_graph.cpp](src/mediafilter_graph.cpp)
- Executor：[include/mediafilter2/graph/executor.h](include/mediafilter2/graph/executor.h)
- Buffer 池：[src/buffer_pool.cpp](src/buffer_pool.cpp)
- 节点注册：[src/filter_registry.cpp](src/filter_registry.cpp)
- 通用 demux/拆流：[include/mediafilter2/demux/media_demuxer.h](include/mediafilter2/demux/media_demuxer.h) /
  [media_splitter.h](include/mediafilter2/demux/media_splitter.h)；
- 容器实现：[src/mp4_demuxer.cpp](src/mp4_demuxer.cpp)、[src/avi_demuxer.cpp](src/avi_demuxer.cpp)、
  [src/media_demuxer.cpp](src/media_demuxer.cpp)、[src/media_splitter.cpp](src/media_splitter.cpp)；
- 兼容入口：`mp4_demuxer.h` / `mp4_splitter.h` 仍提供旧类名与函数名。

## 4. 节点接口与扩展点

### 4.1 节点生命周期

```text
startNode() -> onStart()
produce()/processFrame() -> onProduce()/onProcess()
stopNode() -> onStop()
```

- `onStart()` / `onStop()` 必须幂等；
- 线程约定：`startNode()` 在控制线程（建图/start 调用者），
  `onProduce()/processFrame()` 在 source/media/stage worker，
  `stopNode()` 由对应 worker 退出时调用（无 worker 时由 Graph 兜底）；
  设备资源必须按所属节点的线程约定创建/释放，不要擅自移动线程；
- `produceFrame()` 和 `processFrame()` 由 Graph-owned 路径调用；
- 节点自带的 `push/process/pull` 仍存在，作为 node-owned legacy 路径和单测接口；
- 同一节点同一时刻只允许一个线程执行 `process()` / `processFrame()`；
  `processFrame()` 并发进入会返回 `MF_ERR_BUSY`。

### 4.2 输出

```cpp
int onProcess(frame_ptr in, output_sink& out) override
{
    // 可输出 0..N 帧
    return out.emit(std::move(in));
}
```

- `emit(std::move(frame))` 转移所有权，避免拷贝；
- `emit(frame)` 共享引用，用于需要 fanout 的只读场景；
- 处理失败应返回非 `MF_SUCCESS`，不要抛异常跨节点边界；基类会捕获异常并计入失败；
- `onProcess` 内不要做长时间阻塞操作；
- 不要依赖 `out.emit` 的返回含义做跨线程同步。

### 4.3 源节点

源节点需要：

```cpp
bool isSource() const override { return true; }
bool needsDedicatedWorker() const override { return true; }  // 阻塞采集
int sourceFps() const override { return fps; }
bool sourceEnded() const override { return ...; }
int onProduce(output_sink& out) override { ... }
```

- 阻塞源：`needsDedicatedWorker() == true`；Graph 为它启动 source worker；
- 非阻塞测试源：`false`，由 driver/stage 驱动；
- `inline` profile 没有 source worker，源在 inline 线程内驱动；
- `produceEdgeSource()` 在 Graph-owned 路径负责 backpressure、pacing、EOS。

### 4.4 新增一个 Filter

1. 在 `include/mediafilter2/filters/` 定义类，继承 `mediafilter<VideoData>` 或
   `mediafilter<AudioData>`；
2. 实现 `onProcess`，必要时实现 `onProduce` / `onStart` / `onStop`；
3. 在 `src/` 实现，并更新 `src/filter_registry.cpp` 注册 JSON `type`；
4. 加单元测试（至少正常路径、空/错误输入、边界行为）；
5. 若影响 Graph、buffer、线程或队列，更新对应文档；
6. 在 `README` 或示例配置中给出可运行示例。

新增字段/配置时遵守：

- 必须有明确默认值；
- 必须能在 `runtime_policy` 或节点 JSON 中说明；
- 不得引入隐藏的 backend 自动选择；
- 不得破坏现有 JSON 和 API 编译。

## 5. Graph、Executor 与 RuntimePolicy

### 5.1 四种 profile

| profile | 线程模型 | 当前队列路径 |
| --- | --- | --- |
| `serial` | 每媒体一条 driver + 阻塞源 source worker | Graph-owned |
| `inline` | 一条线程跑整图 | Graph-owned |
| `pool` | scheduler + pool worker + source worker | node mutex |
| `per-stage` | 每节点 worker | Graph-owned |

- 线程由 `graph_executor` 统一创建/回收，节点不持有 `std::thread`；
- `graph.start()`/`stop()` 与 Executor 生命周期严格配对；
- `setConfig` 只在 start 前有效；
- CPU affinity / `SCHED_FIFO` 失败不会中止图，只记录 warning；
- 不要在 filter 内绕过 Graph 直接创建线程。

### 5.2 RuntimePolicy

见 [runtime-policy.md](docs/runtime-policy.md)。核心字段：

```json
{
  "runtime": {
    "mode": "realtime",
    "rate": 1.0,
    "batch": 8,
    "queue": {
      "capacity": 8,
      "policy": "block",
      "owner": "graph",
      "shareFanout": false,
      "edgeStats": false
    }
  }
}
```

- `throughput`：ASAP；
- `realtime`：按源 fps deadline；
- `playback`：按 `rate` 缩放媒体时间；
- `batch`：每节点每次最多处理帧数；
- `queue.owner` 默认 `graph`，pool 自动用 `node`；
- `queue.capacity` > 节点 `queue.capacity` > 节点 `inputCapacity/outputCapacity`；
- `queue.policy`：block / drop-oldest / drop-newest；
- `queue.backend` 不存在。

### 5.3 EOS / 停止

- 有源图：源 `sourceEnded()` + 所有内部边/外部端口排空 + 节点不 busy；
- 无源图：没有源，外部 push 决定数据生命周期；
- `stop()` 先停消费者，再停 source worker，最后兜底 stopNode；
- `onStop()` 必须幂等，并在正确的线程上释放设备资源。

## 6. 数据面与内存

### 6.1 Buffer

- `VideoData::SPtr` / `AudioData::SPtr` 是 `std::shared_ptr`；
- `MediaBuffer` 使用引用计数，`BufferPtr` 是所有权句柄；
- Host 帧池是唯一 `MediaBufferPool`；
- Device surface 通过 `Surface`/`TextureRef` 与 buffer 生命周期绑定；
- 帧在跨线程传递时只传引用，不复制像素；
- 需要原地修改且可能共享时，先 `makeWritable()`/clone。

### 6.2 BufferPool

当前实现刻意保持简单：

- 按 Desc 分桶；
- 池 mutex 保护空闲 vector；
- `maxFreePerClass` 默认 8；
- 不走 MPMC 指针环/TLS cache（已在复审后移除）。

不要在未做 profiling 时重新引入 lock-free 池。若池是热点，先证明并完成
固定槽位 + 索引环的完整生命周期设计，而不是半成品。

### 6.3 设备零拷贝

- `CudaSurface`、`NvBufSurface`、`GlTextureSurface` 提供 native handle；
- 采集 XComposite → GL texture → CUDA array → NVENC 路径尽量 CPU 不搬像素；
- 无合成器/EGL 支持时回退 XShm + H2D；
- 设备资源必须在同一 context/线程约定下 map/unmap；
- 不要在释放回调中访问 buffer 本体，回调执行时主体已经 delete/recycle。

## 7. 测试、benchmark、验收

### 7.1 测试

```bash
./build/mediafilter2_tests
ctest --test-dir build --output-on-failure
```

测试文件在 `tests/test_*.cpp`，使用 `TEST_CASE`、`CHECK`、`CHECK_EQ`。
修改并发/队列/内存时至少：

- 单线程语义测试；
- 并发 push/pull/process 压力测试；
- fanout clone 与 shareFanout 隔离测试；
- EOS/drain、backpressure、drop 策略测试；
- 运行 CUDA+X11 与 no-CUDA 两套构建。

Sanitizer 建议：并发改动跑 ASan/UBSan/TSan（仓库已有 `build-asan` 目录可参考，
但以当前 CMake 配置为准）。

### 7.2 Benchmark

Release 构建后：

```bash
./build-rel/mediafilter2_lockfree_bench          # SPSC/MPMC 原语压测
./build-rel/mediafilter2_graph_owned_bench 10000 # Graph-owned vs node-mutex
./build-rel/mediafilter2_latest_bench 1000000 50000
./build-rel/mediafilter2_pool_bench 8 500000
./build-rel/mediafilter2_buffer_bench
./build-rel/mediafilter2_mp4_demux_bench /tmp/mp4bench/bench_1080p_60s.mp4 10
```

CUDA/X11 可用时还可跑：

```bash
DISPLAY=:1 ./build-rel/mediafilter2_screen_nvenc_bench 2560 1440 60 300 xcomposite per-stage graph
```

当前参考量级（仅作回归观察，不是合同）：

- Graph-owned 简单链对比 node-mutex 约 **3.1–3.4×**；
- Graph-owned 1→2 fanout（shareFanout）约 **5.6M source-frames/s**；
- node-mutex fanout 的主要成本是深拷贝（约 0.077ms/帧）；
- BufferPool 并发 8 线程约 **3.4 Mops/s，allocations=8**；
- LatestSlot 1P1C 约 **82.8 vs 43.9 Mops/s**。

### 7.3 性能改动规则

- 先有可复现 benchmark 基线，再改代码；
- 同时报告吞吐、延迟、drop、allocation 数，不只看 Mops；
- 对并发测试要重复多次取中位数；
- 优化不能破坏 fanout 隔离、EOS、背压和统计语义；
- 不为微基准中的单一形态（例如 4P1C）引入全局启发式默认值。

## 8. 文档地图与更新规则

当前文档分两类：

### 当前实现/运维文档

- [README.md](README.md)：项目总览、快速示例；
- [docs/execution-model.md](docs/execution-model.md)：Executor、profile、线程生命周期、亲和性；
- [docs/runtime-policy.md](docs/runtime-policy.md)：吞吐/实时/播放、batch、队列、时钟；
- [docs/buffer-design.md](docs/buffer-design.md)：buffer、pool、COW、surface、ownerToken；
- [docs/display-capture.md](docs/display-capture.md)：X11 采集、XComposite/XShm、回退；
- [docs/nvenc-encoding.md](docs/nvenc-encoding.md)：NVENC 编码与零拷贝；
- [docs/application-scenarios.md](docs/application-scenarios.md)：业务场景能力映射；
- [docs/media-format-support.md](docs/media-format-support.md)：**Demuxer/Muxer 格式支持与不支持总表**；
- [docs/mp4-demux.md](docs/mp4-demux.md)：MP4/MOV/AVI demux/裸流拆分、实现细节、已知限制；
- [docs/lockfree-status.md](docs/lockfree-status.md)：**当前 lock-free 状态/限制**（优先读）；
- [docs/lockfree-retrospective.md](docs/lockfree-retrospective.md)：整个改造的尝试/取舍复盘。

### 历史/评估文档

- [docs/lockfree-architecture.md](docs/lockfree-architecture.md)：最初的无锁设计论证，
  其中部分 backend 方案已被后续收敛取代；
- [docs/lockfree-design-review.md](docs/lockfree-design-review.md)：复杂度复审，
  说明为什么删掉双数据面、Auto、plain/timed、BufferPool MPMC 等；
- [docs/architecture-review.md](docs/architecture-review.md)：与 GStreamer/WebRTC/
  FFmpeg 等架构对比及长期改进方向；
- [docs/benchmarks/2026-12-14-lockfree-phase1.md](docs/benchmarks/2026-12-14-lockfree-phase1.md)：
  Phase 1/2 实测记录（部分为历史数据）；
- [docs/benchmarks/2026-12-15-mp4-demux.md](docs/benchmarks/2026-12-15-mp4-demux.md)：
  MP4 demux/拆流 vs FFmpeg stream-copy 的 benchmark 记录（warm page cache）。

**冲突时的优先级**：当前代码/测试 > `lockfree-status.md` / `runtime-policy.md` /
`execution-model.md` / `buffer-design.md` > 历史设计/审查文档。

更新规则：

- 改队列、fanout、EOS、source pacing、edgeStats：必须更新 `lockfree-status.md`；
- 改配置字段/默认值/模式：必须更新 `runtime-policy.md` 和 README（如适用）；
- 改线程/profile/affinity：必须更新 `execution-model.md`；
- 改 buffer/pool/COW/surface：必须更新 `buffer-design.md`；
- 改采集/NVENC：更新对应专题文档和 benchmark 记录；
- 如果做了架构取舍，追加到 `lockfree-design-review.md` 或 retrospective，不要只留在 commit message。

## 9. 当前已知限制

- `queue.owner=graph` 支持 `serial/inline/per-stage`；`pool` 默认 node mutex；
- node legacy 路径只有 mutex 后端；
- Graph-owned 外部 push/pull 要求单生产者/单消费者；
- MPMC 原语存在，但默认运行时不使用；
- BufferPool 是 mutex 池；
- 控制面、建图、启停、池仍使用 mutex；
- 只保证数据面边界内无锁，不承诺全进程无锁；
- CUDA/NVENC/X11/FFmpeg/驱动内部锁不可消除；
- playback 的 PTS 缩放/重采样/time-stretch/seek 仍属于后续阶段；
- 外部设备/显示/NVENC 测试依赖硬件与 `DISPLAY`，会 skip；
- demux 是独立模块，尚未接入 Graph；当前支持非分片 MP4/MOV、
  RIFF AVI/OpenDML 的核心编码拆分；fMP4、加密、QuickTime audio v2、
  AV1/Opus/WMV/WMA 等见专题文档；
- 当前**没有** MP4/MOV/AVI 容器 muxer，也没有通用 `MediaMuxer` API；
  只有 `MediaSplitter` 内部的 WAV(PCM)/ADTS(AAC)/Annex-B/raw 写出。
  格式支持/不支持总表见 [docs/media-format-support.md](docs/media-format-support.md)。

## 10. 开发流程检查清单

开始前：

- 读本文件、README、相关专题文档；
- `git status` 确认不覆盖他人的未提交修改；
- 明确是数据面/控制面/设备/采集/编码哪一层；
- 涉及并发时先确认 producer/consumer 数量与线程所有权。

提交前：

- [ ] 节点没有新增内部线程；
- [ ] 新功能默认走 Graph-owned，而不是扩展 node backend；
- [ ] 队列 policy/drop/backpressure 语义有测试；
- [ ] fanout 默认 clone，共享是显式且只读；
- [ ] source pacing 使用 produce 开始时间；
- [ ] `edgeStats` 默认关闭，失败/丢弃可观测；
- [ ] buffer 所有权、COW、释放回调安全；
- [ ] 相关文档已更新；
- [ ] 性能改动有前后 benchmark；
- [ ] CUDA+X11 与 no-CUDA 测试均通过。

如果某个改动需要重新打开被移除的 lock-free 方案，先写清楚：

1. 具体瓶颈证据（不是某次微基准）；
2. 对正确性/EOS/fanout/buffer 生命周期的影响；
3. 是否引入新配置矩阵；
4. 能否在现有 Graph-owned 主路径内解决。
