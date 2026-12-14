# mediafilter2 架构评审

> 评审对象：`mediafilter2`（运行时 JSON 图 + 无线程节点 + 图内驱动线程）
> 目标：极致性能与低延迟；支持各类数据源；混画混音；编解码；推流
> 评审方式：阅读全部实现 + 本机基线测量 + 与业界主流音视频架构对照
> 日期：2026-12-12
>
> 更新：P0-1（Buffer/Pool/COW/零拷贝/异步双缓冲）已完成首版，见
> [buffer-design.md](buffer-design.md)。
>
> 更新：P1 的首个硬件节点（X11 屏幕采集 + NVENC H.264）已接入并实测，见
> [display-capture.md](display-capture.md) 与
> [nvenc-encoding.md](nvenc-encoding.md)。
>
> 业务场景与架构能力/缺口的持续清单见
> [application-scenarios.md](application-scenarios.md)；无锁数据面设计见
> [lockfree-architecture.md](lockfree-architecture.md)。
>
> 更新：P0-2 已落地——线程所有权上移到 Graph 的 Executor；提供
> serial/inline/pool/per-stage 四种 profile、CPU 亲和性、SCHED_FIFO 实时优先级
> （失败降级为 warning）；采集源节点不再自建线程。见
> [execution-model.md](execution-model.md)。

---

## 0. 结论摘要

**控制面方向正确，数据面与执行面仍是原型级。**

JSON 建图、节点注册、端口（输入/输出节点）、无线程的 `mediafilter<T>`、
源节点自产帧这些设计是干净的、可测试的，值得保留。但以「极致性能 + 低延迟 +
多源 + 混画混音 + 编解码 + 推流」为目标，当前实现存在 5 个结构性差距：

1. **执行模型**：每种媒体类型只有 1 条驱动线程，串行跑完整张图。慢节点（编码、
   4K 缩放）会阻塞同类所有分支，且无法利用多核。
2. **数据面**：每帧多次堆分配 + 多层 `shared_ptr`；扇出时对每条分支做整帧深拷贝；
   没有 buffer pool、没有零拷贝、没有 GPU/dmabuf 内存域。
3. **图模型**：节点只承载单一媒体类型，边只能连同类型；没有 Pad/Caps 协商，
   无法表达 mux（音视频合流）、自动格式转换，tee/queue 语义藏在驱动线程里。
4. **时间**：没有统一时间基与时钟，没有 A/V 同步、丢帧策略、抖动缓冲；
   音视频时间戳单位甚至不一致（示例中视频 µs、音频 ms）。
5. **生命周期**：没有 EOS、状态机、错误总线；编解码 flush、文件播放、推流收尾
   都无法正确表达。

**基线数据（Release，12 核 VM，1080p I420，3 次运行范围，仅供参考）**

| 项目 | 结果（3 次运行范围） | 说明 |
| --- | --- | --- |
| 1080p `cloneVideoFrame` | 0.09–0.11 ms/帧（≈30 GB/s） | 含一次 3.1MB 分配 + memcpy |
| 1080p memcpy 参考 | 0.11–0.14 ms/帧 | 仅数据搬运 |
| 朴素 flip 720p / 1080p / 4K | 0.9–1.2 / 2.2–2.7 / 9.0–11.5 ms | 逐字节交换，无 SIMD |
| 图 3 节点直通吞吐 | 580k–764k 帧/s，1.3–1.7 µs/帧 | push/pull + 队列 + 线程唤醒 |
| 图单帧端到端延迟（3 节点） | p50 8.4–10.3 / p99 15.8–22.8 µs | 软件管线开销，不含采集/显示 |
| 1→2 扇出 1080p | 2.5–2.6 ms/源帧（≈380–395 帧/s） | 被朴素 flip + 深拷贝主导 |

**解读**

- 图框架本身不是瓶颈：1.3–1.7 µs/帧的簿记开销相对 16.7ms 的 60fps 帧预算可以忽略。
  真正的成本在**数据搬运、像素/采样处理、线程串行、队列深度和轮询**上。
- 朴素 flip 是 memcpy 的 15–20 倍；4K flip 占 60fps 预算的 54–69%，再叠加缩放/OSD/编码
  必然掉帧——滤镜实现必须 SIMD/GPU 化（libyuv/FFmpeg swscale/自有 NEON/AVX）。
- 默认 `inputCapacity=8 / outputCapacity=8`、`kFramesPerPass=8`：一条 3~5 节点的链
  最坏可缓冲 24~40 帧，在 60fps 下就是 400~667ms 的排队延迟，与「低延迟」目标
  直接冲突。**队列深度就是延迟**，必须提供低延迟 profile。
