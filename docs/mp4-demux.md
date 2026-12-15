# MP4 / MOV / AVI demux 与裸流拆分

> 当前实现：`include/mediafilter2/demux/` + `src/mp4_demuxer.cpp`、`src/avi_demuxer.cpp`、
> `src/media_demuxer.cpp`、`src/media_splitter.cpp`。不链接 FFmpeg、GPAC、Bento4 等
> 第三方容器/编解码库；FFmpeg 只在测试/benchmark 中作为外部对照使用。
>
> 历史文件名 `docs/mp4-demux.md` 保留；内容已覆盖 MOV 与 AVI。
>
> 按容器 × 编码 × Muxer 整理的支持/不支持速查表见
> [media-format-support.md](media-format-support.md)。

## 1. 范围

三个容器入口：

| 入口 | 范围 | 路径 |
| --- | --- | --- |
| `MediaDemuxer` | 自动识别 MP4 / MOV / AVI | ISO BMFF 或 RIFF 扫描，`format()` 返回容器类型 |
| `Mp4Demuxer` | 非分片 MP4/MOV（ISO BMFF） | `moov/trak/stbl` sample table |
| `MovDemuxer` | QuickTime MOV | `Mp4Demuxer` 的别名（共享 ISO BMFF parser） |
| `AviDemuxer` | AVI（RIFF `AVI ` / OpenDML `AVIX`） | `hdrl/strl` + `movi` chunk 扫描 |

`MediaSplitter` 在以上 demuxer 之上把音视频轨道写成裸流：

| 容器 | 视频 | 音频 |
| --- | --- | --- |
| MP4/MOV | H.264（`avc1/avc3` + `avcC`）→ Annex-B `.h264`；H.265（`hvc1/hev1` + `hvcC`）→ Annex-B `.h265` | AAC（`mp4a` + `esds`）→ ADTS `.aac`；`mp4a`/`esds` 中的 MP3 → raw `.mp3`（QuickTime `.mp3` sample entry 不支持） |
| AVI | H.264（Annex-B 或 avcC 长度前缀）→ `.h264`；H.265（Annex-B 或 hvcC）→ `.h265`；MPEG-4 Visual → `.m4v`；MJPEG → `.mjpeg` | AAC（raw access unit + ASC）→ ADTS `.aac`；MP3 → `.mp3`；PCM（WAVE_FORMAT_PCM）→ WAV `.wav` |

该模块**不是 Graph filter**：`mediafilter_graph` 的一条边只有一种媒体类型，而
demux 天然是多输出端口（视频 + 音频），当前 Graph 还没有多 src pad 的支持。
因此 demux/拆流目前是独立模块，用 CLI 和测试验证；接入 Graph 需要先补多端口源
节点/外部多端口驱动，而不是复制两个 source 各读一次文件。

packet 顺序：

- **MP4/MOV**：按 DTS 交织排序（同 DTS 保持 trak 顺序）；
- **AVI**：保持 `movi` 中的文件顺序（同一轨道内 DTS 单调）。AVI 没有 MP4 那样的
  PTS/ctts/edit list 信息，因此 `pts == dts`；B 帧的显示重排不在 demux 层恢复。

## 2. 数据路径

```text
MP4/MOV:
  输入文件 ── mmap(PROT_READ, MAP_PRIVATE)
      ├─ 顶层 box 扫描（moov/moof/mdat）
      ├─ moov → trak → mdia/minf/stbl
      │    ├─ 轨道元数据：tkhd/mdhd/hdlr/stsd（含 QuickTime audio v0/v1）
      │    ├─ sample table：stsz/stts/ctts/stsc/stco/co64/stss
      │    └─ codec config：avcC/hvcC/esds + ASC
      └─ readNextPacket()：按 DTS 选最前的轨道，sample 零拷贝指向 mmap

AVI:
  输入文件 ── mmap(PROT_READ, MAP_PRIVATE)
      ├─ 顶层 RIFF：RIFF 'AVI ' 与追加的 RIFF 'AVIX'
      ├─ hdrl → avih + LIST strl（strh/strf，按 stream 顺序）
      ├─ LIST movi：扫描 chunk 头（递归 LIST rec ），记录 sample 偏移/大小
      │    └─ 空 chunk 跳过；idx1 存在时用 AVIIF_KEYFRAME 标记关键帧
      └─ readNextPacket()：按 movi 文件顺序输出 packet，sample 零拷贝指向 mmap
```

