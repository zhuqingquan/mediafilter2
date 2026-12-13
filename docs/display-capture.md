# 显示器采集实现（XComposite / XShm）

> 本文只描述 `video.screen` 的**采集实现**：X11 后端、窗口合成、EGL/CUDA-GL
> 互操作、线程与 buffer 生命周期。NVENC 编码细节见
> [nvenc-encoding.md](nvenc-encoding.md)；`MediaBuffer`/池/COW/设备内存的通用
> 语义见 [buffer-design.md](buffer-design.md)。

## 1. 目标与依赖

`video.screen` 把显示器画面变成设备内存帧，交给后续节点（编码/推理/显示）。
要求：

- 默认路径 **XComposite 零拷贝**：CPU 不搬运像素；
- 无合成器/无 EGL 扩展时自动回退 **XShm**；
- 允许用户显式指定后端；
- 采集 worker 由 Graph 的 Executor 拥有/调度，节点内部不创建线程；
- 采集 worker 与媒体驱动线程解耦，采集端不阻塞图驱动。

构建依赖：

- X11：`libX11`、`libXext`；
- XComposite：`libXcomposite`；
- EGL + OpenGL 3.3：`libEGL`、`libGL`、`libepoxy`；
- CUDA runtime/driver（`MEDIAFILTER2_WITH_CUDA=ON`）；
- 可选：`libnvidia-encode.so.1`（下游 NVENC，见编码文档）。

CMake 只有在 X11 + XComposite + EGL + epoxy + CUDA 都找到时才编译采集后端；
否则 `video.screen` 不注册，库其余部分不受影响。

## 2. 结构

```
video.screen (ScreenCaptureFilter)
  ├── CaptureBackend 接口
  │     ├── XCompositeCaptureBackend   (默认)
  │     └── XShmCaptureBackend         (回退/显式)
  ├── Executor source worker：按 sourceFps() 调 produce()
  └── onProduce：makeCurrent -> acquire -> VideoData（带 capture_us）
```

`CaptureBackend` 定义在 `src/capture_backend.h`：

```cpp
bool start(Display*, Window root, int x, int y, int w, int h, int fps, std::string*);
void stop();
bool makeCurrent();       // source worker 绑定 GL/CUDA context
void unmapAll();          // worker 退出前解除 CUDA-GL 映射
void releaseCurrent();    // 释放 GL context current
BufferPtr acquire(int64_t pts, int64_t duration, std::string*);
const char* name() const;
uint64_t xErrors() const;
```

`ScreenCaptureFilter` 在 `onStart()` 中打开显示、计算采集区域、选择后端并验证
context；`onStop()` 停后端、关闭显示。采集循环由 `graph_executor` 的 source
worker 驱动：worker 按 `sourceFps()` 调用 `produce()`，每次调用在当前线程
`makeCurrent`、阻塞采集一帧并 emit。节点内部没有 `std::thread`。

## 3. 后端选择与回退

JSON：

```json
{ "id": "screen", "type": "video.screen",
  "params": { "width": 1280, "height": 720, "x": 0, "y": 0,
              "fps": 60, "frames": 300, "buffers": 4,
              "backend": "auto" } }
```

| 参数 | 默认 | 说明 |
| --- | --- | --- |
| `width` / `height` | 0 | 0 表示全屏；宽向下取 4 的倍数、高向下取偶数 |
| `x` / `y` | 0 | 采集区域左上角（root 坐标） |
| `fps` | 30 | 采集节拍 |
| `frames` | 0 | 0 表示不限；到帧数后 `produce()` 返回 EMPTY（worker 继续按节拍空转） |
| `buffers` | 4 | 设备 buffer ring 大小（至少 2） |
| `backend` | `auto` | `auto` / `xcomposite` / `xshm` |

选择逻辑（`src/screen_capture_filter.cpp`）：

1. `backend=xshm`：只启动 XShm；
2. 否则先启动 XComposite：
   - 成功 → 用 XComposite；
   - 失败且 `backend=xcomposite` → 报错返回；
   - 失败且 `backend=auto` → 记录 `fallbackReason`，再启动 XShm；
