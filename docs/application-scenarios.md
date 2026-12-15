# 应用场景清单（Living Document）

> 目的：把业务场景与基础架构能力分开管理。先确认 **RuntimePolicy / Clock /
> Queue / EOS / Source API** 能否表达场景，再实现 `file.decode`、`rtmp.sink`
> 等具体 filter 做业务验证。
>
> 本文会持续补充；新增场景请使用文末模板，并使用新的 `AS-XX` 编号。
>
> 相关文档：
> - [architecture-review.md](architecture-review.md)
> - [execution-model.md](execution-model.md)
> - [runtime-policy.md](runtime-policy.md)
> - [lockfree-architecture.md](lockfree-architecture.md)
> - [buffer-design.md](buffer-design.md)
> - [display-capture.md](display-capture.md)
> - [mp4-demux.md](mp4-demux.md)
> - [media-format-support.md](media-format-support.md)（Demuxer/Muxer 格式支持矩阵）

## 1. 状态说明

| 标记 | 含义 |
| --- | --- |
| `Supported` | 当前代码可端到端完成验证 |
| `Partial` | 基础机制已有，但缺关键 filter/能力，不能算业务完成 |
| `Gap` | 当前架构/实现缺失 |
| `Draft` | 场景尚未细化，待补充 |

## 2. 场景总览

| ID | 场景 | 模式 | 当前状态 | 主要缺口 |
| --- | --- | --- | --- | --- |
| AS-01 | 极速转码 | `throughput` | Partial | file decode、muxer（demux 已提供独立模块） |
| AS-02 | 实时直播（采集源） | `realtime` | Partial | RTMP sink、音频、A/V sync |
| AS-03 | 文件当直播源推 RTMP | `realtime` | Partial | file source、RTMP sink、startup/网络背压 |
| AS-04 | 倍速播放 | `playback` | Partial | PTS 缩放、音频重采样、seek/pause |
| AS-05 | 采集 + 编码 + 本地预览 | `realtime` | Supported | 生产级 GPU 显示（当前 D2H 验证节点） |
| AS-06 | 多路/多分支并发（待补充） | 任意 | Partial | 边级队列、多路 mux/混流 |
| AS-07 | MP4/MOV/AVI demux / 裸流拆分 | `throughput` | Supported | Graph 多端口源接入、更多编码 |

---

## 3. AS-01 极速转码

**目标**：文件转码尽快完成，不按墙钟等待，输出完整、PTS/时长正确。

**拓扑**：

```
file.demux/decode -> [convert] -> video.encode -> mux/file
```

**要求**：

- 源忽略 fps，读到就处理；
- 深队列、block 背压、零丢帧；
- batch 16–32；
- 保留输入 PTS / duration；
- 文件 EOS 后 drain，muxer finalize；
- 不开启全局 `SCHED_FIFO`（避免抢占整体吞吐）。

**目标配置**：

```json
{
  "executor": { "profile": "per-stage" },
  "runtime": {
    "mode": "throughput",
    "batch": 16,
    "queue": { "capacity": 16, "policy": "block" }
  }
}
```

**当前能力**：

- `throughput`、可配置 batch、block 队列、EOS/drain：已实现；
- NVENC H.264：已实现；
- 文件 demux：已提供独立的 `MediaDemuxer` / `MediaSplitter`（MP4/MOV/AVI；
  H.264/H.265/AAC/MP3/MJPEG/MPEG-4/PCM 裸流提取，见 [mp4-demux.md](mp4-demux.md)），
  但尚未接入 Graph；
- 文件 decode：缺失；
- muxer：缺失（当前输出裸 Annex-B）。

**验证 filter（P1）**：

- `file.demux`（Graph 多端口源；独立 demux 模块已有）+ `video.decode`（FFmpeg 或 NVDEC）；
- `file.mux`（MP4/FLV）；
- 验收：60s 文件转码 < 实时，零丢帧，输出时长/PTS 正确。

---

## 4. AS-02 实时直播（采集源）

**目标**：屏幕/摄像头采集 → 编码 → 网络推流，低延迟、不因慢消费而积压。

**拓扑**：

```
screen/camera -> [encode] -> rtmp/srt/webrtc sink
       └──────-> local preview（可选）
```

**要求**：

- 墙钟源 deadline；
- 队列 1–2、batch 1；
- 慢消费 `drop-oldest`，不允许延迟随时间增长；
- 音频主时钟，视频按音频同步；
- 音频/采集线程可单独设置实时优先级；
- 网络断开/重连、EOS 不适用（持续流）。

