# MOV demux 测试数据

由 FFmpeg synthetic `testsrc2` / `sine` 生成，用于 `tests/test_mov_avi_demux.cpp`。
被测代码不链接 FFmpeg；测试不要求系统安装 FFmpeg（可选解码用例会按需 skip）。

| 文件 | 用途 |
| --- | --- |
| `h264_aac.mov` | H.264 High + B 帧 / AAC-LC 48kHz 双声道；QuickTime audio sample entry **version 1**（`mp4a` + `wave`/`esds`） |
| `hevc_aac.mov` | HEVC（`hvc1`）/ AAC-LC 44.1kHz 单声道；audio sample entry v1 |

## 重新生成

需要 FFmpeg 带 `libx264` 与 `libx265`；生成环境为 FFmpeg 6.1.1。命令均在当前目录执行：

```bash
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=48000:duration=1 \
  -map_metadata -1 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 24 -bf 2 \
  -c:a aac -b:a 64k -ac 2 -shortest h264_aac.mov

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=880:sample_rate=44100:duration=1 \
  -map_metadata -1 -c:v libx265 -preset ultrafast -x265-params log-level=error \
  -pix_fmt yuv420p -tag:v hvc1 -c:a aac -b:a 48k -ac 1 -shortest hevc_aac.mov
```