3. XShm 也失败 → 源节点初始化失败。

XComposite 的初始化失败点包括：

- 无 Composite 扩展；
- EGL 初始化 / 创建 GL 3.3 context 失败；
- 没有 `EGL_KHR_image_pixmap`（例如 Xvfb/Xephyr）；
- 没有可命名的重定向窗口（无合成器，或桌面暂时没有窗口）；
- source worker `makeCurrent()` 失败。

**回退只发生在初始化阶段。** 运行中合成器/WM 退出不会热切换后端：窗口会
被跳过或出现黑帧，需要重建 `video.screen`（见限制）。

## 4. XComposite 零拷贝路径

### 4.1 初始化

1. `XCompositeQueryExtension`；
2. `cudaFree(nullptr)` 并 `cuCtxGetCurrent`，确认 CUDA primary context；
3. 用 X11 `Display*` 建 EGL display，选择 `EGL_PBUFFER_BIT` + `EGL_OPENGL_BIT`
   的 config，创建 GL 3.3 context 和 pbuffer surface；
4. 检查 `EGL_KHR_image_pixmap`，取 `eglCreateImageKHR` /
   `glEGLImageTargetTexture2DOES` 入口；
5. 探测一次 `XCompositeNameWindowPixmap`：没有重定向窗口就判定失败；
6. 创建 `buffers` 个 RGBA8 FBO 纹理，逐个
   `cuGraphicsGLRegisterImage(..., GL_TEXTURE_2D, READ_ONLY)`；
7. 释放 EGL context current；Graph Executor 的 source worker 在首次
   `produce()` 时 `makeCurrent()`。

### 4.2 每帧合成

```
XQueryTree(root)
  -> 递归 XGetWindowAttributes / XTranslateCoordinates
  -> XCompositeNameWindowPixmap(win)
  -> eglCreateImageKHR(display, EGL_NO_CONTEXT,
                       EGL_NATIVE_PIXMAP_KHR, pixmap, NULL)
  -> glEGLImageTargetTexture2DOES(GL_TEXTURE_2D, image)
  -> 按堆叠序把窗口纹理画到 FBO（GL 3.3 shader，RGBA8）
```

- 窗口 pixmap 直接成为 GL 纹理，**没有 CPU 像素拷贝**；GPU 做纹理采样/合成；
- 窗口缓存按 `Window` 记录 pixmap/EGLImage/texture/几何；窗口 resize 时重建，
  本帧未出现的窗口释放；
- `XCompositeNameWindowPixmap` / `XGetWindowAttributes` 等可能异步失败，用
  `XSetErrorHandler` 计数并跳过坏窗口，不让 Xlib 终止进程；
- 若最上层存在覆盖整个采集区域、depth 24 的不透明全屏窗口，只绘制它及其上层，
  跳过被完全遮挡的下层窗口；ARGB 全屏窗口不做此假设；
- 采集区域外的窗口不绑定纹理；最终 FBO 尺寸就是采集区域。

### 4.3 CUDA-GL interop

FBO 纹理在初始化时注册为 CUDA graphics resource。每帧：

1. `glFinish()` 保证 GL 合成完成；
2. `cuGraphicsMapResources(1, &resource, nullptr)`；
3. `cuGraphicsSubResourceGetMappedArray(&array, resource, 0, 0)`；
4. 用 `array` 构造 `GlTextureSurface`（`nativeHandle() == CUarray`）；
5. 构造 `MediaBuffer`（BGRX 描述），释放回调归还 slot。

slot 状态：

```
free -> inUse -> mapped -> (buffer 释放) pendingUnmap -> source worker unmap -> free
```

- `mapped` / `inUse` / `pendingUnmap` 均为原子状态；同一 slot 不会同时被两帧使用；
- buffer 的释放回调只做状态标记，**不在释放线程调用 CUDA**；
- 下一帧 source worker 在 GL context 下处理 pending unmap，再复用 slot；
- Executor 停止 worker 前，worker 在 GL context 下调用 `node->stopNode()`；
- 后端 `stop()` 再兜底 unmap/unregister，然后删除 FBO/纹理、销毁 EGL。

