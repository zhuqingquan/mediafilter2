# 媒体格式支持矩阵（Demuxer / Muxer）

> 记录时间：2026-12-16。对应实现：`include/mediafilter2/demux/` 与 `src/` 下的
> `*_demuxer.cpp`、`media_demuxer.cpp`、`media_splitter.cpp`。实现细节见
> [mp4-demux.md](mp4-demux.md)。
>
> 口径：**支持** = 当前代码能解析/写出；**有限支持** = 有明确前提或限制；
> **不支持** = 当前没有实现。本文与代码/测试冲突时，以代码/测试为准。

## 1. 结论速览

| 方向 | 当前支持 | 当前不支持 |
| --- | --- | --- |
| **Demuxer（读容器）** | MP4（非分片）、MOV（非分片）、AVI（RIFF `AVI ` / OpenDML `AVIX`） | fMP4、FLV、MPEG-TS/PS、MKV/WebM、Ogg、ASF、WAV/AIFF 输入、裸 H.264/H.265、裸 AAC ADTS、裸 MP3 等 |
| **Demuxer（编码）** | H.264、H.265/HEVC、AAC、MP3、MPEG-4 Visual、MJPEG、PCM（按容器不同，见第 3 节） | 见第 3 节按容器列出的不支持编码 |
| **Muxer（写封装容器）** | **没有通用的 MP4/MOV/AVI muxer**；拆流层内部只有 **WAV(PCM)**、**ADTS(AAC)** 两种封装写出 | MP4、MOV、AVI、FLV、MPEG-TS/PS、MKV/WebM、Ogg 等封装 |
| **裸流写出** | H.264/H.265 Annex-B、AAC ADTS、MP3、MJPEG、MPEG-4 Visual、PCM WAV | 不能写回 MP4/MOV/AVI；不能把音视频重新合成一个文件 |

**最重要的一点**：当前仓库没有 `Mp4Muxer` / `MovMuxer` / `AviMuxer`，也没有通用的
`MediaMuxer` API。`MediaSplitter` 的职责是“解容器 + 写裸流”，其中的
H.264/H.265 Annex-B、AAC ADTS、WAV(PCM) 写出会被本文归类为“有限封装写出”，
但它们不是完整的容器 muxer，不能替代 MP4/MOV/AVI 封装。

## 2. 状态定义

| 状态 | 含义 |
| --- | --- |
| 支持 | 当前代码有实现，已有测试或明确的本地验证 |
| 有限支持 | 仅特定结构/参数/路径可用，限制见备注 |
| 不支持 | 当前没有实现；会返回错误或不进入可拆流状态 |

## 3. Demuxer：容器支持

| 容器 | 状态 | 说明 |
| --- | --- | --- |
| MP4（ISO BMFF，非分片） | 支持 | `moov/trak/stbl` sample table；`stsz/stts/ctts/stsc/stco/co64/stss`；可读取与音频/视频轨道 |
| MOV（QuickTime，非分片 ISO BMFF） | 支持 | 与 MP4 共享解析器；额外支持 QuickTime audio sample entry v0/v1、`wave`/`esds`；`MovDemuxer` 是 `Mp4Demuxer` 别名 |
| AVI（RIFF `AVI ` + OpenDML `AVIX`） | 支持 | 支持 `hdrl/avih/strl/strh/strf`、`movi`、`LIST rec `、`idx1`；不依赖 idx1 也能扫描 sample |
| ISO BMFF 结构的 `.m4a` / `.m4v` 等变体 | 有限支持 | 按内容解析；只要内部结构/编码在上述范围内即可打开；`.m4v` 若实际是裸 MPEG-4 Visual 而不是 ISO BMFF，则不在支持范围 |
| WAV / AIFF / FLAC / 原生 MP3 / 原生 ADTS / 原生 H.264/H.265 裸流 | 不支持 | 没有对应 demuxer；这些是输出方向或完全不支持 |
| FLV、MPEG-TS、MPEG-PS、MKV/WebM、Ogg、ASF/WMV | 不支持 | 没有容器解析器 |
| 分片 MP4（`moof`/`mvex`） | 不支持 | 明确返回错误 |
| 加密 MP4/MOV（`encv`/`enca`） | 不支持 | 没有 DRM/解密处理 |
| 压缩 movie（`cmov` 等） | 不支持 | 只解析未压缩的普通 `moov` |
| 外部数据引用/外部媒体文件 | 不支持 | sample/chunk 数据必须位于当前文件内 |

补充：

- `MediaDemuxer::open()` 通过文件内容识别容器：RIFF + `AVI ` → AVI，其余按 ISO BMFF
  解析；`.mov`/`.qt` 扩展名与 `ftyp` major brand 用于区分图示的 MP4/MOV 标签。
