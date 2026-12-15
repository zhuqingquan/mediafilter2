# mediafilter2

音视频处理节点库。每个处理节点（缩放、翻转、音频增益、混音、编解码……）都是一个
`mediafilter<T>` 对象，**节点内部不创建任何线程**，只暴露「输入帧 / 获取处理结果」
的接口，由外部调用者决定在什么线程、什么时机驱动处理。

在此之上提供 `mediafilter_graph`：**运行时由 JSON 动态创建**的处理图，图内持有多个
`mediafilter` 对象和 Graph 的 `Executor`（线程所有权集中在这里），按拓扑序驱动
帧在图中流动。

数据面提供 `MediaBuffer` / `MediaBufferPool`：引用计数、帧池、COW、NV12/Texture
零拷贝、NvBufSurface/CUDA 设备内存；执行线程由 Graph 的 `Executor` 统一管理。

已接入**显示器采集 → NVENC 硬件编码**：默认走 **XComposite + EGLImage + CUDA-GL
interop 零拷贝**（窗口 pixmap → GL 纹理 → FBO → CUDA array → NVENC，CPU 不搬运
像素），无合成器/无 `EGL_KHR_image_pixmap` 时自动回退 **XShm + H2D**。输出
Annex-B H.264；720p 端到端延迟 p50 约 2.6 ms（XShm）/ 12 ms（XComposite，
含 GL 合成），1440p 约 7.2 / 15 ms。

另提供不依赖第三方音视频库的 **MP4 / MOV / AVI demux 与裸流拆分**模块：
ISO BMFF（MP4/MOV，含 QuickTime audio v0/v1）与 RIFF AVI/OpenDML；
输出 H.264/H.265 Annex-B、AAC ADTS、MP3、MJPEG、MPEG-4 Visual、WAV(PCM)；
`MediaDemuxer` 自动识别容器，`MediaSplitter` 拆流；MP4 路径带与 FFmpeg
stream-copy 的 benchmark。该模块目前是独立模块（Graph 尚没有多输出端口 demux
源），详见 [docs/mp4-demux.md](docs/mp4-demux.md)；**Demuxer / Muxer 格式支持与不支持
总表**见 [docs/media-format-support.md](docs/media-format-support.md)。当前没有
MP4/MOV/AVI 容器 muxer，只有拆流层内有限的 WAV(PCM)/ADTS(AAC)/Annex-B 写出。