- 所有解析在 `open()` 时完成；`readNextPacket()` 不复制 sample；
- `data` 指针在 `close()`/析构前有效；没有随机 seek，只有 `rewind()`；
- 没有内部线程，调用者决定何时读取/写入；
- AVI 的 `movi` 扫描只读取 chunk 头，不预读全部音视频 payload。

## 3. C++ API

通用入口：

```cpp
#include "mediafilter2/demux/media_demuxer.h"
#include "mediafilter2/demux/media_splitter.h"

using namespace zMedia;

MediaDemuxer demuxer;
std::string error;
if (!demuxer.open("input.mov", &error))
    return 1;

for (const DemuxTrackInfo& track : demuxer.tracks())
{
    // track.trackId / kind / fourcc / sampleCount / timescale / framing / ...
    // track.extractable 表示 MediaSplitter 能否把它变成裸流
    // track.framing: NalLengthPrefixed / AnnexB / Raw / Adts
}

DemuxPacket packet;
while (demuxer.readNextPacket(packet, &error) == DemuxReadStatus::Ok)
{
    // packet.data 指向只读 mmap，packet.size 是本 sample 字节数
    // packet.dts/pts 单位为该轨道 timescale
}
```

`MediaDemuxer::format()` 返回 `Mp4`、`Mov` 或 `Avi`。已知容器时也可以直接用
`Mp4Demuxer` / `MovDemuxer` / `AviDemuxer`；`MovDemuxer` 与 `Mp4Demuxer` 共享实现
（MOV 使用 ISO BMFF 结构，主要差异是 QuickTime audio sample entry v1 等）。

拆流：

```cpp
MediaSplitOptions options;
options.overwrite = false;
options.extractVideo = true;
options.extractAudio = true;

MediaSplitResult result;
if (!MediaSplitter::split("input.avi", "out_dir", options, result, &error))
{
    // error 给出第一条失败原因；result.tracks 里也有逐轨结果
    return 1;
}
for (const MediaSplitTrackResult& track : result.tracks)
{
    // track.outputPath / sampleCount / writtenSamples / bytesWritten / error
}
```

- `outputDir` 必须已经存在；`MediaSplitter` 不创建目录（CLI 会创建）；
- 默认选中所有存在的视频/音频轨道；只要选中的轨道里有不支持的编码，整个调用
  在创建输出文件前失败，避免把已有输出截断；
- 文件名规则：`<input-stem>.track<trackId>.<ext>`，例如 `sample.avi` 的
  track 1/2 会得到 `sample.track1.h264`、`sample.track2.aac`；
- 写入过程中任何失败都会关闭并删除本次写入的输出文件（`overwrite=true` 时也包括
  已被覆盖的旧文件）；`overwrite=false` 时已有文件不会被覆盖，也不会被删除；
- `MediaSplitter` 输出结束后会校验实际写入的 payload 字节数与 demuxer 的
  `totalPayloadBytes` 一致（WAV header 依赖该值）；
- demuxer/splitter 实例不是线程安全的；不同实例可以并发；
- 兼容别名：`Mp4Demuxer`、`Mp4Splitter`、`Mp4SplitOptions`、`Mp4SplitResult`、
  `mp4SplitOutputFileName`、`mp4CodecName`、`mp4CodecExtension` 仍可用；新代码建议
  使用 `Media*` / `Demux*` 名称。

公共辅助函数：`demuxCodecName()`、`demuxCodecExtension()`、
`demuxSplitOutputFileName()`。

## 4. 命令行

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel

# 自动识别 MP4/MOV/AVI，列出轨道与可拆流能力
./build-rel/mediafilter2_demux input.mov --list

# 拆成 input.track1.h264、input.track2.aac ...
./build-rel/mediafilter2_demux input.avi out_dir

