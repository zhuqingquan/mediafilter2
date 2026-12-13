/*
 * @file    cuda_surface.h
 * @brief   可选 CUDA device memory 后端（x86 + NVIDIA GPU）。
 *
 *          只在 CMake 找到 CUDA Toolkit 时编译（MEDIAFILTER2_WITH_CUDA）。
 *          它提供与 NvBufSurface 相同的「设备内存零拷贝」语义：
 *          解码/推理/编码节点通过 Surface::nativeHandle() 拿到 CUdeviceptr，
 *          全链路只传递 BufferPtr，不经过 CPU。
 *
 *          Jetson 上请改用 NvBufSurface 后端（见 nvbuf_surface.h）；
 *          两者的 MediaBuffer 接口完全一致。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_CUDA_SURFACE_H_
#define MEDIAFILTER2_BUFFER_CUDA_SURFACE_H_

#if defined(MEDIAFILTER2_WITH_CUDA)

#include <memory>
#include <string>

#include "mediafilter2/buffer/surface.h"

namespace zMedia
{

class CudaSurface : public Surface
{
public:
    using Ptr = std::shared_ptr<CudaSurface>;

    static Ptr create(int width, int height, E_PIXFMT pixfmt, std::string* error = nullptr);

    ~CudaSurface() override;

    const char* backendName() const override { return "cuda"; }
    void* nativeHandle() const override { return m_device; }
    size_t byteSize() const override { return m_bytes; }

    /// 显式 H2D 拷贝（仅用于初始化/测试；稳态链路不应调用）
    bool copyFromHost(const uint8_t* src, size_t bytes);
    /// 显式 D2H 拷贝（仅用于验证/显示；稳态链路不应调用）
    bool copyToHost(uint8_t* dst, size_t bytes) const;

    /// 设备端填充（模拟 GPU 节点处理）
    bool fill(uint8_t value);

    int width() const { return m_width; }
    int height() const { return m_height; }
    E_PIXFMT pixfmt() const { return m_pixfmt; }

private:
    CudaSurface(void* device, size_t bytes, int width, int height, E_PIXFMT pixfmt);

    void*   m_device = nullptr;
    size_t  m_bytes = 0;
    int     m_width = 0;
    int     m_height = 0;
    E_PIXFMT m_pixfmt = PIXFMT_E_NONE;
};

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_CUDA

#endif // MEDIAFILTER2_BUFFER_CUDA_SURFACE_H_
