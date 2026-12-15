# MP4 demux 测试数据

这里的所有 MP4 都由 FFmpeg 的 synthetic `testsrc2` / `sine` 源生成，只用于
`tests/test_mp4_demux.cpp`。被测代码本身不链接 FFmpeg；测试也不要求系统安装
FFmpeg（最后一个用例会按需 skip）。

| 文件 | 用途 |
| --- | --- |
| `h264_aac.mp4` | H.264 High + B 帧 / AAC-LC 48kHz 双声道；`moov` 在前（faststart），2 个视频同步样本 |
| `hevc_aac.mp4` | HEVC（`hvc1`）/ AAC-LC 44.1kHz 单声道；`moov` 在后；`hvcC` 含 VPS/SPS/PPS |
| `multi_audio.mp4` | 1 视频 + 2 AAC 音轨，验证多输出文件与不同 ADTS 头 |
| `unsupported_video.mp4` | MPEG-4 Part 2 视频（`mp4v`）+ AAC，用于验证不支持的轨道处理 |
| `fragmented.mp4` | `frag_keyframe+empty_moov` 分片 MP4，用于验证明确拒绝 |

## 重新生成

需要 FFmpeg 带 `libx264` 与 `libx265`；生成环境为 FFmpeg 6.1.1。命令均在当前目录执行：

```bash
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1.5 \
  -f lavfi -i sine=frequency=440:sample_rate=48000:duration=1.5 \
  -map_metadata -1 -c:v libx264 -preset veryfast -profile:v high -pix_fmt yuv420p \
  -g 24 -bf 2 -c:a aac -b:a 64k -ac 2 -shortest -movflags +faststart h264_aac.mp4

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=880:sample_rate=44100:duration=1 \
  -map_metadata -1 -c:v libx265 -preset ultrafast -x265-params log-level=error \
  -pix_fmt yuv420p -tag:v hvc1 -g 24 -c:a aac -b:a 48k -ac 1 -shortest hevc_aac.mp4

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=48000:duration=1 \
  -f lavfi -i sine=frequency=880:sample_rate=44100:duration=1 \
  -map_metadata -1 -map 0:v:0 -map 1:a:0 -map 2:a:0 \
  -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 24 \
  -c:a aac -b:a 48k -ac:a:0 2 -ac:a:1 1 -shortest multi_audio.mp4

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=44100:duration=1 \
  -map_metadata -1 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 24 \
  -c:a aac -b:a 48k -shortest -movflags frag_keyframe+empty_moov fragmented.mp4

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=48000:duration=1 \
  -map_metadata -1 -c:v mpeg4 -q:v 5 -g 24 -c:a aac -b:a 48k -shortest unsupported_video.mp4
```