`GlTextureSurface` 只保存裸 `CUarray` 和字节数，**不拥有** CUDA/GL 资源。
它的有效前提是后端仍存活且 slot 仍 mapped；后端停止后，持有该 buffer 的代码
只能释放，不能继续送编码/推理（详见 [buffer-design.md](buffer-design.md) 的
“采集 buffer 生命周期”）。

## 5. XShm 回退路径

```
XShmGetImage(root, XImage)
  -> XShm 共享内存（BGRX）
  -> cudaMemcpy2DAsync H2D
  -> CudaSurface(device, BGRX)
  -> MediaBuffer(Device) -> NVENC(CUDADEVICEPTR, ARGB)
```

- `XShmQueryExtension` 后创建 `XImage` + `shmget/shmat/XShmAttach`；
- 尽量 `cudaHostRegister` 使 XShm 内存 pinned，H2D 走 DMA；
- `buffers` 个 `CudaSurface` 轮转，`cudaStreamSynchronize` 后发布；
- buffer 释放回调归还 slot；Executor 停止 worker / 后端 stop 时释放后端持有的
  slot 引用、stream、pinned 内存和 XShm 段；已被外部 buffer 持有的
  `CudaSurface` 仍由 `Surface::Ptr` 持有，等 buffer 释放时再析构（此时不要先
  销毁 CUDA context）；
- 只能抓 root window：在合成器会话、锁屏或 root 被覆盖时可能是黑屏。

## 6. 帧时间与线程

- Executor source worker 按 `fps` 节拍调用 `produce()`；如果 `acquire` 超过
  一个节拍，落后超过 200ms 时重置节拍，避免追赶风暴；
- worker 是阻塞式采集的专用线程；媒体驱动线程只做 `transferNode()`/下游处理，
  不会被 `acquire` 阻塞；
- `acquire` 前记录 `capture_us`（`steady_clock` epoch 微秒），写入
  `MediaBuffer::setCaptureUs()`；`onProduce` 把它放到帧元数据 `capture_us`；
- `onProduce` 在 source worker 上 acquire 一帧，构造 `PictureRaw`/`VideoData`
  并 `emit`；输出队列满时 `mediafilter::produce()` 直接返回 `MF_ERR_BUSY`，
  worker 下一节拍重试；
- 后端 `xErrors()` 统计 X 错误，供日志/诊断；不改变帧内容。

## 7. 配置与运行

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build-rel

# 默认 auto
./build-rel/mediafilter2_screen_nvenc_demo

# JSON
./build-rel/mediafilter2_screen_nvenc_demo examples/configs/screen_nvenc.json /tmp/out.h264

# 显式后端
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xcomposite
./build-rel/mediafilter2_screen_nvenc_bench 1280 720 60 600 xshm
```

`ScreenCaptureFilter` 对外接口：

- `ready()`：后端初始化成功（worker 由 Executor 启动，`ready()` 不等待首帧）；
- `backendName()`：`"xcomposite"` / `"xshm"` / `"none"`；
- `fallbackReason()`：auto 回退原因；
- `lastError()`：初始化失败原因；
- `width()/height()/fps()`：实际采集参数（已做对齐/裁剪）；
- `capturedFrames()/droppedFrames()/xErrors()`。

## 8. 验证

```bash
# 码流参数
ffprobe -hide_banner -show_streams /tmp/out.h264