- 源节点 5ms 轮询引入了毫秒级的交付抖动；实时采集应该事件驱动 + 绝对 deadline。

---

## 1. 基线测量方法

- 构建：CMake `Release`，GCC 13，链接 `libmediafilter2.a`，测试程序 `-O2`；
- 复现：`cmake -S . -B build-rel -DCMAKE_BUILD_TYPE=Release && cmake --build build-rel && ./build-rel/mediafilter2_bench`；
- 硬件：12 vCPU 虚拟机，无 GPU，3 次运行取范围；
- 帧：1920×1080 I420（3.11 MB/帧）、3840×2160 I420（12.4 MB/帧）；
- 延迟测量：`pushVideo` 成功到 `pullVideo` 拿到帧的墙钟时间，共 1000 次取分位数；
- 吞吐测量：3 个 passthrough 节点，单线程 push/pull 循环，驱动线程独立。

> 这些数字用于判断量级与瓶颈方向，不作为验收基准。真正 SLO 需要在目标硬件、
> 目标 codec、目标分辨率下建立可重复的 benchmark（见第 7 节）。

---

## 2. 分层评审

### 2.1 数据面：内存、缓冲、零拷贝

**现状**

- 每帧至少 3 次堆分配：`std::make_shared<VideoData>`、`std::make_shared<PictureRaw>`、
  `MemBuf::malloc`；音频同理，且 `AudioSourceFilter` 还多一次
  `vector -> PcmData::appendData` 的 memcpy。
- 帧在节点间以 `shared_ptr` 传递，每跳队列拷贝一次引用（原子 refcount）。
- 扇出（一个节点多条输出边）对除最后一条外的所有分支执行
  `cloneVideoFrame` / `cloneAudioFrame`（`src/mediafilter_graph.cpp:498`）：
  1080p ≈0.1ms/分支，4K ≈0.6ms/分支；4 分支 4K60 仅拷贝就约 1.8ms/帧（约 11% 单核）。
- 没有 buffer pool、没有内存域（host / dmabuf / GPU texture）、没有 writable 语义。
- `FrameMetaData` 是 `map<string,string>`，一旦使用就是每帧多次分配。

**为什么这是问题**

- 高帧率小帧（如 1080p120、4K60）时分配器与 cache miss 的代价显著；
- 扇出深拷贝是「隐式成本」：图配置写 `A -> B, A -> C` 就自动多一次整帧拷贝，
  用户很难感知，也无法关闭；
- 无法与硬件编解码/GPU 渲染做零拷贝，4K 下 CPU 内存带宽会成为硬上限。

**业界做法**

| 系统 | 机制 |
| --- | --- |
| GStreamer | `GstBuffer` 引用计数 + `GstBufferPool` + `gst_buffer_make_writable()`（COW）+ `GstAllocator`（dmabuf）+ `GstVideoMeta` |
| WebRTC | `VideoFrameBuffer` 不可变 + 引用计数；NV12/Texture 零拷贝；帧池 |
| libobs | GPU texture 引用计数；异步源双缓冲 |
| DeepStream | `NvBufSurface` 零拷贝，解码→推理→编码不落 CPU |
| FFmpeg | `AVFrame`/`AVBufferRef` 引用计数 + `AVBufferPool` |

**建议**

1. 引入 `MediaBuffer`：引用计数 + 所属 `BufferPool` + 内存域（Host/DmaBuf/Texture）
   + planes + stride + caps + pts/dts/duration + flags（keyframe/EOS/discontinuity）。
2. 引入 `MediaBufferPool`：按 caps + 尺寸分级，节点只借还，不 malloc。
3. 节点默认**不原地修改输入**；需要原地时走 `makeWritable()`：
   refcount==1 原地改，否则从池取新 buffer 拷贝一次。这样扇形广播只做引用计数，
   零拷贝。
4. 显式 `tee` 节点（或至少显式 `fanout` 策略），不要在图内部隐式拷贝。
5. 元数据改为 typed frame info（pts、duration、keyframe、序列号、采集时间），
   需要业务扩展时用小的 `small_vector<KeyValue>`，避免 `map<string,string>`。

**验收**：稳态路径每帧 0 次 malloc；4K 4 分支扇出 0 次整帧拷贝；内存可追踪可回收。

---

### 2.2 执行模型与线程

**现状**

- `mediafilter_graph` 每种媒体类型一条驱动线程（`driverLoop`），按拓扑序处理
  该类型的所有节点；`kFramesPerPass = 8`。
