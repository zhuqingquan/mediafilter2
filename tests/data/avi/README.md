# AVI demux 测试数据

由 FFmpeg synthetic `testsrc2` / `sine` 生成，用于 `tests/test_mov_avi_demux.cpp`。
被测代码不链接 FFmpeg；测试不要求系统安装 FFmpeg（可选解码用例会按需 skip）。

| 文件 | 用途 |
| --- | --- |
| `h264_aac.avi` | H.264 Annex-B（FourCC `H264`） + AAC；含 `idx1`，含一个空 `00dc` chunk；验证 AVI Annex-B 透传、AAC→ADTS、关键帧 |
| `h264_aac_opendml.avi` | 由 `h264_aac.avi` 拆分得到的 OpenDML 变体：hdrl 在第一个 `RIFF AVI`，chunk 分布在 `RIFF AVIX`；**不含 idx1**，用于验证多 RIFF 扫描与关键帧码流回退识别 |
| `h264_aac_avcc.avi` | 由 `h264_aac.avi` 转换：SPS/PPS 移入 `strf` extra 的 AVCDecoderConfigurationRecord，视频 sample 变成 4 字节长度前缀 NAL；不含 idx1；用于验证 AVI 的 avcC 转换路径 |
| `mpeg4_mp3.avi` | MPEG-4 Part 2（FourCC `FMP4`） + MP3；验证 raw `.m4v`/`.mp3` 输出 |
| `mjpeg_pcm.avi` | MJPEG + PCM 16-bit；验证 `.mjpeg` 和 WAV `.wav` 输出 |

## 重新生成

需要 FFmpeg 带 `libx264` 与 `libmp3lame`；生成环境为 FFmpeg 6.1.1。命令均在当前目录执行：

```bash
ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=48000:duration=1 \
  -map_metadata -1 -c:v libx264 -preset veryfast -pix_fmt yuv420p -g 24 -bf 0 \
  -c:a aac -b:a 64k -ac 2 -shortest h264_aac.avi

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=160x120:rate=24:duration=1 \
  -f lavfi -i sine=frequency=440:sample_rate=44100:duration=1 \
  -map_metadata -1 -c:v mpeg4 -q:v 5 -g 24 \
  -c:a libmp3lame -b:a 64k -ac 2 -shortest mpeg4_mp3.avi

ffmpeg -hide_banner -loglevel error -y \
  -f lavfi -i testsrc2=size=96x64:rate=12:duration=0.5 \
  -f lavfi -i sine=frequency=440:sample_rate=22050:duration=0.5 \
  -map_metadata -1 -c:v mjpeg -q:v 10 -c:a pcm_s16le -ac 1 -shortest mjpeg_pcm.avi
```

`h264_aac_avcc.avi` 由同目录的 `make_avcc_fixture.py` 生成：

```bash
python3 make_avcc_fixture.py
```

`h264_aac_opendml.avi` 是将 `h264_aac.avi` 的 `hdrl` 放进第一个 `RIFF AVI `、
并把所有 `movi` data chunk 按顺序拆到两个 `LIST movi`（第二个位于 `RIFF AVIX`）得到的；
去掉 `idx1` 以覆盖关键帧回退检测：

```python
import struct
from pathlib import Path

data = Path("h264_aac.avi").read_bytes()

def chunk(off, limit):
    typ = data[off:off + 4]
    size = struct.unpack("<I", data[off + 4:off + 8])[0]
    end = off + 8 + size
    assert end <= limit
    return typ, off, size, end, end + (size & 1)

typ, off, size, end, _ = chunk(0, len(data))
assert typ == b"RIFF" and data[off + 8:off + 12] == b"AVI "
hdrl = None
movi_chunks = []
pos = off + 12
while pos < end:
    typ, coff, csize, cend, cnext = chunk(pos, end)
    if typ == b"LIST":
        if data[coff + 8:coff + 12] == b"hdrl":
            hdrl = data[coff:cnext]
        elif data[coff + 8:coff + 12] == b"movi":
            q = coff + 12
            while q < cend:
                dtyp, doff, dsize, dend, dnext = chunk(q, cend)
                movi_chunks.append(data[doff:dnext])
                q = dnext
    pos = cnext

def list_box(typ, parts):
    body = typ + b"".join(parts)
    if len(body) & 1:
        body += b"\0"
    return b"LIST" + struct.pack("<I", len(body)) + body

def riff_box(form, parts):
    body = form + b"".join(parts)
    if len(body) & 1:
        body += b"\0"
    return b"RIFF" + struct.pack("<I", len(body)) + body

mid = len(movi_chunks) // 2
out = (riff_box(b"AVI ", [hdrl, list_box(b"movi", movi_chunks[:mid])])
       + riff_box(b"AVIX", [list_box(b"movi", movi_chunks[mid:])]))
Path("h264_aac_opendml.avi").write_bytes(out)
```
