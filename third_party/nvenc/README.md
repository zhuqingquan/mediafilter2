# nvEncodeAPI.h

Vendored from NVIDIA `nv-codec-headers` (MIT license), version 13.0.19.0
(`NVENCAPI_MAJOR_VERSION 13`, `NVENCAPI_MINOR_VERSION 0`).

Source: https://github.com/FFmpeg/nv-codec-headers

This header is used only by `src/nvenc_encoder.cpp`; the NVENC runtime
(`libnvidia-encode.so.1`) is loaded dynamically at runtime, so building does
not require the NVIDIA Video Codec SDK to be installed.
