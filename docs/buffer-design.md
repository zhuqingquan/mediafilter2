# 内存、缓冲与零拷贝设计

> 对应 P0-1（见 [architecture-review.md](architecture-review.md)）。
> 本文是 `MediaBuffer` / `BufferPtr` / 池 / `Surface` / `TextureRef` /
> 双缓冲工具的**语义与生命周期说明**，实现以代码为准。
>
> 相关文档：
> - 采集侧 slot/ring 的具体用法：[display-capture.md](display-capture.md)
> - NVENC 输入格式：[nvenc-encoding.md](nvenc-encoding.md)

---

## 1. 设计目标与不变量

这一层解决三件事：

1. **帧的生命周期**：一帧可以被多个节点/线程共享，最后一个使用者释放时才归还；
2. **避免隐式拷贝**：跨节点只传 `BufferPtr`；只有显式 `clone()`/COW 才拷贝；
3. **表达设备内存**：`Surface` 暴露 `nativeHandle()`，CPU 不映射、不拷贝。

必须保持的不变量：

- 一个 `MediaBuffer` 的引用计数归零后，不会再被任何 `BufferPtr` 访问；
- 释放回调在 buffer 已经 delete/回收**之后**执行，回调里不能再访问 buffer；
- `MediaBuffer` 的 `Desc`、`surface()`、`texture()` 在发布后不再改变；
- 设备 buffer 的 `data()` 为 `nullptr`，CPU 只能通过后端 `mapHost()` 显式映射；
- 设备内存的 `clone()` 只共享 `Surface`，不复制内容；需要独立内容必须新分配；
- 采集后端停止后，仍被外部持有的 `GlTextureSurface` 只可释放，不可再送编码。

---

## 2. 对象模型

```
MediaBufferPool (shared_ptr, Host only)
   │ acquire
   ▼
MediaBuffer (intrusive refcount) ◄── BufferPtr (copy/move/share)
   ├── Host: m_data (64B aligned) + planes
   ├── Device: Surface::Ptr
   │      ├── CudaSurface        (cudaMalloc / CUdeviceptr)
   │      ├── NvBufSurface       (Jetson NVMM / dmabuf)
   │      └── GlTextureSurface   (CUDA-GL interop / CUarray view)
   └── TextureRef::Ptr           (独立 GL 纹理句柄，可与 Surface 并存)
```

- `Surface` 和 `TextureRef` 都用 `shared_ptr` 管理后端资源；
- `MediaBuffer` 用侵入式 `std::atomic<int>` 计数，没有 `shared_ptr` 控制块；
- 池只服务 Host buffer；设备 surface 由后端（CUDA/NVMM/采集）自己管理。

---

## 3. MediaBuffer / BufferPtr

### 3.1 引用计数

```cpp
class MediaBuffer {
    mutable std::atomic<int> m_refCount{1};
    void addRef() const noexcept;
    void release() const;
};
```

- `BufferPtr` 拷贝构造/赋值、`share()` 都会 `addRef()`；
- `BufferPtr` 析构调用 `release()`；
- 引用计数为 `atomic`，多线程拷贝/释放同一个 `BufferPtr` 是安全的；
- **除引用计数外的字段不是线程安全的**：`pts/duration/flags/surface` 等应在
  发布给其它线程前设置好，发布后只读。

### 3.2 释放时序（重要）

`MediaBuffer::release()` 在计数归零时执行：

```
fetch_sub == 1
  ├── 取出并清空 m_releaseCallback
  ├── 有池：pool->recycle(this)   // resetForReuse，放回空闲链表或 delete
  │   无池：delete this          // 析构释放 host/surface/texture
  └── 最后执行 callback()        // 在 buffer 已 delete/回收之后
```

由此得到两条硬性规则：

1. **释放回调里不能访问 `MediaBuffer`/`BufferPtr` 指向的对象**；
2. 回调在**最后一个持有者的线程**执行，执行线程不确定。

这两个特性正好用于设备 buffer 归还：

```cpp
buffer->setReleaseCallback([slot]() {
    slot->inUse.store(false);
    slot->pendingUnmap.store(true);
});
```

回调只持有 `shared_ptr<Slot>`（而不是裸 `Slot*`），因此 buffer 可以比
采集后端活得更久；回调只改原子状态，不调用 GL/CUDA。