# 只拆音频、覆盖已有输出
./build-rel/mediafilter2_demux input.avi out_dir --no-video --overwrite
```

旧命令 `mediafilter2_mp4_demux` 仍被构建（同一源码），也会自动识别三种容器。

## 5. 支持细节

### 5.1 ISO BMFF（MP4/MOV）

- `avcC` 解析 `lengthSizeMinusOne`、SPS/PPS；`hvcC` 解析 VPS/SPS/PPS；
  MP4/MOV sample 中的 NAL 长度前缀按 1/2/4 字节读取（3 字节按规范非法，拒绝）；
- 输出统一使用 4 字节起始码；在第一个 sample 与每个关键帧前写参数集；
- QuickTime audio sample entry：
  - version 0：child atom 从 payload+28 开始；
  - version 1：追加 16 字节，child atom 从 payload+44 开始（`wave`/`esds`）；
  - version 2：当前不支持；
- `mp4a` 的 `esds` 支持直接位于 sample entry 或位于 `wave` 内；支持 OTI 0x40/0x66/0x67/0x68 的 AAC；
- MP4/MOV 的 `mp4a`/`esds`（OTI 0x69/0x6B）按 raw MP3 frames 输出；QuickTime 常见的 `.mp3` sample entry 不支持；
- `stsd` 多个 sample description、加密轨道、`stz2` 等仍不支持；
- 分片 MP4（`moof`/`mvex`）明确拒绝。

### 5.2 AVI（RIFF / OpenDML）

- 容器：标准 `RIFF 'AVI '` 与追加的 `RIFF 'AVIX'`；扫描所有 `LIST movi` 与
  内部的 `LIST rec `，不依赖 idx1 才能找到 sample；
- 头部：`hdrl` 中的 `avih`、`LIST strl` 中的 `strh`/`strf`；`strl` 顺序就是
  AVI stream index（0-based），公开的 `trackId = stream index + 1`；
- 数据 chunk：ID 前两个 ASCII 字符表示 stream index（hex），后缀
  `dc`/`db` 为视频数据，`wb` 为音频数据；其它 chunk（`JUNK`、`rec ` 本身、
  调色板等）跳过；空 data chunk 跳过；
- 关键帧：
  - 有 `idx1` 时使用 `AVIIF_KEYFRAME`（0x10）；
  - 没有 idx1（或 idx1 未覆盖）时，视频按码流特征最佳努力识别：
    H.264 NAL type 5、H.265 IRAP（16..23）、MPEG-4 Visual I-VOP；
  - MJPEG 与音频 packet 按同步 packet 处理；
- 视频编码：
  - H.264/H.265：首个非空视频 sample 若是 Annex-B 则直接透传；否则读取
    `strf` extra 中的 `avcC`/`hvcC`（或裸 record）并使用长度前缀转换路径；
  - MPEG-4 Part 2（`FMP4`/`XVID`/`DIVX`/`DX50`/`MP4V` 等）原样输出 `.m4v`；
  - MJPEG（`MJPG`/`JPEG`）原样输出 `.mjpeg`；
- 音频编码：
  - AAC：`WAVE_FORMAT_AAC`（0x00FF），从 `strf` extra 的 AudioSpecificConfig
    解析；每个 AVI audio chunk 视为一个 raw AAC access unit，写 ADTS；
  - MP3：`WAVE_FORMAT_MPEGLAYER3`（0x0055），raw frames 直接拼接为 `.mp3`；
  - PCM：`WAVE_FORMAT_PCM`（0x0001），8/16/24/32-bit；输出带 44 字节 WAV header
    的 `.wav`；
- 时间戳与时长：
  - 视频 `timescale = strh.rate`，每帧 `duration = strh.scale`；
  - 音频 `timescale = sampleRate`；
  - AVI 压缩音频（尤其 VBR）的 per-packet/轨道时长按码流/平均码率估算；
    裸流输出不依赖时间戳；
  - WAV 目前只支持标准 RIFF（数据区 < 4 GiB）；
  - AVI 的 idx 结构（`indx`/`ix##`）不用于解析；所有 sample 通过 `movi` 扫描发现，
    因此 OpenDML 文件可读但打开时会遍历 chunk 头。

本地对比中，AVI H.264/AAC 的输出与 FFmpeg stream-copy 逐字节一致（测试中通过
raw 拼接校验和可选解码校验覆盖）；MP4/MOV 的 Annex-B 起始码策略与 FFmpeg 不同
（见 benchmark 记录），解码内容一致。

### 5.3 容器校验

`open()` 及 sample table/chunk 解析会检查：

MP4/MOV：

- 所有 box 的大小、`size==0/1` 扩展、64-bit `co64` 偏移；
- `stsd/stts/ctts/stsc/stsz/stco/co64/stss` 的表项数与声明数量；
- `stts` 总 sample 数、`stsc` 映射的 sample 数都必须等于 `stsz.sample_count`；
- 每个 chunk 的文件范围、`stss` sample 号、`stsz` sample 数上限；
- `mvex` / `moof` 分片标记明确拒绝。

AVI：

