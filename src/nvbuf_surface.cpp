/*
 * @file    nvbuf_surface.cpp
 * @brief   NvBufSurface 包装实现（不依赖 NVMM 头文件）。
 */
#include "mediafilter2/buffer/nvbuf_surface.h"

#include <utility>

namespace zMedia
{

NvBufSurface::NvBufSurface(void* native, size_t bytes, int fd, DestroyFn destroy)
    : m_native(native)
    , m_bytes(bytes)
    , m_fd(fd)
    , m_destroy(std::move(destroy))
{
}

NvBufSurface::~NvBufSurface()
{
    if (m_destroy && m_native != nullptr)
        m_destroy(m_native);
}

NvBufSurface::Ptr NvBufSurface::wrap(void* native, size_t bytes, int fd, DestroyFn destroy)
{
    if (native == nullptr || bytes == 0)
        return Ptr();
    return Ptr(new NvBufSurface(native, bytes, fd, std::move(destroy)));
}

void NvBufSurface::setMapFunctions(std::function<bool(void*, uint8_t**, int*)> mapFn,
                                   std::function<void(void*)> unmapFn,
                                   std::function<void(void*)> syncForCpuFn)
{
    m_mapFn = std::move(mapFn);
    m_unmapFn = std::move(unmapFn);
    m_syncForCpuFn = std::move(syncForCpuFn);
}

bool NvBufSurface::mapHost(uint8_t** data, int* stride)
{
    if (!m_mapFn || m_native == nullptr)
        return false;

    if (m_syncForCpuFn)
        m_syncForCpuFn(m_native);

    return m_mapFn(m_native, data, stride);
}

void NvBufSurface::unmapHost()
{
    if (m_unmapFn && m_native != nullptr)
        m_unmapFn(m_native);
}

} // namespace zMedia
