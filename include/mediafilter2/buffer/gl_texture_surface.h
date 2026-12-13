/*
 * @file    gl_texture_surface.h
 * @brief   GL 纹理 / CUDA array 形式的设备 surface（XComposite 零拷贝采集输出）。
 *
 *          XComposite 采集把窗口 pixmap 通过 EGLImage 绑定为 GL 纹理，再合成到
 *          内部 FBO；该 FBO 纹理经 CUDA-GL interop 注册后，每帧 map 得到 CUarray，
 *          直接作为 NVENC 的 NV_ENC_INPUT_RESOURCE_TYPE_CUDAARRAY 输入。
 *
 *          整个路径：窗口 pixmap -> EGLImage -> GL 纹理 -> FBO -> CUarray -> NVENC，
 *          CPU 不参与任何像素拷贝。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_GL_TEXTURE_SURFACE_H_
#define MEDIAFILTER2_BUFFER_GL_TEXTURE_SURFACE_H_

#include <cstddef>
#include <cstdint>
#include <memory>

#include "mediafilter2/buffer/surface.h"

namespace zMedia
{

class GlTextureSurface : public Surface
{
public:
    using Ptr = std::shared_ptr<GlTextureSurface>;

    GlTextureSurface(void* cudaArray, size_t bytes, int width, int height, uint32_t textureId)
        : m_cudaArray(cudaArray)
        , m_bytes(bytes)
        , m_width(width)
        , m_height(height)
        , m_textureId(textureId)
    {
    }

    const char* backendName() const override { return "gl-egl"; }
    void* nativeHandle() const override { return m_cudaArray; }
    size_t byteSize() const override { return m_bytes; }

    void* cudaArray() const { return m_cudaArray; }
    uint32_t textureId() const { return m_textureId; }
    int width() const { return m_width; }
    int height() const { return m_height; }

private:
    void* m_cudaArray = nullptr;
    size_t m_bytes = 0;
    int m_width = 0;
    int m_height = 0;
    uint32_t m_textureId = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_GL_TEXTURE_SURFACE_H_