- RIFF/AVI signature、所有 RIFF/LIST/data chunk 的边界与 padding；
- 缺少 `hdrl`、`strl`、`strh`、`strf`、`movi` 均拒绝；
- data chunk stream index 必须存在且类型匹配，payload 必须落在文件内；
- 单次打开最多扫描 50,000,000 个 sample，防止损坏/恶意文件导致无界内存；
- 截断文件、错误 RIFF 大小等返回带偏移/上下文的错误。

## 6. 当前不支持 / 已知限制

- 分片 MP4（`moof`/`mvex`）明确拒绝；需要顺序下载解析的分片场景以后再做；
- 加密轨道（`encv`/`enca`）不支持；
- `stz2` 紧凑 sample size 表不支持；
- 一个 ISO BMFF track 有多个 sample description 时不拆流；
- QuickTime 音频 sample entry version 2、QuickTime `.mp3` sample entry、MOV PCM/ProRes 等视频编码不拆流；
- AVI 中 WMV/WMA、AC-3、AV1、Opus、raw RGB 等编码不拆流；
- AVI B 帧显示重排、PTS 差异不恢复（`pts == dts`）；
- AVI 的 `indx`/`ix##` 索引未使用，打开大文件需要扫描 movi chunk 头；
- HE-AAC（AOT 5/29）等 ADTS 无法表达的对象类型不支持；
- 只输出视频/音频轨道；字幕、元数据、hint track 被忽略；
- 没有 seek API；只有 `rewind()`；
- 依赖 POSIX `mmap`（当前实现限定 POSIX 平台）；输入文件在 demux 期间不能被
  其他进程截断/覆盖；
- 尚未接入 Graph；`file.decode`（解码为原始帧）仍属于后续工作。

## 7. 测试与 fixture

- `tests/test_mp4_demux.cpp`：11 个用例，数据在 `tests/data/mp4/`；
- `tests/test_mov_avi_demux.cpp`：10 个用例，数据在 `tests/data/mov/` 与
  `tests/data/avi/`（生成命令见各自 README）。

覆盖：

- MP4/MOV：H.264/AAC、HEVC/AAC、QuickTime audio v1、sample table、packet 计数、
  DTS 顺序、PTS/DTS 差异、`rewind()`、统计；
- AVI：H.264+AAC、AVCC 长度前缀转换、MPEG-4+MP3、MJPEG+PCM、OpenDML `AVIX`、
  无 idx1 的关键帧回退、
  空 chunk、文件顺序读取、WAV header 与 PCM payload、逐字节 raw 输出；
- 缺失/空/损坏输入、截断文件、错误 RIFF size、`stsz`/`stco` 越界、分片 MP4；
- 不支持轨道 + 只拆音频、多音轨、命名、失败清理、覆盖策略、输出目录不存在；
- 系统有 `ffmpeg` 时，对拆出的 `.h264/.h265/.aac/.mp3/.mjpeg/.m4v/.wav` 做一次
  解码验证（否则 skip）。

本轮新增后测试规模：CUDA+X11 可用时 163 个；no-CUDA 时 153 个（见 AGENT.md）。

## 8. Benchmark

benchmark 程序：`benchmarks/bench_mp4_demux.cpp`。现已使用 `MediaDemuxer` /
`MediaSplitter`，可对 MP4/MOV 或带 H.264/H.265/AAC 轨道的 AVI 输入运行同样的
stream-copy 对比；其它 AVI 编码（MPEG-4/MJPEG/MP3/PCM）不在这个 benchmark 的
FFmpeg 参考命令范围内。当前记录的数字仍是 MP4 H.264+AAC。完整环境、输入生成命令、
计时口径和结果见 [docs/benchmarks/2026-12-15-mp4-demux.md](benchmarks/2026-12-15-mp4-demux.md)。

```bash
# 先生成一个 1080p/60s 输入（命令见 benchmark 记录）
./build-rel/mediafilter2_mp4_demux_bench input.mp4 10
```

## 9. 后续方向

1. 多端口 source / 外部多端口驱动，让 demux 进入 Graph（配合 `video.decode`/`audio.decode`）；
2. MP4 muxer，以及 decode 节点；
3. fMP4、seek、edit list 时间线、QuickTime audio v2、AVI indx 索引；
4. MOV/AVI 纳入 benchmark（含更多 AVI 编码与 OpenDML 场景）；
5. 如果 demux 成为热点，再基于 profiling 评估 `writev`/异步 I/O；当前未为
   microbenchmark 引入额外缓冲层。