> 反例：回调捕获裸 `Slot*`，后端 `stop()` 清空 slot 后再释放帧 → 写已释放内存。

**但 releaseCallback 不会被 `clone()` 复制**。图扇出时 `cloneVideoFrame()`
会创建共享同一设备 surface 的新 buffer；如果 slot 只由原 buffer 的回调归还，
另一个分支还在读 surface 时 slot 就可能被复用。因此采集 buffer 使用
`ownerToken`（见 3.3）：token 被 clone 共享，最后一个 clone 释放才归还 slot。
releaseCallback 仅用于不需要跨 clone 的场景。

### 3.3 字段与访问

- `Desc`：`Type::Video`（`PICTURE_FORMAT`）或 `Type::Audio`（`PCM_FORMAT` +
  `payloadSize`）；`Desc::valid()` 做格式校验；
- Host：`m_data` 由 64 字节对齐的 `posix_memalign`/`_aligned_malloc` 分配，
  `m_planes` 按像素格式建立 Y/U/V 平面视图；`data()/plane(i)` 可用；
- Device：`m_data == nullptr`，`planeCount() == 0`，`surface()` 非空；
  `data()` 返回 `nullptr`；
- `size()` 对 Host 是分配字节数，对 Device 是 `surface->byteSize()`；
- `mapHost()`：Host 直接返回指针；Device 委托 `Surface::mapHost()`，
  调用者负责 `unmapHost()`；映射不等于拷贝；
- `pts/dts/duration/flags`：帧时间信息，池复用时清零；
- `captureUs`：采集开始时间（`steady_clock` epoch 微秒），池复用时清零，
  `clone()` 复制；用于端到端延迟统计，不参与编码时间基；
- `ownerToken`：共享生命周期 token，`clone()` 复制；池复用时清零。
  设备 buffer 的 slot 归还、映射 unmap 等应挂在 token 上，而不是
  `releaseCallback` 上。

### 3.4 创建

```cpp
BufferPtr host = MediaBuffer::create(desc);              // Host 分配
BufferPtr dev  = MediaBuffer::create(desc, surface);     // Device，共享 surface
auto poolFrame = pool->acquireVideo(format);             // 池化 Host
```

- `create(desc, surface)` 不复制 surface，只保存 `shared_ptr`；
- `isValid()`：Desc 合法，且 Host 有数据或 Device `byteSize() > 0`；
- 创建失败返回空 `BufferPtr`，不抛异常。

---

## 4. MediaBufferPool

### 4.1 语义

- 按 `Desc`（类型、像素/PCM 格式、宽高、stride）分桶；
- `maxFreePerClass` 控制每类空闲上限，默认 8；
- `acquire` 优先从该 desc 的 MPMC 指针空闲环复用，否则 `new MediaBuffer`；
- `release`（引用归零）时 `recycle`：`resetForReuse()` 后 `try_push` 回环；
- 空闲环满（`maxFreePerClass`）时直接 `delete`；
- 空闲环是 `mpmc_ring<MediaBuffer*>`，sequence cell 避免 ABA，release 不拿池锁；
- class 查找用 thread-local cache，仅格式变化/首次时拿控制面锁；
- `trim(n)` 释放多余空闲 buffer；池析构时释放全部空闲 buffer。

### 4.2 池销毁与在途 buffer

池用 `weak_ptr` 挂到 buffer：

```cpp
buffer->attachPool(weak_from_this());
```

- 池析构时删除空闲链表；
- 仍在使用的 buffer 只持有 `weak_ptr`；引用归零时 `lock()` 失败，走
  `delete this`，不会访问已销毁的池；
- 释放回调仍然执行（在 delete 之后），因此设备 slot 仍能归还。

### 4.3 resetForReuse

复用时清空：

- `pts/dts/duration/flags`；
- `captureUs`；
- `texture`；
- `releaseCallback`。

**不清空 `m_surface`**：池只服务 Host buffer；Device buffer 不进入池。
`m_data/m_planes` 保留，避免重新分配。

### 4.4 线程安全

