/*
 * @file    surface.h
 * @brief   设备内存抽象（零拷贝的基础）。
 *
 *          一个 Surface 表示一块「不在 CPU 堆上、需要外部后端管理」的内存，
 *          例如：
 *            - NvBufSurface（Jetson NVMM，解码/推理/编码共用）；
 *            - CUDA device memory（x86 + NVIDIA GPU）；
 *            - VAAPI surface / dmabuf / GL texture。
 *
 *          约定：
 *            - Surface 自身通过 shared_ptr 管理生命周期；
 *            - 通过 nativeHandle() 暴露后端原生句柄，交给硬件节点使用；
 *            - 默认不可 map 到主机地址；只有明确支持的后端才实现 mapHost()；
 *            - 任何「跨节点传递」只做 shared_ptr 拷贝，不做内存拷贝。
 *
 *          真正的 NVMM 后端只需要实现 INvBufSurfaceBackend，
 *          内部调用 NvBufSurfaceCreate/NvBufSurfaceDestroy 即可，
 *          与本库其余部分零耦合。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_SURFACE_H_
#define MEDIAFILTER2_BUFFER_SURFACE_H_

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "mediafilter2/avcommon/video_format.h"

namespace zMedia
{

enum class MemoryDomain
{
    Host = 0,   ///< 普通主机内存（CPU 可读写）
    Device,     ///< 设备内存（GPU/NVMM/dmabuf），CPU 默认不可直接访问
};

class Surface
{
public:
    using Ptr = std::shared_ptr<Surface>;

    virtual ~Surface() = default;

    virtual MemoryDomain domain() const { return MemoryDomain::Device; }

    /// 后端名称，便于日志/统计（"cuda" / "nvbufsurface" / "dmabuf" ...）
    virtual const char* backendName() const = 0;

    /// 后端原生句柄：CUdeviceptr / NvBufSurface* / EGLImage / dmabuf fd ...
    virtual void* nativeHandle() const = 0;

    /// 部分后端同时提供 fd（dmabuf），没有则返回 -1
    virtual int nativeFd() const { return -1; }

    /// 这块 surface 至少应容纳的字节数
    virtual size_t byteSize() const = 0;

    /**
     * @brief 把设备内存映射为 CPU 可访问地址（可选能力）。
     *        默认不支持；即使支持，映射本身也不等于拷贝，调用者负责 unmap。
     */
    virtual bool mapHost(uint8_t** /*data*/, int* /*stride*/) { return false; }

    virtual void unmapHost() {}
};

/**
 * @brief NvBufSurface 描述（字段对应 NvBufSurfaceCreateParams 的常用部分）。
 */
struct NvBufSurfaceDesc
{
    int      width       = 0;
    int      height      = 0;
    E_PIXFMT pixfmt      = PIXFMT_E_NONE;
    uint32_t memType     = 0;   ///< NVBUF_MEM_CUDA_DEVICE 等
    uint32_t colorFormat = 0;   ///< NvBufSurfaceColorFormat
    int      batchSize   = 1;
};

/**
 * @brief NVMM 后端接口。Jetson 上实现本接口即可把 NvBufSurface 接入本库。
 */
class INvBufSurfaceBackend
{
public:
    virtual ~INvBufSurfaceBackend() = default;
    virtual const char* name() const = 0;
    virtual Surface::Ptr create(const NvBufSurfaceDesc& desc, std::string* error) = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_SURFACE_H_