- 同类型的所有分支共享这一条线程。实测 1080p flip 2.72ms：两个独立分支就是
  5.44ms/对；4K flip 10.94ms，单路 60fps 已占 65% 帧预算。
- 没有 CPU 亲和性、线程优先级、实时调度；音频与视频线程优先级相同。
- 线程数量固定为「有视频就 1 条、有音频就 1 条」，与分支数、核数、节点耗时无关。

**更新（Executor 首版已落地）**

- 线程所有权已集中到 `graph_executor`：`mediafilter_graph` 不再持有
  `std::thread`；视频/音频驱动 + 每个阻塞式采集源 worker 都由 Executor 创建/回收；
- `AsyncVideoSourceFilter`、`ScreenCaptureFilter` 已移除内部采集线程，改为
  `needsDedicatedWorker()/sourceFps()` + `produce()` 由 Executor 驱动；
- 已提供 `serial/inline/pool/per-stage` 四种 profile，并支持 CPU 亲和性与
  `SCHED_FIFO` 实时优先级（失败降级为 warning）；
- P0 已补 RuntimePolicy（throughput/realtime/playback）、media_clock、源 pacing
  上移、可配置 batch、队列 block/drop-oldest/drop-newest、EOS/drain 状态；
- 已支持每角色 CPU/实时优先级；
- 仍没有边级独立队列/延迟预算、PTS 缩放、音频主时钟和 sink 网络策略，这是后续。

详见 [execution-model.md](execution-model.md) 与
[runtime-policy.md](runtime-policy.md)。

**为什么这是问题**

- 这是「极致性能」的首要瓶颈：多路输入/多分支无法并行；编码这类重节点会拖住
  采集与其它分支；
- 低延迟场景下，一个慢节点会拉长整条链的排队时间；
- 音频线程优先级不足会导致 xrun（爆音），视频抖动也会影响音频。

**业界做法**

- GStreamer：element 可独立线程（queue 解耦），线程数量与 pipeline 结构无关；
- WebRTC：TaskQueue + 专用编码线程 + 采集线程；
- libobs：采集/渲染/编码/输出多线程，GPU 渲染线程；
- MediaPipe：CalculatorGraph + Executor 并行调度；
- PipeWire：RT 线程调度节点图。

**建议**

保留「节点无线程」的可测试性，把线程所有权上移到 Graph 的 **Executor**：

- 低延迟小图：inline 单线程执行（无队列跳转，端到端最短）；
- 吞吐型大图：线程池 + 就绪队列（dataflow 调度），或每 stage 一个 worker + 有界
  SPSC/MPSC 队列；
- 采集/音频：专用高优先级线程（SCHED_FIFO 或 nice/affinity），避免被视频编码抢占；
- 批量参数可配：低延迟 batch=1，吞吐 batch=8~32；
- 禁止在调度线程里做 memcpy/clone（由 buffer pool/COW 解决）。

**验收**：4 路 1080p30 每路独立并行、CPU 线性扩展；单路 4K60 不因某一节点慢而掉帧。

---

### 2.3 队列、背压与延迟预算

**现状**

- 每节点输入/输出队列默认 8，`push` 满返回 `MF_ERR_BUSY`；输出达到软上限后
  `process()` 暂停取输入；`pull` 每帧 `notify_all`。
- `kFramesPerPass=8`：一次处理 8 帧后再向下游搬运，最坏 8 帧批延迟。
- 默认 8+8/节点：3 节点链最坏约 24 帧（400ms@60fps），5 节点约 40 帧（667ms）。
- 没有丢弃策略；实时源在背压下「停止产帧」= 采集卡顿/丢失时基，而不是丢帧继续。
- 没有延迟预算、没有队列水位/抖动统计。

**业界做法**

- GStreamer `queue` 支持 `max-size-buffers/time/bytes` 与 `leaky`（drop-oldest/newest）；
- WebRTC 按延迟预算主动丢帧；
- MediaPipe flow limiter 控制并行与积压。

**建议**

- 边级队列：深度 + 时间双上限，策略 `block / drop-oldest / drop-newest`；
- 低延迟 profile：深度 1~2、batch=1、源事件驱动；
- 吞吐 profile：深度 8~32、batch 8+；
- `graph.setLatencyBudget(ms)`：据此推导各边深度与丢帧阈值；
- 队列水位、丢帧数、延迟直方图暴露到统计。

**验收**：端到端 p99 延迟可配置且可测量；实时源丢帧而不阻塞采集。