- `acquire/recycle/trim/stats/freeCount` 内部有 mutex；
- `recycle` 在锁内决定放回/删除，锁外执行 `delete`；
- `acquire` 返回前完成统计更新；`BufferPtr` 的引用计数是独立的原子操作；
- 池的 `Desc` 比较只读，不修改 buffer 内容。

### 4.5 限制

- 只池化 Host；Device surface 的池化由 CUDA/NVMM/采集后端负责；
- 池不保证 `data()` 内容清零；复用后由生产者写入；
- 池不负责线程亲和性，跨线程 release 是允许的。

---

## 5. Surface（设备内存）

### 5.1 接口

```cpp
class Surface {
    virtual MemoryDomain domain() const;       // Host / Device
    virtual const char* backendName() const;   // "cuda"/"nvbufsurface"/"gl-egl"
    virtual void* nativeHandle() const;        // CUdeviceptr/NvBufSurface*/CUarray
    virtual int nativeFd() const;              // dmabuf，可选
    virtual size_t byteSize() const;
    virtual bool mapHost(uint8_t**, int*);     // 可选，仅映射
    virtual void unmapHost();
};
```

`Surface` 自身用 `shared_ptr` 管理；`MediaBuffer` 只持有 `Surface::Ptr`，
不拥有底层内存。设备 buffer 的 `clone()` 共享同一个 `Surface`。

### 5.2 CudaSurface

- `cudaMalloc` 分配，析构 `cudaFree`；
- `nativeHandle()` 是 `CUdeviceptr`（`void*`）；
- `copyFromHost/copyToHost/fill` 是**显式**拷贝，仅用于初始化/测试/验证；
- 没有 `mapHost`；设备 buffer 的 `data()` 恒为 `nullptr`；
- 需要 CUDA context；分配/拷贝/释放应在同一 CUDA context 下；
- 析构函数会 `cudaFree`，而 buffer 可能在任意线程释放；**不要先销毁 CUDA
  context 再释放设备帧**，否则 `cudaFree` 可能失败/泄漏。

### 5.3 NvBufSurface

- `NvBufSurface::wrap(native, bytes, fd, destroy)` 包装外部 surface；
- `destroy` 在最后一个 `shared_ptr` 释放时调用，通常做 `NvBufSurfaceDestroy`；
- 可选 `mapHost/unmapHost` 回调和 `syncForCpu`；
- 本库不包含 NVMM 头文件；Jetson 侧实现 `INvBufSurfaceBackend::create()` 即可；
- `destroy` 回调在最后一个 `shared_ptr` 释放的线程执行，回调实现必须线程安全，
  并保证调用时 NVMM/会话仍然有效。

### 5.4 GlTextureSurface（XComposite 采集）

```cpp
class GlTextureSurface : public Surface {
    void* cudaArray() const;   // 来自 CUDA-GL interop 的 CUarray
    uint32_t textureId() const;
    size_t byteSize() const;   // width * height * 4
};
```

- 它只是 GL FBO 纹理在 CUDA 侧的**视图**，不拥有 CUarray/GL 纹理；
- `nativeHandle()` 返回 `CUarray`，NVENC 以 `NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY`
  直接消费；
- 有效条件：
  1. 采集后端仍存活（CUDA-GL resource 已注册）；
  2. 对应 slot 仍处于 mapped（buffer 未释放、未 stop）；
  3. GL/CUDA context 仍然有效；
- 后端 `stop()` 会 unmap、unregister、删除 FBO/纹理并销毁 EGL context；
  此后外部持有的 `GlTextureSurface` 只剩“可释放”语义，**不能再编码/推理**；
- 不要在 `GlTextureSurface` 析构时做 GL/CUDA 清理；资源生命周期由采集后端负责。

### 5.5 mapHost

- 默认不支持；支持的后端可把设备地址映射到 CPU；
- `MediaBuffer::mapHost()` 只映射，不拷贝；
- 必须配对 `unmapHost()`；映射期间不要同时让 GPU 写同一块内存；
- `data()` 不会因为 mapHost 而永久改变；下次访问仍需 map。

---

## 6. TextureRef

`TextureRef` 是独立的 GL 纹理句柄，和 `Surface` 不互斥：

