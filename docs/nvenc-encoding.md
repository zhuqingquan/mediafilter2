# NVENC 编码实现

> 本文描述 `video.nvenc` 节点与 `NvencEncoder` 封装的实现细节。采集侧见
> [display-capture.md](display-capture.md)；buffer/设备内存语义见
> [buffer-design.md](buffer-design.md)。

## 1. 结构

```
NvencFilter (mediafilter<VideoData>)
  ├── ensureOpen()：按首帧尺寸/配置惰性打开
  └── NvencEncoder
        ├── dlopen("libnvidia-encode.so.1")
        ├── cuCtxGetCurrent / cudaFree(0)
        ├── nvEncOpenEncodeSessionEx
        ├── nvEncInitializeEncoder (H.264, P3, ULL)
        ├── 输入注册缓存
        └── nvEncEncodePicture -> Annex-B
```

`NvencEncoder` 的 `open/encode/close` 必须在同一线程调用；在图里由编码节点
所在驱动线程单线程执行。`NvencFilter` 只做格式适配、首帧 IDR、GOP 和统计。

## 2. 动态加载

- 头文件 `third_party/nvenc/nvEncodeAPI.h` 已 vendored（MIT），构建不要求
  安装 NVIDIA Video Codec SDK；
- 运行时 `dlopen("libnvidia-encode.so.1")`，解析 `nvEncOpenEncodeSessionEx`、
  `nvEncInitializeEncoder`、`nvEncEncodePicture` 等入口；
- 找不到库或没有 CUDA 设备时，`isAvailable()` 返回 false，节点打开失败并
  给出错误，不影响其它节点。

## 3. 输入路径

| 输入 | API | 路径 | 用途 |
| --- | --- | --- | --- |
| CUDA device pointer | `encodeDeviceBuffer` | 直接注册 `NV_ENC_INPUT_RESOURCE_TYPE_CUDADEVICEPTR` | XShm 的 `CudaSurface`；通用设备帧 |
| CUDA array | `encodeCudaArray` | 注册 `NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY` | XComposite 的 GL FBO 纹理（CUDA-GL interop） |
| Host NV12 | `encodeHostNv12` | 拷到编码器内部 `cudaMalloc` buffer 再走 device pointer | 测试/软采集 |

支持的 buffer format：

- `NV_ENC_BUFFER_FORMAT_NV12`：Y/UV 平面，pitch 为宽度对齐；
- `NV_ENC_BUFFER_FORMAT_ARGB`：屏幕 BGRX/BGRA 内存，NVENC 在 GPU 内完成
  RGB→YUV（BT.709），CPU 不做颜色转换。

输入注册：

- `registrations` 以资源指针为 key，缓存 `NV_ENC_REGISTERED_PTR`；
- 注册参数（pitch / format / resourceType）变化时先 unregister 再重新注册；
- `close()` 统一 unregister 所有资源；编码器切换输入 buffer 时不会重复注册；
- 设备指针与 CUDA array 使用不同的 `resourceType`，即使指针值相同也不会误用。

## 4. 编码参数与输出

`NvencEncoder::Config`：

| 字段 | 默认 | 说明 |
| --- | --- | --- |
| `width` / `height` | 0 | 0 表示由首帧尺寸决定（filter 路径） |
| `fps` | 30 | VUI timing / 码率估算 |
| `bitrateKbps` | 0 | 0 表示按分辨率/fps 自动估算；否则 CBR |
| `gopLength` | 60 | IDR 间隔；`idrPeriod` 同值 |
| `lowLatency` | true | P3 + ULTRA_LOW_LATENCY |

实现细节：

- H.264，`NV_ENC_PRESET_P3_GUID` + `NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY`；
- `frameIntervalP = 1`（无 B 帧），CBR，`averageBitRate == maxBitRate`，
  VBV buffer 约 1 帧码率；
- VUI 写 BT.709 primaries/transfer/matrix 和 `timingInfoPresentFlag`、
  `numUnitInTicks=1`、`timeScale=fps`；
- 输出 **Annex-B**（含 00 00 00 01 起始码）；首帧强制 IDR，之后按 `gopLength`
  或 `requestKeyframe()` 出 IDR；
- 输出帧只带 `PictureCodec`（无 raw data），元数据从输入帧复制，供
  muxer/推流使用；输入 buffer 在本帧编码完成后释放。

`NvencFilter` 参数（JSON）：

```json
{ "id": "enc", "type": "video.nvenc",
  "params": { "fps": 60, "bitrateKbps": 8000, "gop": 120,
              "width": 0, "height": 0 } }
```

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `fps` | 30 | 传给编码器 |
| `bitrateKbps` | 0 | 0 自动估算，否则 CBR |
| `gop` | 60 | IDR 间隔 |
| `width` / `height` | 0 | 0 表示首帧决定；非 0 必须与输入帧一致 |

首帧到达时 `ensureOpen(format)`：

- `m_width/m_height` 为 0 → 用 `format.w/format.h`；
- 否则必须与输入一致，不一致直接报错并丢帧；
- 打开成功后首帧强制 IDR。

## 5. 统计与错误

`NvencEncoder::Stats`：

- `frames`、`bytes`、`lastEncodeMs`、`totalEncodeMs`、`keyframes`。

`NvencFilter` 额外提供：

- `encoderReady()`；
- `lastError()`；
- `cudaArrayFrames()`：通过 `GlTextureSurface`/CUDAARRAY 路径编码的帧数；
- `requestKeyframe()`：下一帧强制 IDR。

错误处理：编码失败返回 `MF_ERR_UNKNOWN`，记录 `lastError`，统计不增加；
源节点/图继续运行，便于上层决定重试或重建。

## 6. 运行

```bash
# JSON：采集 + NVENC
./build-rel/mediafilter2_screen_nvenc_demo examples/configs/screen_nvenc.json /tmp/out.h264

# 基准（宽 高 fps frames backend）
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xcomposite
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xshm
```

验证：

```bash
ffprobe -hide_banner -show_streams /tmp/out.h264
ffmpeg -v error -i /tmp/out.h264 -f null -
```

单元测试：

- `nvenc_filter_encodes_host_nv12`：主机 NV12 → H.264，检查 SPS/PPS/帧类型；
- `screen_capture_to_nvenc_end_to_end`：采集 → 编码端到端；XComposite 后端时
  断言 `cudaArrayFrames() > 0`，确认走了 CUDAARRAY 零拷贝路径。

## 7. 限制与后续

- 仅 H.264；HEVC/AV1、10bit/P010、B 帧、ROI、码控策略未实现；
- 仅支持 NV12/ARGB 输入；其他像素格式需要上游转换；
- NVENC 需要 NVIDIA 驱动提供的 `libnvidia-encode.so.1`；消费级 GPU 有并发
  session 限制；
- 输出裸 Annex-B，不含容器/时间戳封装；muxer、RTMP/SRT/WebRTC 推流是后续节点；
- 编码器打开后尺寸固定；输入尺寸变化必须重建节点/图。