**目标配置**：

```json
{
  "executor": {
    "profile": "per-stage",
    "sourceRealtime": true,
    "audioRealtime": true
  },
  "runtime": {
    "mode": "realtime",
    "latencyBudgetMs": 80,
    "batch": 1,
    "queue": { "capacity": 2, "policy": "drop-oldest" }
  }
}
```

**当前能力**：

- 屏幕采集 + NVENC + 本地预览（视频-only）：已实现并验证；
- `drop-oldest`、每角色优先级、EOS 状态：P0 已实现；
- RTMP/SRT/WebRTC sink：缺失；
- 音频设备 source/sink、A/V sync：缺失；
- sink 网络背压策略：缺失。

**验证 filter（P1）**：

- `rtmp.sink`（mux + 独立 I/O 线程 + 有界发送队列）；
- `audio.device` source/sink；
- `video.sync` / audio master clock；
- 验收：p99 < 预算，队列不增长，慢网络丢帧而非积压。

---

## 5. AS-03 文件当直播源（VOD-to-live）

**目标**：读本地文件，按直播速度（1× 墙钟）解码/编码并推 RTMP。
这与 AS-02 的区别是**源是文件**，但输出语义是直播。

**拓扑**：

```
file.decode source --PTS/clock pacing--> encode -> rtmp sink
```

**要求**：

- 解码不能跑在墙钟前面；
- 源按 PTS deadline 产出，不以 `sourceFps` 为准（VFR 文件）；
- 启动预缓冲（startupBufferMs），避免开头抖动；
- 网络慢时丢帧，保直播延迟；
- 文件结束 EOS，RTMP 正常收尾；
- 不允许无限 lookahead，解码队列有界。

**调度公式**：

```text
due(pts) = anchor + (pts - firstPts) / rate
rate = 1.0
```

**目标配置**：

```json
{
  "runtime": {
    "mode": "realtime",
    "rate": 1.0,
    "latencyBudgetMs": 500,
    "queue": { "capacity": 4, "policy": "drop-oldest" }
  }
}
```

**当前能力**：

- P0 的 Clock + 源 pacing + `drop-oldest` + EOS 机制可以表达该场景；
- 文件 source/decode：缺失；独立 MP4 demux 模块已可用，但尚未接入 Graph/实时 pacing；
- RTMP sink：缺失；
- startupBufferMs / sink 网络背压：尚未实现。

**验证 filter（P1）**：

- `file.decode`（demux + decode，PTS 输出，`sourceEnded()`）；
- `rtmp.sink`；
- 验收：60s 文件推流实际约 60s；网络慢时延迟不增长；EOS 后正常结束。

---

## 6. AS-04 倍速播放

**目标**：本地文件 0.5× / 1× / 2× 播放，音视频同步，音频可变调或不变调。

**拓扑**：

```
file.decode -> video.sync  -> display
            -> audio.resample/time-stretch -> audio.sink
```

**要求**：

- 媒体时钟 `rate`；
- PTS 缩放；
- 视频迟到丢帧/提前补帧；
- 音频重采样（变速变调）或 time-stretch（变速不变调）；
- 音频主时钟，视频跟随；
- 队列小，pause/seek/flush。

**当前能力**：

- P0 的 `playback.rate` 只改变**调度速度**；
- PTS 缩放、视频丢/补帧、音频重采样/time-stretch：缺失；
- 文件源、音频 sink：缺失；独立 MP4 demux 模块已可用，但尚未接入 Graph；
- pause/seek：缺失。

**验证 filter（P1/P2）**：

- `video.sync`（基于 PTS/clock）
- `audio.resample` / `audio.time_stretch`
- `audio.sink`
- 验收：0.5×/1×/2×，A/V 漂移 <20ms，输出时长按 rate 缩放。

---

## 7. AS-05 采集 + 编码 + 本地预览

**目标**：屏幕采集同时编码和本地显示，验证采集/编码/显示并行与零拷贝。

**拓扑**：

```
screen --fanout--> enc -> file/stream
       └---------> display
```

**当前状态：Supported（验证级）**

- XComposite 零拷贝采集 + NVENC + X11 预览；
- `per-stage` 下采集/编码/显示三线程并行；
- `video.display` 支持窗口尺寸、XShmPutImage、预览窗口采集排除；
- 全屏预览自采集已修复；
- 限制：`video.display` 是 D2H + XImage 验证节点，不是 GPU 渲染；无音频。

**验证**：