- `TextureRef(id, target, internalFormat, onRelease)`；
- 引用计数由 `shared_ptr<TextureRef>` 维护；
- `lock()/unlock()` 用 mutex 串行化同一纹理的多线程访问；
- 最后一个 `shared_ptr` 析构时执行 `onRelease(textureId)`；
- 创建者提前销毁底层纹理时调用 `onOwnerReleased()`：之后 `lock()` 失败，
  回调被清除；
- **`onRelease` 执行线程不确定**，不能假设有 GL context；需要上下文相关的
  删除时应由创建者显式 `onOwnerReleased()` 并自行清理。

`MediaBuffer` 析构/复用时 `m_texture.reset()`，因此纹理生命周期跟随 buffer
引用计数。`Surface` 和 `TextureRef` 同时存在时，节点应明确用哪一个
（NVENC 优先使用 `surface()`）。

---

## 7. clone / COW / 扇出

### 7.1 makeWritable

```cpp
BufferPtr makeWritable() {
    if (isWritable()) return share();      // 唯一引用：再加一个引用返回
    if (isDevice()) return BufferPtr();    // 设备内存无法 CPU 复制
    return clone();                        // Host：池/新分配 + memcpy
}
```

- `isWritable()`：`refCount() == 1`；
- 唯一引用时 `share()` 只增加引用，不拷贝；
- 设备 buffer 共享后没有 COW，调用者必须新建 surface 或让上游重新分配；
- Host COW 通过 `clone()` 完成，内容复制一次，之后独立。

### 7.2 clone

`MediaBuffer::clone()`：

- Device：`create(desc, m_surface)`，**共享 surface**（零拷贝）；
- Host：优先从原池 `acquire`，否则 `create`，然后 `memcpy`；
- 复制 `texture`、`pts/dts/duration/flags/captureUs`、`ownerToken`；
- 不复制 `releaseCallback`（回调属于原 buffer 的归还逻辑）。

`cloneVideoFrame()` / `cloneAudioFrame()` 对 buffer-backed 帧调用
`MediaBuffer::clone()`，并复制帧元数据。

### 7.3 图扇出

当前 `mediafilter_graph` 在扇出时仍调用 `cloneVideoFrame()`：

- Host 帧：每条分支深拷贝一次（语义独立，但成本是 0.06ms/1080p 量级）；
- Device 帧：共享 `Surface`，零拷贝；分支之间共享同一块设备内存，
  不要原地修改。

后续方向：图默认“不可变 + 引用共享”，只有声明可写的节点才 COW；这样 Host
扇出也不再复制。

---

## 8. 双缓冲工具：LatestFrameBuffer

通用生产者/消费者工具；当前 `AsyncVideoSourceFilter` 已改由 Graph Executor 的
source worker 直接调用 `produce()`，不再使用它：

```cpp
LatestFrameBuffer frames(2);
frames.publish(buffer);      // 满时丢最旧
BufferPtr b = frames.take(); // FIFO
```

- 容量默认 2；容量 0 按 1 处理；
- `publish(nullptr)` 被忽略；
- 满时 `pop_front()` 丢最旧并累加 `dropped`（live 语义，不阻塞生产者）；
- `latest()` 返回队尾最新帧（不取走）；
- `take()` 取队首 FIFO；`takeLatest()` 取队尾并丢弃更旧排队帧；
- `waitForFrame(timeoutMs)` 等待非空；
- `clear()` 清空队列，不重置统计；
- 只转移 `BufferPtr`，无像素拷贝；
- `captureUs` 跟随 buffer，`onProduce` 读取并写入帧元数据。

---

## 9. 采集 buffer 的生命周期（重点）

### 9.1 XShm

- 后端持有 `buffers` 个 `CudaSurface` slot；
- Executor 的 source worker 选空闲 slot，`cudaMemcpy2DAsync` +
  `cudaStreamSynchronize`；
- `MediaBuffer` 持有 `Surface::Ptr` 和 `ownerToken`；token 捕获
  `shared_ptr<Slot>`，最后一个 clone 释放时标记 `inUse=false`；
- 后端 stop 会销毁 stream/pinned/共享内存并清空 slot 表；已被外部持有的
  buffer 仍持有 surface slot，释放时只改原子标志，不再使用已销毁的 stream；
- 停止后这些 buffer 只可释放，不应继续编码（surface 本身可能仍有效，
  但采集链路已关闭）。