---

### 2.4 图模型：Pad / Caps / 多类型 / 协商

**现状**

- 节点 = 单一媒体类型的 `mediafilter<T>`；边只能连同类型；Graph 内部硬编码
  video/audio 两套数组与两条线程。
- 没有 Pad 抽象：节点只有一个输入队列、一个输出队列。
- 没有 Caps 协商：格式由每帧的 `VideoData`/`AudioData` 携带，滤镜运行时检查，
  不支持就直接 `MF_ERR_UNSUPPORTED` 丢帧（例如 flip 遇到未知像素格式）。
- 一个节点多条输出边 = 隐式广播 + 深拷贝；没有显式 `tee`。
- 多条输入边 = 帧进入同一队列，按到达顺序，**没有按 PTS 对齐**。

**为什么这是问题**

- **推流需要 mux**：一个 muxer 必须同时接收 video 与 audio 两路输入，当前图模型
  无法表达（边被限制为同类型），这是推流能力的结构性阻塞点。
- 格式不匹配只能运行时失败，不能在 `start()` 前发现；也不能自动插入
  convert/scale/resample。
- tee/queue 隐式化导致延迟与拷贝不可控。
- 增加字幕/数据流需要改 Graph 的硬编码结构。

**业界做法**

| 系统 | 抽象 |
| --- | --- |
| GStreamer | `GstPad` + `GstCaps` + caps negotiation；mux 有多个 sink pad；`tee`/`queue` 显式；自动插入 `videoconvert`/`audioconvert` |
| FFmpeg libavfilter | `AVFilterLink` + `query_formats` 协商 |
| MediaPipe | Stream/Packet + 类型化输入输出 |
| Media Foundation | Topology + Media Type negotiation |

**建议**

1. 引入 `Pad`：方向、`MediaType`、`Caps`、队列、peer；边连接 Pad 而不是节点。
2. 引入 `Caps` 与启动前协商：能力交集、fixate、失败早报错；自动插入转换节点。
3. `tee` / `queue` 显式化（或至少每输出边一个策略）。
4. 支持多 pad 节点：`mux`（audio+video sink）、`compositor`（N video sink）、
   `mixer`（N audio sink）、`demux`（多 src pad）。
5. 用 `Element` 基类 + 类型化 Pad 取代 Graph 中硬编码的 video/audio 两套。

**验收**：JSON 可以描述 `camera -> scale -> compositor -> encoder -> mux -> rtmp`，
启动时完成格式协商，不兼容配置在 `start()` 前失败。

---

### 2.5 时间、时钟与 A/V 同步

**现状**

- **时间戳单位不统一**：`PictureRaw` 用 `int64_t`（示例按 µs），`PcmData` 用
  `uint64_t`（示例按 ms），`PictureCodec` 用 `int64_t`、`AudioCodec` 用 `uint64_t`，
  没有 timebase 概念。同一张图里音视频时间基不同，任何同步逻辑都会错。
- 没有 `Clock`；音视频两条线程各自推进，没有 A/V sync、没有 late frame drop、
  没有 jitter buffer、没有 latency query。
- 源节点按帧号生成 PTS（`frameIndex * 1e6 / fps`），不是真实采集时间；驱动延迟
  （5ms 轮询）不会反映到 PTS 上，实时语义失真。
- 没有 segment/seek 概念。

**业界做法**

- GStreamer：`GstClock` + `GstPipeline` latency + `GstSegment`；audio sink 常作 master；
  `GST_BUFFER_PTS` 与 running time；
- WebRTC：`RtpStreamsSynchronizer` + RTCP SR 做音视频对齐；jitter buffer；
- libobs：固定 fps 的视频帧调度 + 丢帧；音频按固定 block 混音；
- CoreMedia：`CMClock`/`CMTime`/`CMSampleBuffer`。

**建议**

1. 统一时间类型：`using Timestamp = int64_t`（建议 ns），配 `Timebase`（如 1/90000）
   与 `Segment`；所有节点只使用一种单位。
2. Graph 持有 `Clock`（默认 monotonic；音频 sink 作为 master，或外部时钟）。
3. Sink 节点按 PTS 等待/丢弃：视频 late > 阈值丢帧，音频通过重采样/补偿保持连续。
4. 源节点用真实采集时间戳；驱动从 5ms 轮询改为 `wait_until(nextDeadline)` 或
   事件通知（`notifySourceReady`）。
5. 提供端到端 `latency()` 查询与 `setLatencyBudget`。

