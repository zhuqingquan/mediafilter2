/*
 * @file    nvbuf_surface.h
 * @brief   NvBufSurface 的零拷贝封装 + 后端适配。
 *
 *          - NvBufSurface::wrap()：把一个已经创建好的 NvBufSurface* 包装成
 *            Surface，引用计数为 shared_ptr，最后一个引用释放时调用 destroy；
 *          - INvBufSurfaceBackend：由 Jetson 侧实现 create()，内部调用
 *            NvBufSurfaceCreate，并用 NvBufSurface::wrap() 返回；
 *          - 本库不直接依赖 nvbufsurface.h，保证在无 NVMM 的平台也能编译。
 *
 *          Jetson 典型用法：
 *
 *              class JetsonNvBufBackend : public INvBufSurfaceBackend { ... };
 *              auto surface = backend->create(desc, &error);
 *              auto buffer  = MediaBuffer::create(videoDesc, surface);
 *              // 解码 → 推理 → 编码 全链路只传 BufferPtr，nativeHandle()
 *              // 始终是同一个 NvBufSurface*，CPU 不参与拷贝。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_NVBUF_SURFACE_H_
#define MEDIAFILTER2_BUFFER_NVBUF_SURFACE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>

#include "mediafilter2/buffer/surface.h"

namespace zMedia
{

class NvBufSurface : public Surface
{
public:
    using Ptr = std::shared_ptr<NvBufSurface>;
    using DestroyFn = std::function<void(void*)>;

    /**
     * @brief 包装一个外部创建好的 NvBufSurface。
     * @param native   NvBufSurface*（以 void* 传递，避免头文件依赖）
     * @param bytes    该 surface 的字节数（用于统计/校验）
     * @param fd       可选 dmabuf fd
     * @param destroy  最后一个引用释放时的销毁函数（通常调用 NvBufSurfaceDestroy）
     */
    static Ptr wrap(void* native, size_t bytes, int fd = -1, DestroyFn destroy = DestroyFn());

    ~NvBufSurface() override;

    const char* backendName() const override { return "nvbufsurface"; }
    void* nativeHandle() const override { return m_native; }
    int nativeFd() const override { return m_fd; }
    size_t byteSize() const override { return m_bytes; }

    /// 由真实 backend 在需要时设置映射/同步回调（可选）
    void setMapFunctions(std::function<bool(void*, uint8_t**, int*)> mapFn,
                         std::function<void(void*)> unmapFn,
                         std::function<void(void*)> syncForCpuFn = {});

    bool mapHost(uint8_t** data, int* stride) override;
    void unmapHost() override;

private:
    NvBufSurface(void* native, size_t bytes, int fd, DestroyFn destroy);

    void* m_native = nullptr;
    size_t m_bytes = 0;
    int m_fd = -1;
    DestroyFn m_destroy;

    std::function<bool(void*, uint8_t**, int*)> m_mapFn;
    std::function<void(void*)> m_unmapFn;
    std::function<void(void*)> m_syncForCpuFn;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_NVBUF_SURFACE_H_