# 首帧内容（非黑屏）
ffmpeg -i /tmp/out.h264 -frames:v 1 -y /tmp/f.png
ffmpeg -i /tmp/f.png -vf "signalstats,metadata=print:file=-" -f null -
```

单元测试（`tests/test_screen_nvenc.cpp`）：

| 用例 | 覆盖 |
| --- | --- |
| `screen_backend_xshm_explicit` | 显式 XShm 可用、backend 名称 |
| `screen_backend_auto_selection` | auto 返回合法后端；回退有原因 |
| `screen_backend_xcomposite_explicit` | 显式 XComposite（无合成器时 skip） |
| `screen_backend_invalid_rejected` | 非法 `backend` 建图失败 |
| `screen_capture_produces_device_frames` | 设备帧、尺寸、PTS、背压 |
| `screen_capture_to_nvenc_end_to_end` | 采集→NVENC 端到端；xcomposite 时断言 CUDAARRAY 帧数 > 0 |

手工回退验证：无合成器的 Xephyr 上 `auto` 因
`EGL_KHR_image_pixmap not supported` 自动切到 XShm，`fallbackReason` 记录原因；
显式 `xcomposite` 直接报错。

## 9. 实测

环境：RTX 3090、驱动 595.99.02、CUDA 13.1、X11；测量时物理显示器锁屏，
**XShm 抓 root 为黑帧，XComposite 仍能抓到窗口内容**（首帧 YAVG≈88.9）。

| 场景 | 后端 | 帧率 | 编码 | CPU* | p50 | p99 | 码率 |
| --- | --- | --- | --- | --- | --- | --- | --- |
| 1280×720@60 | xcomposite | 57.3 fps | 1.34 ms/帧 | 44.4% | 12.18 ms | 20.32 ms | 1.26 Mbps |
| 1280×720@60 | xshm | 58.7 fps | 1.16 ms/帧 | 6.4% | 2.57 ms | 3.38 ms | 0.02 Mbps（root 黑） |
| 2560×1440@60 | xcomposite | 52.6 fps | 4.02 ms/帧 | 49.7% | 14.82 ms | 41.78 ms | 2.04 Mbps（dropped=3） |
| 2560×1440@60 | xshm | 56.9 fps | 3.84 ms/帧 | 13.7% | 7.16 ms | 40.52 ms | 0.05 Mbps（root 黑） |

\* 单核百分比（多线程累计 / 墙钟）。延迟口径：`capture_us`（进入 `acquire` 前）
→ 从编码器输出端口拉到码流，包含采集/合成/H2D/队列/编码，不含显示扫描输出。
XComposite 的 p50 明显高于 XShm，差额主要是每帧 GL 合成所有窗口的时间
（约 10–12 ms），不是编码或 H2D。

**零拷贝 ≠ 零 CPU**：XComposite 没有 CPU 像素拷贝，但每帧要对约 99 个顶层窗口
做 EGLImage 绑定、GL 合成和 draw call，CPU 成本明显高于 XShm；XShm 的 CPU 低
但多一次 H2D，且 root 黑屏时抓不到合成内容。

## 10. 限制与后续

- XComposite 需要运行中的合成器、`EGL_KHR_image_pixmap`、GL 3.3；本实现不对
  窗口做 `XCompositeRedirectSubwindows`，依赖现有合成器；
- 自动回退只在初始化阶段；运行中合成器退出不热切换；
- 无鼠标指针（需 XFixes 叠加）；
- 仅 X11；Wayland/PipeWire portal 未实现；
- 每帧枚举/绑定所有窗口，CPU 成本高；后续可加 XDamage、窗口树缓存、遮挡剔除、
  合成器 overlay 采集；
- ARGB 全屏窗口不做“跳过下层”优化；窗口透明度按 GL 混合处理；
- 仅视频，无音频；下游编码/封装见 [nvenc-encoding.md](nvenc-encoding.md)；
- `video.display` 是验证用 X11 预览节点。XComposite 后端会跳过已注册的预览
  窗口及其 WM frame 祖先（`capture_exclusion`，按 X window id 匹配），所以
  全屏预览不会自采集；XShm 抓的是 root，
  无法排除窗口，需把预览放到另一个 X display 或让窗口避开采集区域；
- `video.display` 在 MIT-SHM 可用时走 `XShmPutImage`，否则回退分块
  `XPutImage`，避免 2560/4K 整帧请求过大。