**验收**：lip sync 偏差 < 10ms（长期 < 1 帧）；p99 延迟可测；音频 xrun = 0。

---

### 2.6 编解码与推流

**现状**

- 没有编解码节点；`PictureCodec` 没有 extradata（SPS/PPS/VPS）与 keyframe 标志；
  `AudioCodec` 的 header 固定 128 字节，AAC/Opus 等 extradata 可能不够。
- 没有硬件加速抽象（VAAPI/NVENC/QSV/VideoToolbox/MediaCodec/Media Foundation）。
- 没有 muxer（MP4/FLV/TS）与网络 sink（RTMP/SRT/RTP/WebRTC）。
- 没有码率控制、关键帧请求、网络背压、pacing。
- 没有 EOS，编码器尾部延迟（B 帧、lookahead）无法 flush。

**业界做法**

- FFmpeg：`AVCodecContext` + `AVFrame` + hwaccel（`AVHWDeviceContext`）；
- GStreamer：`va*`/`nv*` 插件、`qtmux`/`flvmux`、`rtmpsink`；
- WebRTC：encoder/decoder 接口、pacing、NACK/FEC、拥塞控制；
- libobs：每个输出/编码器独立，硬件编码；
- DeepStream：解码→推理→编码全 GPU。

**建议**

- `Element` 接口：`configure(caps)` / `process` / `flush` / `requestKeyframe`；
- extradata 用 `MediaBuffer` 携带；keyframe flag 进帧元数据；
- 硬件抽象层：device + surface + 零拷贝路径（host ↔ dmabuf ↔ texture）；
- `MuxerElement`（按 DTS 交织）+ `NetSink`（socket 背压 → 编码器降码率/丢帧）；
- EOS → 编码器 flush → muxer trailer → 关闭连接。

**验收**：单路 1080p30 软/硬编可跑；RTMP 推流 30 分钟无累积延迟、无 A/V 漂移。

---

### 2.7 混画混音

**现状**

- 多输入边只是「帧进入同一个输入队列，按到达顺序」；没有 compositor / mixer。
- 没有图层、alpha、blend、位置、缩放、颜色空间处理。
- 没有采样级混音：planar PCM 没有按声道访问接口，没有重采样、没有限幅、
  没有统一采样格式。
- 没有按 PTS 对齐的合成时机。

**业界做法**

- GStreamer：`compositor`（N 路视频 + 布局/alpha）、`audiomixer`（采样级混合）；
- libobs：场景/图层 + 固定 block 音频混音；
- WebRTC：`AudioMixer`、视频合成/画布。

**建议**

- `CompositorElement`：N 视频输入 + 布局/alpha/blend/缩放，GPU 优先；
  按输出 PTS 取每路最近帧，缺失/迟到按策略填充或丢帧。
- `AudioMixerElement`：统一到 float planar，按样本时钟累加、重采样、限幅。
- 依赖 2.5 的 Clock/Segment，否则「混」无法对齐。

**验收**：2 路 1080p + OSD 合成 60fps；混音无爆音、无漂移。

---

### 2.8 生命周期、错误与状态机

**现状**

- `onProcess`/`onProduce` 抛异常被吞成 `MF_ERR_UNKNOWN`，图不知道节点已坏；
- 没有 EOS：源停止产帧（`MF_ERR_EMPTY`）与「流结束」不可区分，decoder/encoder/
  muxer 无法 flush；
- 没有 PAUSED/PLAYING、seek/flush、状态查询；
- `stop()` 会 join 驱动线程，如果节点内部阻塞（例如摄像头 read），停止会卡住；
- `flush()` 清空队列但不重置 source 的帧序号/节奏（源节点没有重载 `onFlush`）。

**业界做法**

- GStreamer：`GstBus`（ERROR/WARNING/EOS/STATE_CHANGED）+ 状态机 + flush serial；
- Media Foundation：Topology + 状态事件；
- WebRTC：信令/状态回调、EOS。

**建议**

- 增加 `Bus`：error / warning / eos / state-changed / stats 消息，外部可订阅；
- EOS 显式传播：source `pushEos()` → 下游 drain → muxer finalize → 图完成；
- 状态机：NULL / READY / PAUSED / PLAYING；暂停时停止拉流但保留资源；
- flush 带 serial（丢弃旧数据，避免 seek 后旧帧穿模）；
- 节点超时/取消：`stop(timeout)`、可中断的源读取。

---

### 2.9 可观测性与测试

**现状**：只有每节点计数器；没有延迟直方图、队列水位、端到端 trace、图可视化；
测试是功能性的，没有性能/稳定性/故障注入基准。