```bash
./build-rel/mediafilter2_screen_display_demo \
    examples/configs/screen_nvenc_display.json /tmp/out.h264 300
```

---

## 8. AS-06 多路/多分支并发（待补充）

**目标**：4 路 1080p30 独立处理，或多分支（编码/录制/预览）并行。

**当前能力**：

- Executor `per-stage`/`pool` 可并行分支；
- 零拷贝/帧池/ownerToken 支持设备帧扇出；
- 4K/多路基准、线性扩展：待补。

**缺口**：

- 边级队列（当前节点输入队列合并多上游）；
- 多路 mux/混流；
- 每路独立时钟/背压；
- 更完整的性能验收。

---

## 9. AS-07 MP4/MOV/AVI demux / 裸流拆分

**目标**：把 MP4、MOV、AVI 中的音视频轨道拆成多个裸流文件，不依赖第三方音视频库；
MP4 路径还能与 FFmpeg stream-copy 做 benchmark 对照。

**当前状态：Supported（独立模块 + CLI + 功能测试；benchmark 仅 MP4）**

- `MediaDemuxer` 按文件内容自动识别 MP4/MOV/AVI；`Mp4Demuxer` / `MovDemuxer`
  处理非分片 ISO BMFF（含 QuickTime audio v0/v1），`AviDemuxer` 处理 RIFF
  AVI/OpenDML（包括 `AVIX`、`rec` list、`idx1` 关键帧与无 idx1 回退）；
- `MediaSplitter` 输出 H.264/H.265 Annex-B、AAC ADTS、MP3、MJPEG、MPEG-4 Visual、
  WAV(PCM)；AVI H.264/H.265 的 Annex-B 直接透传，带 avcC/hvcC 时转换；
- CLI：`mediafilter2_demux`（旧 `mediafilter2_mp4_demux` 保留）；benchmark：
  `mediafilter2_mp4_demux_bench`（MP4 H.264+AAC）；
- 对 ISO BMFF box/sample table/chunk 与 AVI RIFF/chunk 范围做校验；支持覆盖策略、
  失败清理、WAV header 与实际 payload 一致性校验；
- MP4 与 FFmpeg 的对比：1080p60s 快于 FFmpeg，4K60s 接近但略慢；解码帧与 AAC
  字节一致性由 benchmark 校验。环境和完整结果见
  [benchmark 记录](benchmarks/2026-12-15-mp4-demux.md)；
- 限制：尚未接入 Graph（Graph 还缺多端口源）；fMP4、加密、QuickTime audio v2、
  AVI 的 WMV/WMA/AC-3/AV1/Opus 等见 [mp4-demux.md](mp4-demux.md)。

**验证**：

```bash
./build-rel/mediafilter2_demux tests/data/mov/h264_aac.mov --list
./build-rel/mediafilter2_demux tests/data/avi/h264_aac.avi /tmp/aviout --overwrite
./build-rel/mediafilter2_mp4_demux_bench /tmp/mp4bench/bench_1080p_60s.mp4 10
```

---

## 10. 架构能力矩阵

| 能力 | AS-01 | AS-02 | AS-03 | AS-04 | AS-05 |
| --- | --- | --- | --- | --- | --- |
| Executor profile | 有 | 有 | 有 | 有 | 有 |
| RuntimePolicy | 有 | 有 | 有 | 有 | 有 |
| 源 pacing（asap/realtime/rate） | 有 | 有 | 有 | 部分 | 有 |
| Queue block/drop | 有 | 有 | 有 | 有 | 有 |
| 可配置 batch | 有 | 有 | 有 | 有 | 有 |
| EOS/drain | 有 | N/A | 有 | 需要 | N/A |
| File demux（独立模块） | 有 | N/A | 有 | 有 | N/A |
| File decode source | 缺 | 缺 | 缺 | 缺 | N/A |
| Decoder | 缺 | 缺 | 缺 | 缺 | N/A |
| Encoder | 有 | 有 | 有 | N/A | 有 |
| Muxer/RTMP sink | 缺 | 缺 | 缺 | N/A | 缺 |
| Audio device/sink | N/A | 缺 | 缺 | 缺 | N/A |
| Audio master/A-V sync | N/A | 缺 | 缺 | 缺 | N/A |
| PTS rate / video sync | N/A | N/A | N/A | 缺 | N/A |
| Audio resample/time-stretch | N/A | N/A | N/A | 缺 | N/A |
| 网络背压 | N/A | 缺 | 缺 | N/A | N/A |
| 零拷贝/帧池 | 有 | 有 | 有 | 有 | 有 |
| 无锁 RingBuffer（Phase 1/2） | 部分 | 部分 | 部分 | 部分 | 已用于 screen 链 |
| LatestSlot（drop-oldest） | 设计 | 已接运行时 | 已接运行时 | 设计 | 已接运行时 |
| MPMC fan-in | 原语保留 | Graph 用 per-edge SPSC merge | 原语保留 | Graph 用 per-edge SPSC merge | 原语保留 |
| 节点级 queue 覆盖 | 部分 | 有 | 有 | 有 | 有 |
| processFrame 直连 | 有 | 有 | 有 | 有 | 有 |
| Graph-owned EdgeQueue（第一版） | 部分 | 部分 | 部分 | 部分 | 部分 |
| Graph-owned source/EOS | 设计 | 有 | 有 | 设计 | 有 |
| Graph-owned per-stage | 设计 | 设计 | 设计 | 设计 | 有（性能持平） |
| Graph-owned 边级策略 | 设计 | 有 | 有 | 设计 | 有 |
| Graph-owned audio | 设计 | 有 | 有 | 设计 | 有 |
| 边级统计 | 设计 | 有（含 external） | 有（含 external） | 设计 | 有（含 external） |
| 每角色 CPU/RT | 有 | 有 | 有 | 有 | 有 |
| GPU 预览 | N/A | 缺 | N/A | 缺 | 部分（D2H） |