### 9.2 XComposite

- 后端持有 `buffers` 个 FBO/GL texture/CUDA-GL resource slot；
- 每帧：合成 → `glFinish` → `cuGraphicsMapResources` → `CUarray`；
- `GlTextureSurface` 只保存裸 `CUarray`；
- `ownerToken` 捕获 `shared_ptr<Slot>`，最后一个 clone 释放时标记
  `inUse=false`、`pendingUnmap=true`；
- 下一帧 source worker 在 GL context 下 `cuGraphicsUnmapResources`，再复用 slot；
- Executor 停止 source worker 前，worker 在当前 GL context 下调用
  `node->stopNode()`；`XCompositeCaptureBackend::stop()` 兜底
  unmap/unregister/删除 GL/EGL。

**停止后的约束**：

- 后端 stop 之后，外部仍持有的帧只能 `reset()`/析构；
- 不要调用 NVENC/推理去读它的 `GlTextureSurface`；
- 图 `stop()` 先停媒体驱动线程，再让 Executor 停 source worker（worker 在
  正确线程上停节点）；已经 emit 到外部的帧由调用者自行丢弃，不能假设编码
  节点一定先于采集源停止。

这是 `GlTextureSurface` 与 `CudaSurface` 最大的区别：`CudaSurface` 拥有
`cudaMalloc` 内存，`GlTextureSurface` 只是采集后端的瞬时视图。

---

## 10. 线程安全汇总

| 对象/操作 | 线程安全 | 说明 |
| --- | --- | --- |
| `MediaBuffer` 引用计数 | 是 | `atomic` |
| `MediaBuffer` 字段读写 | 否 | 发布前设置，发布后只读 |
| `BufferPtr` 拷贝/析构 | 是 | 依赖 `MediaBuffer` 原子计数 |
| `MediaBufferPool` | 是 | class map 控制面 mutex；空闲环/统计无锁 |
| `LatestFrameBuffer` | 是 | mutex + condition_variable |
| `TextureRef` | 是 | mutex；`lock/unlock` 非递归 |
| `Surface` 后端 | 否 | 由具体后端约定，通常要求同一 context/线程 |
| `graph_executor` | 是 | 线程表由 start/stop 串行化；source worker 各自独立 |
| XShm/XComposite slot | 是（状态原子） | GL/CUDA 调用固定在 source worker |
| `NvencEncoder` | 否 | open/encode/close 同一线程 |

---

## 11. 失败模式与检查清单

- **回调访问已释放 buffer**：禁止；回调只操作自己捕获的外部状态；
- **回调捕获裸 slot**：禁止；必须 `shared_ptr`，否则 stop 后悬空；
- **设备 buffer 扇出只依赖 releaseCallback**：禁止；clone 不复制回调，必须用
  `ownerToken` 把 slot 生命周期共享给所有 clone；
- **池析构后在途 buffer**：安全（weak_ptr 失效 → delete），但回调仍会执行；
- **设备 COW**：返回空；调用者必须新建 surface；
- **设备 buffer 调 `data()`**：返回 nullptr；应使用 `mapHost` 或 `nativeHandle`；
- **mapHost 未 unmap**：资源泄漏/同步错误；
- **GlTextureSurface 在后端 stop 后继续使用**：CUarray 已失效，必须丢弃；
- **TextureRef 回调里做 GL 删除**：线程/上下文不确定；用 `onOwnerReleased`；
- **多线程改 `pts`/`surface`**：数据竞争；发布前完成；
- **池 buffer 复用时残留 captureUs**：已清零；新帧重新 set；
- **clone 后误以为设备内存独立**：设备 clone 共享 surface，写会互相影响。

---

## 12. 测试与基准

测试文件：