**建议**

- 每节点：queue depth、processed/dropped、latency p50/p99、CPU 时间；
- 每帧可选 trace id（采样），导出 Chrome Trace / Perfetto / Tracy；
- 图导出 DOT（类似 `GST_DEBUG_DUMP_DOT`），便于排查拓扑；
- benchmark 进 CI：1080p60 直通、4K60 缩放/翻转、A/V 同步、8 小时 soak；
- JSON 配置 fuzz（当前解析器有深度限制，但没有尺寸/数值边界测试）。

---

### 2.10 API 与工程化

- `pushVideo("nodeId", ...)` 每次 `std::map<string,...>` 查找；建议预解析为
  `PortHandle`（指针/索引），热路径不做字符串比较。
- `FilterRegistry` 是全局单例；测试/多图场景建议 per-graph 注册表或显式传入。
- JSON 没有 schema 版本、字段校验、数值上限；`video.source` 的 `width/height`
  无上限，`GetPictureSize` 的 int 运算可能溢出，恶意/错误配置可导致巨大分配。
- 图不支持运行时增删节点（`start()` 后只能 stop → 重新 load → start）。
- 只有静态库，没有 C API/ABI/插件动态加载；对外集成成本较高。
- 字符串错误信息（`std::string*`）尚可，但没有错误码枚举分层的统一约定。

---

## 3. 业界架构对照：借鉴什么、不照搬什么

| 系统 | 核心抽象 | 值得借鉴 | 不建议照搬 |
| --- | --- | --- | --- |
| GStreamer | Pad/Caps/Buffer/Pool/Bus/Clock/State | caps 协商、buffer pool + COW、bus 消息、状态机、latency query、queue leaky、trace/dot | 插件 ABI 的复杂度、GObject 反射、过度动态化 |
| WebRTC | VideoFrame/TaskQueue/JitterBuffer/Pacer | 不可变帧 + 零拷贝、任务队列、按延迟丢帧、A/V 同步、NACK/FEC/pacing | 完整 RTP/拥塞控制栈（除非做 WebRTC 产品） |
| libobs | Source/Scene/Output/Encoder + GPU | 采集/渲染/编码分离、GPU texture 共享、固定 fps 调度、音频 block 混音 | 与 OBS 场景系统强绑定的 UI 模型 |
| FFmpeg libavfilter | FilterGraph/Link/BufferRef | format negotiation、AVFrame refcount、buffersrc/sink、线程 slice/frame | 过长的 filter 注册表与命令行式配置 |
| MediaPipe | CalculatorGraph + Packet/Timestamp | 数据流图 + 时间戳 + flow limiter、图配置即代码/JSON | 为移动端推理服务的特殊调度假设 |
| DeepStream | GStreamer + NvBufSurface | 全链路零拷贝、批处理（streammux） | 强依赖 NVIDIA 硬件 |
| PipeWire | Node/Port/Buffer/dmabuf + RT 调度 | 实时图调度、buffer 协商、dmabuf 零拷贝 | 桌面会话管理的复杂度 |
| CoreMedia/AVFoundation | CMSampleBuffer/CVPixelBuffer/CMClock | 引用计数样本、像素缓冲池、时钟/时间基 | 平台封闭 API |

**共性结论**：所有成熟架构都把「缓冲/内存域」「Pad/Caps」「时钟/时间基」「队列策略」
「EOS/状态」作为一等公民；没有一个是靠「每帧深拷贝 + 单线程串行」做到低延迟高吞吐的。

---

## 4. 建议的目标形态

```
        ┌──────────────┐  Caps  ┌──────────────┐  Edge(Queue+Policy)  ┌──────────────┐
        │ Source       │───────▶│ Element      │─────────────────────▶│ Sink         │
        │ capture/file │  Pad   │ N in / M out │                      │ render/mux   │
        └──────────────┘        └──────────────┘                      └──────────────┘
               │                       ▲                                      │
               │ event/deadline        │ Executor(线程池/单线程 inline)        │ clock
               └───────────────────────┴──────────────────────────────────────┘
```

核心对象（建议新增，逐步替换现有实现）：