基础数据结构参考了
[zhuqingquan/media_filter](https://github.com/zhuqingquan/media_filter)：
`MemBuf`、`PictureRaw`、`PcmData`、`PictureCodec`、`AudioCodec`、`mediadata_tpl`、
`PICTURE_FORMAT`、`PCM_FORMAT`、`FrameMetaData` 等，并在其基础上做了整理与修正
（见文末「与参考库的差异」）。

> 新开发者/编码代理请先读 [AGENT.md](AGENT.md)，其中汇总了架构、设计原则、
> 当前主路径、已知限制和开发检查清单。

## 设计

### 1. 一个节点 = 一个 `mediafilter<T>`

```cpp
template <typename T>
class mediafilter;   // T = VideoData 或 AudioData
```

- `mediafilter<VideoData>`：视频节点
- `mediafilter<AudioData>`：音频节点

`VideoData` / `AudioData` 同时容纳「码流帧 + 原始帧」
（`mediadata_tpl<CodecData, RawData>`），因此解码、编码类节点也能用同一个模板表达，
不需要为输入/输出定义两套类型。

### 2. 节点没有线程，只有三组接口

| 接口 | 说明 |
| --- | --- |
| `push(frame)` | 外部把待处理的帧放入输入队列，不阻塞；队列满返回 `MF_ERR_BUSY` |
| `process(n)` | 外部在**自己的线程**里驱动节点处理至多 n 帧，内部调用 `onProcess()` |
| `pull(out)` | 外部取走处理完的帧，不阻塞；没有数据返回 `false` |

子类只需要实现一个函数：

```cpp
class MyFilter : public mediafilter<VideoData>
{
protected:
    int onProcess(frame_ptr in, output_sink& out) override
    {
        // 处理 in，然后输出 0..N 帧
        return out.emit(std::move(in));
    }
};
```

- `in` 的所有权已经从输入队列转移到节点，可以原地修改后 `out.emit(std::move(in))`
  输出，避免一次整帧拷贝；
- `out.emit()` 可以调用 0 次（丢帧）、1 次或多次（插帧、1:N 扇出）；
- 返回 `MF_SUCCESS` 表示这一帧处理完成，返回其它值表示失败（计入统计并丢弃）。

### 3. 背压

- **输入队列是硬上限**：满了 `push()` 返回 `MF_ERR_BUSY`，由上游降速或重试；
- **输出队列是软上限**：达到 `outputCapacity()` 后 `process()` 暂停从输入队列取帧，
  已经产生的帧不会被丢弃，因此 1:N 节点也不会因为扇出而丢数据。

### 4. 线程模型

- 队列由内部 mutex 保护，`push()` / `pull()` 可以与 `process()` 并发；
- 同一个节点同一时刻只允许一个线程执行 `process()`（单消费者），并发调用时后到的
  直接返回 0；
- 节点内部没有任何工作线程、定时器或阻塞等待，行为完全由外部驱动，方便接入已有的
  解码线程、渲染线程、定时器或协程调度。

### 5. 链式驱动（可选）

`mediafilter_chain<T>` 把多个节点串起来，负责把上游节点的输出搬运到下游节点的输入，
并驱动整条链：

```cpp
mediafilter_chain<VideoData> chain;
chain.addFilter(flip);
chain.addFilter(scale);

chain.push(frame);      // 生产者线程
chain.pump();           // 推动处理，可重复调用
VideoData::SPtr out;
while (chain.pull(out)) { /* 消费 */ }
```

链本身同样没有线程。

### 6. 运行时 Graph（JSON 描述）

`mediafilter_graph` 是一个图（DAG）数据结构：节点是 `mediafilter` 对象，边是数据流向。
图在运行时由 JSON 创建；线程所有权集中在 Graph 的 **Executor**（媒体驱动 +
采集源 worker），节点本身仍然无线程：

```json
{
  "name": "av_graph",
  "nodes": [
    { "id": "vin",  "type": "video.passthrough", "inputCapacity": 8, "outputCapacity": 8 },
    { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
    { "id": "vout", "type": "video.passthrough" },
    { "id": "ain",  "type": "audio.gain", "params": { "gain": 0.5 } },
    { "id": "aout", "type": "audio.passthrough" }
  ],
  "edges": [
    { "from": "vin",  "to": "flip" },
    { "from": "flip", "to": "vout" },
    { "from": "ain",  "to": "aout" }
  ]
}
```

```cpp
mediafilter_graph graph;
std::string error;
graph.loadFromJson(json, &error);   // 或 loadFromFile()
graph.start();                      // 启动 Executor（媒体驱动 + 源 worker）

graph.pushVideo("vin", frame);      // 送入输入端口（没有上游的节点）
VideoData::SPtr out;
graph.pullVideo("vout", out);       // 从输出端口取结果（没有下游的节点）

graph.stop();
```

要点：

- **建图在运行时**：`FilterRegistry` 把 `type` 字符串映射为工厂，`loadFromJson()` 时
  才创建节点对象；
- **Executor 线程**：支持 `serial`（默认，每媒体一条驱动 + 阻塞源 worker）、
  `inline`（单线程整图）、`pool`（固定线程池调度非源 stage）、`per-stage`
  （每节点一个 worker，分支并行）；源节点由 Executor 按 `sourceFps()` 驱动
  `produce()`，节点内部不创建线程；
- **线程参数**：JSON `executor` 可配 profile、pool 线程数、video/audio/source/
  pool 的 CPU 亲和性、`SCHED_FIFO` 实时优先级；权限不足只记录 warning；
- **运行时策略**：JSON `runtime` 选择 `throughput`（转码尽快跑）/`realtime`
  （直播节拍+丢帧）/`playback`（媒体时钟×rate），并配置 batch、队列容量与
  `block/drop-oldest/drop-newest`；
- **Graph-owned EdgeQueue / SPSC / LatestSlot**：serial/inline/per-stage 默认
  走 Graph-owned 边队列；block/drop-newest 用 SPSC，drop-oldest 用 LatestSlot；
  `queue.owner=node` 仅保留 mutex legacy（pool 自动使用）；
  `queue.backend` / Auto / per-node backend 已移除；节点只覆盖
  `queue.policy/capacity`；节点支持 `processFrame/emit` 直连；
- **端口**：没有上游的节点是输入端口，没有下游的节点是输出端口，外部只与端口交互；
- **边语义**：一个节点有多条输出边时帧会广播，除最后一条分支外都会做**深拷贝**，
  避免多个分支共享同一帧被原地修改；多条输入边进入同一节点时按到达顺序入队；
- **源节点（自产帧）**：`isSource() == true` 的节点没有上游，由 Executor 驱动
  `produce()` 产帧（屏幕采集、摄像头、麦克风、测试信号源）。因此这类图
  **不需要外部 push**，`start()` 后数据就会自动沿边流动；源节点不算输入端口，
  外部 push 到源节点会被拒绝；源输出队列满时 `produce()` 返回 `MF_ERR_BUSY`，
  Executor 稍后再试，形成背压；
- **只支持 DAG**：建图时做拓扑排序，检测到环会报错；
- **可扩展类型**：`FilterRegistry::instance().addType("my.filter", MediaKind::Video, factory)`
  即可注册自定义节点，JSON 中就能使用；
- **Executor profile**：`serial`/`inline`/`pool`/`per-stage`，以及 CPU 亲和性/
  `SCHED_FIFO` 配置，详见 [docs/execution-model.md](docs/execution-model.md)；
- **RuntimePolicy**：`throughput`/`realtime`/`playback`、媒体时钟 rate、可配置
  batch、队列丢弃策略、EOS，详见 [docs/runtime-policy.md](docs/runtime-policy.md)。

JSON 字段：

| 字段 | 说明 |
| --- | --- |
| `name` | 可选，图名称 |
| `nodes[].id` | 节点唯一 id |
| `nodes[].type` | 注册表中的节点类型名 |
| `nodes[].params` | 可选，节点参数对象，由具体工厂解释 |
| `executor` | 可选，Executor 配置（profile/threads/CPU 亲和性/realtime） |
| `runtime` | 可选，业务运行时策略（mode/rate/batch/queue/clock） |
| `nodes[].inputCapacity` / `outputCapacity` | 可选，输入/输出队列容量，默认 8 |
| `edges[].from` / `edges[].to` | 边的起点/终点，必须属于同一媒体类型 |

内置节点类型：

| 类型 | 媒体 | params |
| --- | --- | --- |
| `video.passthrough` | video | 无 |
| `video.flip` | video | `axis`: `horizontal`（默认）/ `vertical` / `both` |
| `audio.passthrough` | audio | 无 |
| `audio.gain` | audio | `gain`: 数字，默认 1.0，不能为负 |
| `video.source` | video | `width`/`height`/`fps`/`frames`（0 表示不限制），生成测试图案 |
| `audio.source` | audio | `samplerate`/`channels`/`samplesPerFrame`/`frames`/`frequency`，生成正弦波 |
| `video.screen` | video | `width`/`height`/`x`/`y`/`fps`/`frames`/`buffers`/`backend`，X11 屏幕采集（需 X11+CUDA）；`backend` 为 `auto`（默认）/`xcomposite`/`xshm` |
| `video.nvenc` | video | `fps`/`bitrateKbps`/`gop`/`width`/`height`，NVENC H.264 编码（需 CUDA） |
| `video.display` | video | `title`/`display`（X display 名）/`width`/`height`（窗口尺寸，0=跟随帧；非 0 时软件缩放），X11 窗口预览（验证节点，需 X11+CUDA） |

源节点示例（把 `video.source` 换成自定义的屏幕采集类型即可）：

```json
{
  "nodes": [
    { "id": "screen", "type": "video.source", "params": { "width": 1280, "height": 720, "fps": 30 } },
    { "id": "encode", "type": "video.flip" },
    { "id": "out",    "type": "video.passthrough" }
  ],
  "edges": [
    { "from": "screen", "to": "encode" },
    { "from": "encode", "to": "out" }
  ]
}
```

```cpp
graph.loadFromFile("source_graph.json", &error);
graph.start();               // 不需要 push，源节点自己产帧
while (graph.pullVideo("out", frame)) { /* 消费 */ }
```

完整示例见 `examples/graph_demo.cpp`、`examples/configs/av_graph.json`
（外部 push）和 `examples/configs/source_graph.json`（源节点自产帧）。

### 7. 内存、缓冲与零拷贝

- **MediaBuffer + BufferPtr**：侵入式引用计数；跨节点只传引用（1080p 约 3ns/次），
  不拷贝画面；
- **MediaBufferPool**：按格式/尺寸复用，稳态 0 次 malloc；统计分配/复用/峰值；
- **COW**：`makeWritable()` 在唯一引用时只增加引用、不复制；共享时 Host 复制
  一次；设备内存返回 nullptr（需申请新 surface）；
- **Surface 零拷贝**：`NvBufSurface` 适配接口（Jetson NVMM）、可选 `CudaSurface`
  （x86 + NVIDIA GPU）、`GlTextureSurface`（XComposite 的 CUarray 视图）；
  解码→推理→编码只传 `nativeHandle()`，CPU 不参与；
- **释放回调**：引用归零、buffer delete/回收**之后**执行；设备 slot 必须用
  `shared_ptr` 捕获，回调只改原子状态，不能访问 buffer；
- **TextureRef**：GPU 纹理引用计数 + lock/unlock + 释放回调；
- **LatestFrameBuffer**：通用双缓冲工具，满了丢最旧帧（异步源实现已改为
  Executor worker 直接驱动，见 execution-model.md）；
- **video.async_source**：帧池 + Executor source worker 驱动的源节点，节点内部
  不创建线程。

```cpp
auto pool = MediaBufferPool::create(8);
BufferPtr frame = pool->acquireVideo(PICTURE_FORMAT(1920, 1080, PIXFMT_E_NV12));

BufferPtr branch = frame;                 // 引用共享，零拷贝
if (!frame->isWritable())
    frame = frame->makeWritable();        // COW
```

设计细节、NvBufSurface/CUDA 后端、测试与基准见
[docs/buffer-design.md](docs/buffer-design.md)。

### 8. 显示器采集 + NVENC 硬件编码

屏幕采集默认走 **XComposite 零拷贝**（窗口 pixmap → EGLImage → GL FBO →
CUDA array → NVENC CUDAARRAY），无合成器/无 `EGL_KHR_image_pixmap` 时自动回退
**XShm + H2D**；也可用 `backend` 显式指定。`video.nvenc` 动态加载
`libnvidia-encode.so.1`，支持 CUDA 设备指针与 CUDA array 输入，输出 Annex-B H.264。

```json
{
  "nodes": [
    { "id": "screen", "type": "video.screen",
      "params": { "width": 1280, "height": 720, "fps": 60, "frames": 300,
                  "buffers": 4, "backend": "auto" } },
    { "id": "enc", "type": "video.nvenc",
      "params": { "fps": 60, "bitrateKbps": 8000, "gop": 120 } }
  ],
  "edges": [ { "from": "screen", "to": "enc" } ]
}
```

```bash
./build-rel/mediafilter2_screen_nvenc_demo examples/configs/screen_nvenc.json /tmp/out.h264
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xcomposite
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xshm

# 采集 -> 编码 + 同步窗口预览（per-stage；预览窗口与采集区域错开）
./build-rel/mediafilter2_screen_display_demo \
    examples/configs/screen_nvenc_display.json /tmp/out.h264 300
```

采集实现（后端选择/回退、窗口合成、EGL/CUDA-GL interop、slot 生命周期、线程模型、
测试与限制）见 [docs/display-capture.md](docs/display-capture.md)；
编码实现见 [docs/nvenc-encoding.md](docs/nvenc-encoding.md)；
Executor profile/亲和性/实时优先级见 [docs/execution-model.md](docs/execution-model.md)。

`video.display` 是验证节点：设备帧做一次显式 D2H 后用 `XShmPutImage` 显示
（不可用时分块 `XPutImage`）。XComposite 会跳过已注册的预览窗口，因此示例的
全屏预览不会自采集；XShm 抓 root 无法排除窗口，需把预览放到另一个 X display
或让窗口避开采集区域。
XComposite 的“零拷贝”指没有 CPU 像素拷贝，但 GPU 合成所有窗口仍有 CPU
draw-call 成本；实测数据见文末性能基线。

### 9. MP4 / MOV / AVI demux 与裸流拆分

`MediaDemuxer` 按文件内容自动识别容器：

- **ISO BMFF（MP4/MOV）**：`Mp4Demuxer` 解析 `moov → trak → mdia/minf/stbl →
  stsz/stts/ctts/stsc/stco/co64/stss`，支持 QuickTime audio sample entry v0/v1；
  `MovDemuxer` 是同一实现的别名；packet 按 DTS 交织。
- **AVI（RIFF/OpenDML）**：`AviDemuxer` 解析 `hdrl/avih/strl/strh/strf`、扫描
  `movi`（包括 `LIST rec ` 和追加的 `RIFF AVIX`），packet 保持文件 chunk 顺序；
  关键帧优先用 `idx1` 的 `AVIIF_KEYFRAME`，无 idx1 时按 H.264/H.265/MPEG-4 码流
  特征回退识别。
- 两条路径都只用 POSIX `mmap` 给出 sample view，不预读全部 payload；没有内部线程。

`MediaSplitter` 在 demux 之上写裸流：

| 容器 | 视频 | 音频 |
| --- | --- | --- |
| MP4/MOV | H.264 `avc1/avc3` + `avcC` → Annex-B `.h264`；H.265 `hvc1/hev1` + `hvcC` → `.h265` | AAC `mp4a`+`esds` → ADTS `.aac`；MP3-in-MP4 → `.mp3` |
| AVI | H.264/H.265（Annex-B 透传，或 avcC/hvcC 长度前缀转换）→ `.h264/.h265`；MPEG-4 Visual → `.m4v`；MJPEG → `.mjpeg` | AAC raw+ASC → ADTS `.aac`；MP3 → `.mp3`；PCM → WAV `.wav` |

```cpp
MediaDemuxer demuxer;
std::string error;
demuxer.open("input.avi", &error);           // 自动识别 mp4/mov/avi
// demuxer.format() / demuxer.tracks()

DemuxPacket packet;
while (demuxer.readNextPacket(packet, &error) == DemuxReadStatus::Ok)
{
    // packet.data 指向只读 mmap；packet.dts/pts 是 track timescale ticks
}

MediaSplitOptions options;                   // overwrite / extractVideo / extractAudio
MediaSplitResult result;
MediaSplitter::split("input.avi", "out_dir", options, result, &error);
// out_dir/input.track1.h264, out_dir/input.track2.aac ...
```

已知容器时也可以直接用 `Mp4Demuxer` / `MovDemuxer` / `AviDemuxer`；旧的
`Mp4TrackInfo`、`Mp4Packet`、`Mp4ReadStatus`、`Mp4Splitter`、
`Mp4SplitOptions`、`mp4SplitOutputFileName` 等名称保留为兼容别名。

```bash
./build-rel/mediafilter2_demux input.mov --list
./build-rel/mediafilter2_demux input.avi out_dir --overwrite
./build-rel/mediafilter2_demux_bench /tmp/mp4bench/bench_1080p_60s.mp4 10
```

失败时会清理本次写入的输出文件（`overwrite=true` 时包括已被覆盖的旧文件）；
已存在文件在 `overwrite=false` 时不会被覆盖或删除。`mediafilter2_mp4_demux`
仍作为同一实现的兼容命令保留。支持矩阵、AVI 细节、边界校验、已知限制和测试见
[docs/mp4-demux.md](docs/mp4-demux.md)；按“容器 × 编码 × Muxer”整理的支持/不支持
速查表见 [docs/media-format-support.md](docs/media-format-support.md)。

## 目录结构

```
mediafilter2/
├── CMakeLists.txt
├── include/mediafilter2/
│   ├── avcommon/          # 基础格式：内存、像素格式、PCM 格式、FOURCC、帧元数据
│   │   ├── memory_allocator.h
│   │   ├── mem_buffer.h
│   │   ├── video_format.h
│   │   ├── audio_format.h
│   │   ├── fourcc.h
│   │   └── frame_metadata.h
│   ├── frame/             # 数据帧
│   │   ├── picture_raw.h    # 原始图像（PICTURE_FORMAT + MemBuf + 平面访问）
│   │   ├── pcm_data.h       # PCM 音频帧
│   │   ├── codec_data.h     # 编码帧（PictureCodec / AudioCodec）
│   │   ├── media_data.h     # mediadata_tpl<CodecData, RawData>
│   │   ├── video_data.h     # VideoData
│   │   └── audio_data.h     # AudioData
│   ├── buffer/            # 内存/缓冲/零拷贝
│   │   ├── media_buffer.h       # MediaBuffer + BufferPtr（引用计数/COW）
│   │   ├── buffer_pool.h        # 帧池
│   │   ├── surface.h            # 设备内存抽象 + NVMM 后端接口
│   │   ├── nvbuf_surface.h      # NvBufSurface 包装
│   │   ├── cuda_surface.h       # CUDA 设备内存（可选）
│   │   ├── gl_texture_surface.h # GL/EGL 纹理 -> CUDA array surface
│   │   ├── texture_ref.h        # GPU 纹理引用计数
│   │   └── async_frame_buffer.h # 通用双缓冲工具（可独立使用）
│   ├── codec/             # 编解码
│   │   └── nvenc_encoder.h      # NVENC 封装（动态加载/设备指针/CUDA array）
│   ├── demux/             # 文件容器（独立模块，非 Graph filter）
│   │   ├── demux_types.h        # DemuxTrackInfo / DemuxPacket / Framing
│   │   ├── media_demuxer.h      # 自动识别 MP4/MOV/AVI
│   │   ├── mp4_demuxer.h        # non-fragmented ISO BMFF（MP4/MOV）
│   │   ├── mov_demuxer.h        # MOV 入口（Mp4Demuxer 别名）
│   │   ├── avi_demuxer.h        # RIFF AVI / OpenDML
│   │   ├── media_splitter.h     # MP4/MOV/AVI → 裸流
│   │   └── mp4_splitter.h       # 旧 API 兼容别名
│   ├── filter/            # 节点框架
│   │   ├── filter_result.h
│   │   ├── mediafilter.h    # ★ 节点模板
│   │   ├── mediafilter_chain.h
│   │   └── passthrough_filter.h
│   ├── filters/           # 具体节点示例
│   │   ├── audio_gain_filter.h
│   │   ├── async_video_source_filter.h  # 异步视频源（Executor worker 驱动）
│   │   ├── audio_source_filter.h    # 音频源（测试正弦波）
│   │   ├── video_flip_filter.h
│   │   ├── video_source_filter.h    # 视频源（测试图案）
│   │   ├── screen_capture_filter.h  # X11 屏幕采集源（设备内存）
│   │   ├── video_display_filter.h   # X11 窗口预览（验证节点）
│   │   └── nvenc_filter.h           # NVENC 编码节点
│   ├── graph/             # 运行时图
│   │   ├── executor.h       # ★ Graph Executor（线程所有权/源 worker）
│   │   ├── json.h           # 零依赖 JSON 解析
│   │   ├── media_kind.h
│   │   ├── filter_registry.h
│   │   └── mediafilter_graph.h  # ★ JSON 建图 + Executor 驱动
│   └── mediafilter2.h     # 汇总头文件
├── src/                   # 非模板实现
│   ├── executor.cpp            # ★ Graph Executor 实现
│   ├── mp4_demuxer.cpp          # ISO BMFF parser / sample tables
│   ├── avi_demuxer.cpp          # RIFF AVI/OpenDML parser + movi scan
│   ├── media_demuxer.cpp        # 容器自动识别/分发
│   ├── media_splitter.cpp       # Annex-B/ADTS/raw/WAV writer + 失败清理
│   ├── demux_codec_config.cpp   # avcC/hvcC/ASC 共用解析
│   ├── demux_file.cpp           # POSIX mmap 共用层
│   ├── capture_backend.h        # 采集后端接口
│   ├── video_display_filter.cpp # X11 预览节点实现
│   ├── xshm_capture.cpp         # XShm 后端
│   ├── xcomposite_capture.cpp   # XComposite+EGLImage+CUDA-GL 零拷贝后端
├── examples/
│   ├── demo_app.cpp
│   ├── graph_demo.cpp
│   ├── screen_nvenc_demo.cpp
│   ├── screen_nvenc_display_demo.cpp  # 采集->编码+窗口显示
│   ├── media_demux_demo.cpp           # MP4/MOV/AVI 拆流 CLI（自动识别）
│   └── configs/
│       ├── av_graph.json
│       ├── source_graph.json
│       ├── async_source_graph.json
│       ├── screen_nvenc.json
│       └── screen_nvenc_display.json
├── benchmarks/            # 基线性能测试
│   ├── bench_pipeline.cpp
│   ├── bench_buffer.cpp         # 内存/零拷贝基准
│   ├── bench_mp4_demux.cpp      # MP4 拆流 vs FFmpeg stream-copy
│   └── bench_screen_nvenc.cpp   # 采集+NVENC 基准
├── docs/
│   ├── application-scenarios.md # ★ 业务场景清单（持续补充）
│   ├── lockfree-architecture.md # ★ 无锁数据面/RingBuffer 设计
│   ├── lockfree-status.md       # ★ 无锁优化已完成/待优化状态
│   ├── lockfree-design-review.md # ★ 无锁实现复审：复杂度/过度设计判断
│   ├── lockfree-retrospective.md # ★ 无锁改造复盘：尝试/测试/最终取舍
│   ├── benchmarks/              # ★ benchmark 记录与前后对比
│   ├── architecture-review.md   # ★ 架构评审与路线图
│   ├── buffer-design.md         # ★ 内存/缓冲/零拷贝设计
│   ├── execution-model.md       # ★ Executor/线程所有权/源 worker
│   ├── runtime-policy.md        # ★ throughput/realtime/playback、队列、EOS
│   ├── display-capture.md       # ★ 显示器采集实现（XComposite/XShm）
│   ├── media-format-support.md  # ★ Demuxer/Muxer 格式支持与不支持矩阵
│   ├── mp4-demux.md             # ★ MP4/MOV/AVI demux 与裸流拆分
│   └── nvenc-encoding.md        # ★ NVENC 编码实现
└── tests/                 # 单元测试（无第三方依赖；含 tests/data/{mp4,mov,avi} fixture）
```

Benchmark 记录：
- [docs/benchmarks/2026-12-14-lockfree-phase1.md](docs/benchmarks/2026-12-14-lockfree-phase1.md)
- [docs/benchmarks/2026-12-15-mp4-demux.md](docs/benchmarks/2026-12-15-mp4-demux.md)

## 构建与测试

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo
cmake --build build
ctest --test-dir build --output-on-failure   # 或直接运行 ./build/mediafilter2_tests
./build/mediafilter2_demo
./build/mediafilter2_graph_demo                        # 使用内置 JSON（外部 push）
./build/mediafilter2_graph_demo examples/configs/av_graph.json
./build/mediafilter2_graph_demo examples/configs/source_graph.json   # 同步源节点
./build/mediafilter2_graph_demo examples/configs/async_source_graph.json  # Executor 源 worker
./build/mediafilter2_screen_nvenc_demo /tmp/out.h264 1280 720 60 300    # 屏幕采集+NVENC
./build/mediafilter2_demux tests/data/mp4/h264_aac.mp4 /tmp/mp4out --overwrite  # MP4/MOV/AVI 拆流
```

可选开关：

- `-DMEDIAFILTER2_BUILD_TESTS=OFF`
- `-DMEDIAFILTER2_BUILD_EXAMPLES=OFF`
- `-DMEDIAFILTER2_BUILD_BENCHMARKS=OFF`
- `-DMEDIAFILTER2_WITH_CUDA=OFF`（默认 ON，找到 CUDA Toolkit 时启用设备内存/NVENC）
- `-DMEDIAFILTER2_WITH_X11=OFF`（默认 ON，找到 X11 时启用屏幕采集）

> 屏幕采集 + NVENC 需要 X11 开发库（libX11/libXext/libXcomposite）、EGL、
> libepoxy 与 NVIDIA 驱动提供的 `libnvidia-encode.so.1`；NVENC 头文件已 vendored，
> 不要求安装 Video Codec SDK。缺少 XComposite/EGL/epoxy 时该功能不编译，
> 但库其余部分不受影响。

## 性能基线

基准测试需要 Release 构建：

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel
./build-rel/mediafilter2_bench
./build-rel/mediafilter2_buffer_bench
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xcomposite  # 需要 X11/CUDA/显示
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xshm         # 对比 H2D 路径
```

当前实现（12 核 VM、无 GPU、1080p I420，3 次运行范围）：

| 项目 | 结果 |
| --- | --- |
| 1080p 帧深拷贝 | 0.09–0.11 ms（≈30 GB/s） |
| 朴素 flip 1080p / 4K | 2.2–2.7 / 9.0–11.5 ms（无 SIMD） |
| 图 3 节点直通吞吐 | 1.3–1.7 µs/帧 |
| 图单帧延迟（3 节点） | p50 8.4–10.3 µs，p99 15.8–22.8 µs |
| 1→2 扇出 1080p | 2.5–2.6 ms/源帧（旧实现，深拷贝） |

内存/零拷贝基准（`mediafilter2_buffer_bench`）：

| 项目 | 结果 |
| --- | --- |
| 1080p 池 acquire/release | 47 ns/帧（稳态仅 1 次分配） |
| 1080p 深拷贝 | 0.064 ms/帧 |
| 1080p BufferPtr 共享 | 3.3 ns/帧 |
| 1080p 4 分支深拷贝 → 引用共享 | 0.325 ms → 48.8 ns |
| 异步双缓冲 publish+take | 16.8 ns/对 |
| CUDA 4K 3 阶段零拷贝 | 9.7 ns/帧（host memcpy 0.396 ms/帧） |

屏幕采集 + NVENC（`mediafilter2_screen_nvenc_bench`，RTX 3090 / CUDA 13.1；
物理显示器锁屏，XShm 抓 root 为黑帧，XComposite 抓窗口内容）：

| 场景 | 后端 | 帧率 | 编码 | CPU | p50 延迟 | p99 延迟 |
| --- | --- | --- | --- | --- | --- | --- |
| 1280×720@60 | xcomposite | 57.3 fps | 1.34 ms/帧 | 44.4% | 12.18 ms | 20.32 ms |
| 1280×720@60 | xshm | 58.7 fps | 1.16 ms/帧 | 6.4% | 2.57 ms | 3.38 ms |
| 2560×1440@60 | xcomposite | 52.6 fps | 4.02 ms/帧 | 49.7% | 14.82 ms | 41.78 ms |
| 2560×1440@60 | xshm | 56.9 fps | 3.84 ms/帧 | 13.7% | 7.16 ms | 40.52 ms |

Executor profile 验证（40 帧、两个 3ms 慢分支）：

| Profile | 40 帧耗时 |
| --- | --- |
| serial | 0.247 s |
| per-stage | 0.123 s |
| pool（2 worker） | 0.124 s |

屏幕采集 + 编码 + 窗口预览（640×360、120 帧）：

| Profile | 线程数 | 耗时 | fps |
| --- | --- | --- | --- |
| serial | 2 | 1.99 s | 60.4 |
| inline | 1 | 2.06 s | 58.2 |
| pool（2 worker） | 4 | 1.99 s | 60.4 |
| per-stage | 3 | 2.05 s | 58.7 |

结论：图框架的调度开销很小，真正的瓶颈在**数据拷贝、滤镜实现、单线程串行和队列深度**；
Buffer/Pool/零拷贝层已经把帧传递、扇出、设备内存这几条路径的成本降到了纳秒级。
XComposite 消除了采集侧的 CPU 像素拷贝，但 GPU 合成所有窗口的驱动/draw call
成本较高，且这部分采集/合成时间现在计入端到端延迟；后续用 XDamage/窗口树
缓存/遮挡剔除降低 CPU 与延迟。

MP4 demux/拆流（`mediafilter2_mp4_demux_bench`，FFmpeg 6.1.1 stream copy，
warm page cache，10 次迭代中位数；输入由 FFmpeg synthetic testsrc2/sine 生成）：

| 输入 | mediafilter2 | FFmpeg | 中位数加速比 |
| --- | ---: | ---: | ---: |
| 1080p / 60s，132 MiB，H.264+AAC | 127.7 ms | 170.3 ms | **1.33×** |
| 4K / 60s，491 MiB，H.264+AAC | 468.0 ms | 458.2 ms | **0.98×** |

计时包含打开输入、解析和写裸流文件，不包含后面的解码校验；FFmpeg 子进程启动
计入其耗时。校验结果：视频解码帧 SHA256 一致，AAC ADTS 字节完全一致；输出
字节数相差 30 B 来自 Annex-B 起始码/参数集写入策略。benchmark 工具现已通过
`MediaDemuxer` 支持 MP4/MOV 及带 H.264/H.265/AAC 轨道的 AVI 输入；上表两组
数据为 MP4 输入。完整环境与命令见
[docs/benchmarks/2026-12-15-mp4-demux.md](docs/benchmarks/2026-12-15-mp4-demux.md)。

## 架构评审（重要）

业务场景与架构能力映射见
[docs/application-scenarios.md](docs/application-scenarios.md)；无锁数据面设计见
[docs/lockfree-architecture.md](docs/lockfree-architecture.md)；优化状态见
[docs/lockfree-status.md](docs/lockfree-status.md)；复杂度复审见
[docs/lockfree-design-review.md](docs/lockfree-design-review.md)；改造复盘见
[docs/lockfree-retrospective.md](docs/lockfree-retrospective.md)；完整的架构评审见
[docs/architecture-review.md](docs/architecture-review.md)，包括：

- 与 GStreamer / WebRTC / libobs / MediaPipe / FFmpeg / DeepStream / PipeWire 的对照；
- 按数据面、执行模型、图模型、时间与同步、编解码、混画混音、生命周期、可观测性
  分层的问题清单与改进建议；
- P0/P1/P2 路线图与验收标准。

核心结论：控制面（JSON 建图、注册表、端口、无线程节点）方向正确；要达成
「极致性能与低延迟 + 混画混音 + 编解码 + 推流」，下一阶段的主线是
**Buffer/Pool/零拷贝、Executor 多线程执行、Pad/Caps + 时钟/A-V 同步**，
而不是继续叠加功能节点。

## 新增一个节点

1. 继承 `mediafilter<VideoData>` 或 `mediafilter<AudioData>`；
2. 构造函数里配置参数，把节点 id 和队列容量传给基类；
3. 实现 `onProcess()`：修改 `in`，用 `out.emit()` 输出；
4. 需要复位内部状态时重载 `onFlush()`。

```cpp
class BrightnessFilter : public mediafilter<VideoData>
{
public:
    explicit BrightnessFilter(int delta)
        : mediafilter<VideoData>("brightness"), m_delta(delta) {}

protected:
    int onProcess(frame_ptr in, output_sink& out) override
    {
        auto picture = in->getRawData();
        if (!picture) return out.emit(std::move(in));

        // 仅处理单平面灰度图，其它格式原样透传
        if (picture->format().ePixfmt != PIXFMT_E_R8)
            return out.emit(std::move(in));

        PictureRaw::PlaneInfo plane;
        if (!picture->planeInfo(0, plane)) return MF_ERR_INVALID_ARG;

        for (int y = 0; y < plane.height; ++y)
            for (int x = 0; x < plane.width; ++x)
                plane.data[y * plane.stride + x] =
                    static_cast<uint8_t>(std::clamp(plane.data[y * plane.stride + x] + m_delta, 0, 255));

        return out.emit(std::move(in));
    }

private:
    int m_delta;
};
```

## 数据模型

- `PictureRaw`：`PICTURE_FORMAT`（宽高/像素格式/stride）+ `MemBuf` + 时间戳，
  支持 I420/YV12/NV12 的逐平面访问（`planeCount()` / `planeInfo()` / `y()` / `u()` /
  `v()` / `uv()`），以及 RGB 系列的 `rgb()`；
- `PcmData`：`PCM_FORMAT`（声道/采样率/`E_PCMFMT`）+ `MemBuf`，支持按采样点数或
  按时长申请内存、追加数据、静音判断、时间戳；
- `PictureCodec` / `AudioCodec`：编码后的码流帧，带 FOURCC、帧类型、PTS/DTS，
  `AudioCodec` 额外保存 header（如 ADTS）；
- `VideoData = mediadata_tpl<PictureCodec, PictureRaw>`，
  `AudioData = mediadata_tpl<AudioCodec, PcmData>`：同时持有码流帧与原始帧，
  并可挂载 `FrameMetaData` 与自定义 extra data；
- `MemBuf`：带 payload 偏移/长度的内存块，支持自定义 `MemoryAllocator`；
  attach 进入的外部内存不会被释放。

## 与参考库（media_filter）的差异

| 项目 | 参考库 | mediafilter2 |
| --- | --- | --- |
| 节点是否带线程 | `BasicMediaFilter` 内部有 `ThreadTaskHandler` 工作线程 | 节点内部**没有任何线程**，只保留 push/process/pull |
| 节点抽象 | `IMediaFilter` + 多个纯虚接口 + pusher/puller/sink | `mediafilter<T>` 模板，子类只实现 `onProcess()` |
| 节点间连接 | `attachOutputFilter` / `IDataPusher` | 由 `mediafilter_chain` 显式搬运，或调用者自行 push |
| PCM 格式 | `AudioSampelTypeSize`（仅整数位宽） | `PCM_FORMAT`/`E_PCMFMT`，支持 planar/浮点等 |
| 图像平面 | 各格式单独访问函数 | 统一的 `planeInfo()` + 各平面便捷函数 |
| NV12 尺寸 | `GetPictureSize` 使用 `v_stride`（为 0），尺寸偏小 | 使用 UV plane 的正确尺寸 |
| 纹理/Overlay | 支持 OpenGL TextureHolder / overlay / alpha mask | 暂未实现（可后续按需扩展） |
| 测试 | gtest + 子模块 | 内置极简测试框架，无第三方依赖 |

## 后续可扩展方向

- 节点：缩放、裁剪、旋转、OSD、像素格式转换、AAC/H264 编解码、重采样、混音、
  音量检测、限幅、音画同步……
- Graph：环形/反馈图（带延迟节点）、按节点配置队列与线程、运行时增删节点、
  拖拽式图编辑器导出的 JSON、端口级音视频同步……
- 基础设施：帧池/内存池、异步节点适配器（用线程包住节点，而不是节点自带线程）、
  时间轴调度、统计上报、零拷贝 DMA-BUF/GPU 纹理通道。