- MP4/MOV 的 `ftyp` 不是必需条件（但结构必须满足 ISO BMFF 的 `moov/trak/stbl`）。
- 只输出视频/音频轨道；字幕、元数据、hint track 被忽略。多音视频轨道会按
  `trackId` 各自输出。

## 4. Demuxer：编码支持

“编码支持”指**解析压缩码流并重新写出裸流**；本模块不做解码、转码或帧级校验。
视频按码流原样传递；能否解码取决于下游解码器。

| 编码 | MP4 | MOV | AVI | 备注 |
| --- | --- | --- | --- | --- |
| H.264 / AVC | 支持 | 支持 | 支持 | MP4/MOV：`avc1/avc3` + `avcC`；AVI：H.264 Annex-B，或 `strf` extra 中的 `avcC` + 长度前缀 sample |
| H.265 / HEVC | 支持 | 支持 | 支持 | MP4/MOV：`hvc1/hev1` + `hvcC`；AVI：HEVC Annex-B，或 `hvcC` + 长度前缀 sample |
| MPEG-4 Visual | 不支持 | 不支持 | 支持 | AVI FourCC `FMP4`/`XVID`/`DIVX`/`DX50`/`MP4V`/`M4S2` 等 → raw `.m4v` |
| MJPEG | 不支持 | 不支持 | 支持 | AVI FourCC `MJPG`/`JPEG` → raw `.mjpeg` |
| AAC | 支持 | 支持 | 有限支持 | MP4/MOV：`mp4a` + `esds`/ASC；AVI：`WAVE_FORMAT_AAC` 0x00FF + ASC，要求 raw AAC access unit/音频 chunk |
| MP3 | 支持 | 有限支持 | 支持 | MP4/MOV：`mp4a` + `esds` OTI 0x69/0x6B 的码流；**QuickTime 常见的 `.mp3` sample entry 不支持**；AVI：`WAVE_FORMAT_MP3` 0x0055 |
| PCM | 不支持 | 不支持 | 有限支持 | 仅 `WAVE_FORMAT_PCM`（格式 tag 1），8/16/24/32-bit；输出 WAV |
| AC-3 / E-AC-3 / DTS | 不支持 | 不支持 | 不支持 | AVI 中这些 WAVE 格式会标记为不可拆流 |
| Opus / FLAC / ALAC | 不支持 | 不支持 | 不支持 | 容器样本入口/WAVE 格式未实现 |
| AV1 / VP9 / ProRes / VC-1 / WMV | 不支持 | 不支持 | 不支持 | 没有对应码流解析或写入路径 |
| 未压缩 RGB / 原始视频 | 不支持 | 不支持 | 不支持 | AVI 中 `BI_RGB` 等不拆流 |

限制：

- MP4/MOV 的 AAC 只接受 ADTS 可表达的 object type 1–4（Main/LC/SSR/LTP）；
  HE-AAC（AOT 5/29）、channelConfiguration 0 等不支持。
- AVI 的 H.264/H.265 若既不是 Annex-B，也没有可解析的 `avcC`/`hvcC`
  extra，则 track 标记为不可拆流。
- AVI 的 AAC 假设每个 audio chunk 是一个 raw access unit；AVI 里直接存 ADTS
  的情况不支持。
- MP4/MOV 一个 track 有多个 sample description、`stz2` 紧凑 sample size、
  audio sample entry v2 时不支持拆流。
- MOV 的 ProRes、PCM（`sowt`/`twos` 等）和其他 QuickTime 专用编码不拆流。
- 所有“支持”的编码都只做压缩码流透传/重新封装，B 帧并不改变可解码性；
  AVI 不恢复 B 帧显示顺序（`pts == dts`，按 `movi` 文件顺序输出）。
- MP4/MOV 的 edit list 不应用；`dts/pts` 是媒体时间轴上的原始 tick。
- 解出的轨道中，只有 `DemuxFraming::NalLengthPrefixed` / `AnnexB` /
  `Raw` / `Adts` 这几类输入封装；splitter 根据它们决定转换路径。

## 5. Muxer / 封装写出

### 5.1 容器 muxer 支持

| 输出容器 | 状态 | 说明 |
| --- | --- | --- |
| MP4 | 不支持 | 没有 `Mp4Muxer`；不能生成 `ftyp`/`moov`/`mdat`、sample table、faststart |
| MOV | 不支持 | 同上；没有 QuickTime muxer |
| AVI | 不支持 | 没有 RIFF/OpenDML muxer |
| WAV（PCM） | 有限支持 | 由 `MediaSplitter` 内部写出；仅 PCM 格式 1、8/16/24/32-bit、标准 RIFF、数据区 < 4 GiB |
| AAC ADTS | 有限支持 | 由 `MediaSplitter` 内部写出；raw AAC access unit → 7 字节无 CRC ADTS 头 |
| FLV / MPEG-TS / MPEG-PS / MKV / WebM / Ogg | 不支持 | 没有对应 muxer |

### 5.2 拆流层实际可写出的文件