```cpp
// 引用计数 + 池 + 内存域
class MediaBuffer {
public:
    BufferPool* pool() const;
    MemoryDomain domain() const;        // Host / DmaBuf / Texture
    const Caps& caps() const;
    Timestamp pts, dts, duration;
    FrameFlags flags;                   // keyframe / eos / discontinuity
    std::span<Plane> planes();
    MediaBuffer* makeWritable();        // refcount==1 -> this, else pool copy
};

class BufferPool { /* acquire/release，按 caps+size 分级 */ };

// Pad + Caps
class Pad {
public:
    MediaType type;
    Direction direction;
    Caps caps;
    QueuePolicy policy;
    size_t maxBuffers, maxTimeMs;
};

class Element {
public:
    virtual bool configure(const Caps& in, Caps& out) = 0;  // 协商
    virtual int process(MediaBufferRef in, Pad& out) = 0;
    virtual void flush(uint64_t serial) = 0;
    virtual void eos() = 0;
    std::vector<Pad> sinkPads, srcPads;
};

class Graph {
    Clock clock;          // 音频主时钟
    Bus bus;              // error/eos/state/stats
    Executor executor;    // inline / pool / per-stage
};
```

执行模型建议提供三种 profile：

| Profile | 线程 | 队列 | 批处理 | 适用 |
| --- | --- | --- | --- | --- |
| `inline` | 单线程（采集/音频 RT 线程内联） | 0~1 | 1 | 端到端最低延迟（采集→编码→推流同线程） |
| `balanced` | 线程池按 stage 调度 | 2~4 | 1~4 | 通用 |
| `throughput` | 每 stage worker / 多核并行 | 8~32 | 8+ | 转码、多路录制 |

---

## 5. 路线图（按目标收益排序）

### P0：决定能否达到目标（建议 2~4 周，视团队规模）

| # | 改动 | 收益 | 风险 |
| --- | --- | --- | --- |
| 1 | `MediaBuffer` + `BufferPool` + 引用计数 + COW；扇出零拷贝 **（首版已完成）** | 去掉每帧 malloc 与扇出深拷贝；4K 多分支可行 | 触及所有数据路径，需要兼容层 |
| 2 | Executor 线程模型（inline/池/每 stage）+ 边队列 + 低延迟 profile（queue=1、batch=1）**（profile/每角色线程参数、可配置 batch、节点队列策略、SPSC 节点队列已落地；Graph-owned 边队列/延迟预算待做）** | 4K/多路可扩展；延迟从数百 ms 降到个位数帧 | 线程/队列调试复杂 |
| 3 | 统一时间基 + Clock + 音频主时钟 + 源 deadline 调度 + 丢帧策略 **（media_clock/源 pacing/rate 调度/队列丢帧已落地；音频主时钟与 A/V 同步待做）** | A/V 同步、低延迟可度量 | 需要改 source/sink 语义 |
| 4 | EOS + Bus + 状态机（至少 PLAYING/PAUSED + error/eos） **（EOS/drain 状态已落地；Bus/PAUSED/ERROR 待做）** | 编解码/推流可正确收尾；错误可诊断 | API 变更 |
| 5 | Benchmark + 延迟直方图 + 队列水位进 CI | 让「极致性能」可度量、可回归 | 需要目标硬件/场景 |

### P1：能力补齐（1~3 个月）

- Pad/Caps 协商 + 自动插入 convert/scale/resample；显式 tee/queue；
- 多 pad 节点：muxer、compositor、audio mixer；
- 编解码节点 + extradata/keyframe/flush + 硬件加速抽象（NVENC H.264 首版已完成）；
- RTMP/SRT/RTP/WebRTC 网络 sink + pacing + 背压；
- 运行时图变更（双缓冲切换）与 JSON schema/版本/边界校验。

### P2：极致优化与生态（3 个月+）

- dmabuf/GPU texture 零拷贝（采集→编码→渲染同域）；
- SIMD/GPU 滤镜（libyuv/swscale/自研 kernel）；
- HDR/色彩管理（P010、BT.2020、HDR10 元数据）；
- C API/ABI、插件动态加载、多进程拆分（采集/编码/推流分进程）；
- 分布式/多机图（如需要）。

---

## 6. 具体代码问题清单（可直接开 issue）