> `有` 指机制已落地；`缺` 指尚未实现；`部分` 指只完成调度/验证级。
> AS-07 的 MP4/MOV/AVI demux/拆流能力单独以“独立模块”验证；它没有进入上表的 Graph
> 拓扑，因此 `File demux（独立模块）` 一列为“有”，而 `file.demux` Graph filter
> 仍然没有。

## 11. 架构满足度结论

- **AS-05**：已满足（验证级）。
- **AS-07**：已满足（独立模块 + CLI + benchmark；不含 Graph 接入）。
- **AS-02**：视频-only 部分满足；完整直播需要 RTMP + 音频 + A/V sync。
- **AS-01 / AS-03 / AS-04**：P0 调度基础已就绪，但缺文件解码/文件源/muxer/音频/rate 处理，端到端不满足。
- **AS-06**：执行结构可扩展，边队列/多路 mux/验收待补。

基础架构仍有缺口，但已开始用独立业务模块验证（AS-07）。下一步优先级：

1. FILE decode source（独立 MP4 demux 已有，需接入 Graph 多端口源）；
2. muxer / RTMP sink + 网络背压；
3. audio device source/sink、audio master clock、resample/time-stretch；
4. PTS rate、video sync、pause/seek/EOS frame；
5. 边级队列与延迟预算。

## 12. 特定 filter 的验证顺序

建议按以下顺序实现/验证，避免在架构未定时返工：

1. **AS-05**（已可用）：采集/编码/显示，验证零拷贝与并行。
2. **AS-07**（已可用）：MP4/MOV/AVI demux/裸流拆分，验证零第三方容器解析与 I/O；下一步补 Graph 多端口接入与更多 AVI 编码的 benchmark。
3. **AS-01**：file.demux（接入 Graph）+ video.decode + encode + file.mux，验证 throughput/EOS/零丢帧。
4. **AS-03**：file.decode source 的 realtime pacing + rtmp.sink，验证 VOD-to-live。
5. **AS-02**：screen → rtmp，再补音频/A-V sync。
6. **AS-04**：video.sync + audio.resample + audio.sink，验证倍速与同步。

每个场景的 filter 只负责 I/O/编解码/同步/协议，不应把场景逻辑写入 core。

## 13. 新增场景模板

````markdown
## AS-XX 场景名称（Draft）

**目标**：

**拓扑**：
```text
...
```

**输入 / 输出**：

**实时性 / 延迟预算**：

**丢帧 / 背压策略**：

**音频 / A-V 同步**：

**依赖的架构能力**：

**目标配置**：

```json
...
```

**验证 filter / demo**：

**验收标准**：

**当前状态**：Draft / Partial / Supported / Gap
````

## 14. 变更记录

- 2026-12-14：建立场景清单；录入 AS-01～AS-06；标注 P0 后的架构满足度。
- 2026-12-15：新增 AS-07（MP4 demux / 裸流拆分，独立模块 + CLI + benchmark）；
  随后扩展 MOV/AVI demuxer、MP3/MJPEG/MPEG-4/PCM 拆流与对应测试；同步更新
  AS-01/03/04 的 demux 状态与能力矩阵。