| 输出 | 输入前提 | 状态 | 限制 |
| --- | --- | --- | --- |
| `.h264` H.264 Annex-B | MP4/MOV 的 `avcC` 长度前缀 sample，或 AVI 的 Annex-B sample | 有限支持 | 统一 4 字节起始码；MP4/MOV 转换路径在首个 sample 和每个关键帧前写参数集；不重新编码、不插入 AUD |
| `.h265` H.265 Annex-B | MP4/MOV 的 `hvcC` 长度前缀 sample，或 AVI 的 Annex-B sample | 有限支持 | 同上 |
| `.aac` AAC ADTS | 有 ASC 的 raw AAC access unit | 有限支持 | 7 字节无 CRC 头；每帧一个 raw data block；object type 1–4、频率索引 0–12、channel config 1–7；不支持 HE-AAC/ADIF/LOAS |
| `.mp3` raw MP3 | AVI MP3，或 MP4 `mp4a`+esds 的 MP3 码流 | 有限支持 | 只写 MP3 frame 字节，不含 ID3 tag；不做 ID3v2/ID3v1 封装 |
| `.mjpeg` raw MJPEG | AVI MJPEG | 有限支持 | 逐个 JPEG frame 拼接；不写 AVI/JPEG 容器头 |
| `.m4v` raw MPEG-4 Visual | AVI MPEG-4 Visual | 有限支持 | 逐个 VOP/码流 chunk 原样拼接；不生成 MP4 容器 |
| `.wav` PCM | AVI `WAVE_FORMAT_PCM` | 有限支持 | 44 字节标准 RIFF/WAVE header；仅 PCM 格式 1；支持 8/16/24/32-bit；数据区 < 4 GiB；不支持 IEEE float、WAVE_FORMAT_EXTENSIBLE、RF64 |
| MP4/MOV/AVI 单文件输出 | 任意音视频轨道 | 不支持 | 不能把拆出的轨道重新封装成容器文件 |

`MediaSplitter` 没有“流式输出到网络/管道”的 API；当前只输出本地文件。
AAC/H.264/H.265 的封装写出由拆流层完成，没有独立的 muxer 类。

## 6. 功能层面限制（不属于具体编码，但影响格式可用性）

- 不提供解码/编码；AVC/HEVC/AAC 等只做容器到裸流的转换。
- 不支持随机 seek；只提供 `rewind()`。
- 不支持 MP4/MOV 的 edit list、外部 media reference、分片；
  不支持 AVI 的 `indx`/`ix##` 索引优化（仍可扫描 `movi` 读取）。
- MP4/MOV 的 `encv`/`enca`、`cmov`、多 sample description、`stz2` 不支持；
  MOV audio v2、ProRes、PCM 等不支持。
- AVI 的 WMV/WMA、AC-3、Opus、AV1、raw RGB 等不支持。
- AVI B 帧不重建显示时间；压缩音频时长按码流特征或平均码率估算。
- 尚未接入 Graph（Graph 目前没有多输出端口 demux 源）；
  已有 `video.decode`/`muxer` 场景仍属于后续工作。
- 依赖 POSIX `mmap`；demux 期间输入文件不能被其他进程截断/覆盖。
- demuxer/splitter 实例不是线程安全的，不同实例可并发。

## 7. 当前测试覆盖（与支持矩阵对应）

- `tests/test_mp4_demux.cpp`（11 个用例）：MP4 H.264/AAC、HEVC/AAC、多音轨、
  不支持轨道、损坏/截断 box、`stsz`/`stco` 越界、拆流输出、失败清理；
- `tests/test_mov_avi_demux.cpp`（10 个用例）：MOV H.264/AAC 与 HEVC/AAC
  （audio v1）、AVI H.264+AAC、AVI avcC 长度前缀转换、MPEG-4+MP3、MJPEG+PCM
  WAV、OpenDML 无 idx1 回退、格式自动识别、坏输入；
- 系统有 FFmpeg 时，可选测试会对拆出的 `.h264/.h265/.aac/.mp3/.mjpeg/.m4v/.wav`
  做解码验证；否则 skip。

测试 fixture 与重新生成命令：

- `tests/data/mp4/README.md`
- `tests/data/mov/README.md`
- `tests/data/avi/README.md`（含 `h264_aac_avcc.avi` 的生成脚本）

## 8. 变更约定

新增/移除容器或编码时，至少同步更新：

1. 本文件的容器/编码/Muxer 表格；
2. [mp4-demux.md](mp4-demux.md) 的实现细节与限制；
3. `README.md` / `AGENT.md` 中的能力摘要与测试数量；
4. 对应 fixture、测试和（如适用）benchmark。

如果新增了真正的容器 muxer（例如 `Mp4Muxer`），需要在本文件中把对应行从
“不支持”改为实际状态，并明确是否支持 muxed A/V、faststart、分片、edit list、
时间戳和随机访问。