| 位置 | 问题 | 建议 |
| --- | --- | --- |
| `mediafilter_graph.h:195` | `kFramesPerPass=8` 固定批处理，低延迟场景引入最多 8 帧批延迟 | profile 化，低延迟 batch=1 |
| `mediafilter_graph.h:196` | 源节点 5ms 轮询，交付抖动与延迟下限 | 源提供 next deadline / 事件通知，`wait_until` |
| `mediafilter_graph.cpp:498/513` | 扇出对每条分支深拷贝整帧 | 不可变 buffer + 引用计数；COW |
| `filter/mediafilter.h` `process()` | 每帧两次加锁（取帧、更新统计），`emit` 再锁 | 统计原子化/批量；单次锁完成 pop+stat |
| `mediafilter.h` `notify_all` | 每次 push/pull 唤醒所有驱动线程 | 按媒体类型的 cv / `notify_one`；合并通知 |
| `picture_raw.cpp` `planeInfo()` | const 方法 `const_cast` 返回可写指针 | 拆 const/mutable 接口，或返回 span |
| `video_source_filter.cpp` / `audio_source_filter.cpp` | PTS 单位 µs vs ms 不一致 | 统一 Timestamp + Timebase |
| `audio_source_filter.cpp` | 生成 vector 再 `appendData` 拷贝 | 直接写入 PcmData 的 buffer |
| `codec_data.h` `AudioCodec` | header 固定 128 字节 | extradata 用 `MemBuf`，支持任意长度 |
| `codec_data.h` `PictureCodec` | 无 extradata/keyframe 标志 | 增加 `MemBuf extradata` 与 `flags` |
| `frame_metadata.h` | `map<string,string>` 每帧分配 | typed frame info + small_vector |
| `media_data.h` `setExtraData(void*)` | 裸指针，生命周期/所有权不明 | 移除或改为带 deleter 的持有类型 |
| `filter_registry.cpp` | 全局单例 | 支持 per-graph 注册表，便于测试/多租户 |
| `mediafilter_graph.cpp` `readCapacity` | 容量无上限；source 尺寸无上限 | 配置边界（如 16K、时长/内存上限） |
| `video_format.h` `GetPictureSize` | int 运算，超大尺寸可能溢出 | 使用 `int64_t` + 上限校验 |
| `mediafilter_graph.cpp` `transferNode` | clone 失败会部分投递，语义模糊 | 预分配/池化，失败即整帧丢弃并计数 |
| `graph` `stop()` | 节点阻塞时 join 无超时 | 可取消节点 + stop(timeout) |
| `graph` `flush()` | 不重置 source 帧序号/节奏 | `onFlush` 由 source 重载，flush 带 serial |
| `graph` `pushVideo(id,...)` | 字符串 map 查找在热路径 | PortHandle 预解析 |
| `graph` 统计 | 无延迟/水位/丢帧策略 | 见 2.9 |

---

## 7. 建议的验收标准（SLO）

在目标硬件与目标 codec 下建立可重复 benchmark，建议初始门槛：

| 指标 | 目标 |
| --- | --- |
| 1080p60 采集→编码→推流 端到端 p99 | < 50ms（局域网），抖动 < 10ms |
| 4K60 单路 采集→显示 端到端 p99 | < 33ms（1 帧） |
| A/V 同步偏差 | 长期 < 10ms，无累积漂移 |
| 稳态每帧 malloc | 0 次（池化） |
| 4K 4 分支扇出拷贝 | 0 次整帧拷贝（引用计数） |
| 4K 单帧 flip/scale（SIMD） | < 1ms |
| 1080p30 软编 CPU | 单核 < 50%（x264 veryfast 参考） |
| 8 小时 soak | 无内存增长、无队列持续增长、无 A/V 漂移 |
| 音频 xrun | 0 |

---

## 8. 不建议现在做的事

- **不要**为了对齐 GStreamer 去做完整插件 ABI/GObject 兼容层；
- **不要**在没有 benchmark 前做大规模微优化（虚函数、shared_ptr 原子操作等
  在 60fps 下都不是主要成本）；
- **不要**同时重写数据面与图模型：先做 buffer/executor（P0），再做 pad/caps（P1），
  避免一次性变更过大；
- **不要**为了「通用」引入过多抽象：先把目标场景（几路、什么分辨率、什么 codec、
  什么传输协议）定清楚，再决定抽象边界。

---

## 9. 保留的优点

- 节点无线程、`push/process/pull` 语义清晰，单测容易写（当前 62 个用例、ASan/TSan
  clean 是很好的基础）；
- JSON 建图 + 注册表 + 端口模型，适合做「运行时组装」；
- 源节点抽象已经能表达采集类节点，方向正确；
- 统一的数据帧模型（codec + raw 同帧）对转码链路友好；
- 零依赖 JSON、无第三方测试框架，工程轻量。

**总结**：这是一个优秀的「控制面 + 节点框架」原型，但要达到「极致性能与低延迟 +
混画混音 + 编解码 + 推流」，需要把**数据面（buffer/pool/zero-copy）、执行面
（executor/队列/时钟）、图模型（pad/caps/mux）**三件事当作下一阶段的主线，
而不是继续在现有模型上叠加功能节点。
