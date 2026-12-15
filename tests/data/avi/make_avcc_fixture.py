#!/usr/bin/env python3
"""Create h264_aac_avcc.avi from h264_aac.avi.

The variant keeps the same H.264/AAC payloads but:
  - moves the H.264 SPS/PPS into a raw AVCDecoderConfigurationRecord appended
    to the video strf chunk;
  - stores video samples as 4-byte length-prefixed NALs (AVCC);
  - drops idx1 so the test exercises the bitstream keyframe fallback.
"""
import struct
from pathlib import Path

data = Path("h264_aac.avi").read_bytes()


def u32(off):
    return struct.unpack("<I", data[off:off + 4])[0]


def parse_chunks(start, end):
    result = []
    pos = start
    while pos + 8 <= end:
        typ = data[pos:pos + 4]
        size = u32(pos + 4)
        chunk_end = pos + 8 + size
        assert chunk_end <= end
        nxt = chunk_end + (size & 1)
        result.append((typ, pos, pos + 8, size, chunk_end, nxt))
        pos = nxt
    assert pos == end
    return result


def raw_chunk(chunk):
    return data[chunk[1]:chunk[5]]


def build_chunk(typ, payload):
    pad = b"\0" if len(payload) & 1 else b""
    return typ + struct.pack("<I", len(payload)) + payload + pad


def build_list(list_type, parts):
    body = list_type + b"".join(parts)
    pad = b"\0" if len(body) & 1 else b""
    return b"LIST" + struct.pack("<I", len(body)) + body + pad


def build_riff(form, parts):
    body = form + b"".join(parts)
    pad = b"\0" if len(body) & 1 else b""
    return b"RIFF" + struct.pack("<I", len(body)) + body + pad


def nals_of_annexb(blob):
    starts = []
    pos = 0
    while pos + 3 <= len(blob):
        if blob[pos:pos + 3] == b"\x00\x00\x01":
            starts.append(pos + 3)
            pos += 3
        else:
            pos += 1
    result = []
    for i, start in enumerate(starts):
        end = starts[i + 1] - 3 if i + 1 < len(starts) else len(blob)
        if i + 1 < len(starts) and blob[end - 1] == 0:
            end -= 1
        result.append(blob[start:end])
    return result


# Top-level RIFF and its direct children.
_, _, riff_payload, _, riff_end, _ = parse_chunks(0, len(data))[0]
top = parse_chunks(riff_payload + 4, riff_end)
hdrl = None
movi_chunks = []
for chunk in top:
    if chunk[0] != b"LIST":
        continue
    list_type = data[chunk[2]:chunk[2] + 4]
    if list_type == b"hdrl":
        hdrl = chunk
    elif list_type == b"movi":
        movi_chunks.extend(parse_chunks(chunk[2] + 4, chunk[4]))
assert hdrl is not None

hdrl_children = parse_chunks(hdrl[2] + 4, hdrl[4])
first_video = next(c for c in movi_chunks
                   if data[c[1]:c[1] + 4].endswith(b"dc") and c[3] > 0)
first_nals = nals_of_annexb(data[first_video[2]:first_video[4]])
sps = [nal for nal in first_nals if (nal[0] & 0x1F) == 7]
pps = [nal for nal in first_nals if (nal[0] & 0x1F) == 8]
assert sps and pps

# AVCDecoderConfigurationRecord (no outer box header).
record = bytearray([1, sps[0][1], sps[0][2], sps[0][3], 0xFF, 0xE0 | len(sps)])
for nal in sps:
    record += struct.pack(">H", len(nal)) + nal
record += bytes([len(pps)])
for nal in pps:
    record += struct.pack(">H", len(nal)) + nal


def to_avcc(payload):
    out = bytearray()
    for nal in nals_of_annexb(payload):
        if (nal[0] & 0x1F) in (7, 8):  # parameter sets live in avcC
            continue
        out += struct.pack(">I", len(nal)) + nal
    return bytes(out)


new_hdrl_children = []
for child in hdrl_children:
    if child[0] == b"LIST" and data[child[2]:child[2] + 4] == b"strl":
        stream_children = parse_chunks(child[2] + 4, child[4])
        strh = next(c for c in stream_children if c[0] == b"strh")
        is_video = data[strh[2]:strh[2] + 4] == b"vids"
        new_children = []
        for item in stream_children:
            if is_video and item[0] == b"strf":
                payload = data[item[2]:item[4]] + bytes(record)
                new_children.append(build_chunk(b"strf", payload))
            else:
                new_children.append(raw_chunk(item))
        new_hdrl_children.append(build_list(b"strl", new_children))
    else:
        new_hdrl_children.append(raw_chunk(child))

new_movi_chunks = []
for chunk in movi_chunks:
    cid = data[chunk[1]:chunk[1] + 4]
    if cid.endswith(b"dc") and chunk[3] > 0:
        new_movi_chunks.append(build_chunk(cid, to_avcc(data[chunk[2]:chunk[4]])))
    else:
        new_movi_chunks.append(raw_chunk(chunk))

out = build_riff(b"AVI ", [build_list(b"hdrl", new_hdrl_children),
                            build_list(b"movi", new_movi_chunks)])
Path("h264_aac_avcc.avi").write_bytes(out)