| 文件 | 覆盖 |
| --- | --- |
| `test_buffer.cpp` | 引用计数、I420/NV12 平面、池复用/trim/并发、COW、captureUs/ownerToken 复制与复用清零、PictureRaw/PcmData 挂载、Host 深拷贝 |
| `test_texture_surface.cpp` | TextureRef 引用计数/释放回调/ownerReleased/并发 lock、NvBufSurface 包装/销毁、Mock NVMM 三段零拷贝、map/unmap、设备 clone 共享 surface |
| `test_async_frame_buffer.cpp` | FIFO/latest/takeLatest/drop-oldest/wait、并发无撕裂、统计守恒 |
| `test_async_source.cpp` | Executor source worker + 帧池、图内 `video.async_source`、停止后不再产帧 |
| `test_executor.cpp` | Executor 线程所有权、源 worker 数量、无线程节点、重启、输出背压 |
| `test_runtime.cpp` | RuntimePolicy、Clock、队列策略、throughput/playback、EOS、SPSC backend |
| `test_lockfree.cpp` | SPSC/MPMC RingBuffer、EdgeQueue、LatestSlot、压力测试 |
| `test_cuda_surface.cpp` | H2D/D2H 往返、设备内存多阶段零拷贝（CUDA 可用时） |
| `test_screen_nvenc.cpp` | 采集 slot/设备帧、XComposite 零拷贝编码计数、X11 预览节点 |

当前总计 **148 个用例**（CUDA+X11 开启）；关闭 CUDA 为 **138 个**（以构建输出为准）。

Sanitizer 范围：

- Buffer/池/图/双缓冲相关代码此前在 **CUDA 关闭**的 ASan/UBSan/TSan 构建下
  跑过：无泄漏、无 data race；
- Executor/source worker 与 XComposite/EGL/CUDA-GL 路径未单独做 sanitizer
  运行；其正确性由单元测试、端到端测试和手工回退测试覆盖。

基准（Release，12 核 VM，代表性数值）：

| 项目 | 结果 |
| --- | --- |
| 1080p `allocData` + free | 54.7 ns/帧 |
| 1080p 池 acquire/release | 47.1 ns/帧（稳态 allocations=1） |
| 1080p `cloneVideoFrame` | 0.064 ms/帧 |
| 1080p BufferPtr share | 3.3 ns/帧 |
| 1080p COW（共享后复制） | 0.061 ms/帧 |
| 1080p 4 分支深拷贝 | 0.325 ms/帧 |
| 1080p 4 分支引用共享 | 48.8 ns/帧 |
| 异步双缓冲 publish+take | 16.8 ns/对 |
| CUDA 4K 3 阶段零拷贝 | 9.7 ns/帧 |
| CUDA 4K host memcpy | 0.396 ms/帧 |
| CUDA 4K D2D memcpy | 0.004 ms/帧 |

复现：

```bash
./build-rel/mediafilter2_buffer_bench
```

---

## 13. 限制与后续

- Device COW 不支持；需要独立设备内容时重新分配/拷贝；
- 池只覆盖 Host；设备 surface 池由后端负责；
- 图扇出对 Host 仍深拷贝；计划改为不可变共享 + 显式 COW；
- `GlTextureSurface` 是瞬时视图，没有内建有效性标志；调用者必须遵守
  “后端停止后只释放”的约定（后续可加 valid 标志/租约）；
- `TextureRef` 只做引用计数/锁，不负责 GL 上下文创建/销毁；
- 没有跨进程共享内存/dmabuf 导出 API（Surface 已预留 `nativeFd`）。

---

## 14. 接口速查

| 类型 | 关键接口 |
| --- | --- |
| `BufferPtr` | 拷贝/移动、`get()`、`operator->`、`reset()` |
| `MediaBuffer` | `share/clone/makeWritable`、`data/plane/surface/texture`、`pts/dts/duration/flags`、`captureUs`、`ownerToken`、`setReleaseCallback` |
| `MediaBufferPool` | `create/acquire/acquireVideo/acquireAudio`、`trim`、`stats`、`freeCount` |
| `Surface` | `domain/backendName/nativeHandle/nativeFd/byteSize/mapHost/unmapHost` |
| `CudaSurface` | `create`、`copyFromHost/copyToHost/fill`、`nativeHandle` |
| `NvBufSurface` | `wrap(native,bytes,fd,destroy)`、`setMapFunctions` |
| `GlTextureSurface` | `cudaArray/textureId/byteSize` |
| `TextureRef` | `lock/unlock/onOwnerReleased`、`setReleaseCallback` |
| `LatestFrameBuffer` | `publish/latest/take/takeLatest/waitForFrame/clear/stats` |
| `PictureRaw/PcmData` | `attachBuffer`、`mediaBuffer`、`texture` |
