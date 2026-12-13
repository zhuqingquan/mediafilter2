/*
 * @file    cuda_surface.cpp
 * @brief   CUDA device memory 后端实现（可选）。
 */
#include "mediafilter2/buffer/cuda_surface.h"

#if defined(MEDIAFILTER2_WITH_CUDA)

#include <cuda_runtime_api.h>

#include <algorithm>
#include <string>

namespace zMedia
{

CudaSurface::CudaSurface(void* device, size_t bytes, int width, int height, E_PIXFMT pixfmt)
    : m_device(device)
    , m_bytes(bytes)
    , m_width(width)
    , m_height(height)
    , m_pixfmt(pixfmt)
{
}

CudaSurface::~CudaSurface()
{
    if (m_device != nullptr)
    {
        cudaFree(m_device);
        m_device = nullptr;
    }
}

CudaSurface::Ptr CudaSurface::create(int width, int height, E_PIXFMT pixfmt, std::string* error)
{
    const PICTURE_FORMAT format(width, height, pixfmt);
    if (!format.isValid())
    {
        if (error != nullptr)
            *error = "CudaSurface: invalid picture format";
        return Ptr();
    }

    const size_t bytes = GetPictureSize(format);
    void* device = nullptr;
    const cudaError_t result = cudaMalloc(&device, bytes);
    if (result != cudaSuccess)
    {
        if (error != nullptr)
            *error = std::string("cudaMalloc failed: ") + cudaGetErrorString(result);
        return Ptr();
    }

    return Ptr(new CudaSurface(device, bytes, width, height, pixfmt));
}

bool CudaSurface::copyFromHost(const uint8_t* source, size_t bytes)
{
    if (m_device == nullptr || source == nullptr || bytes == 0 || bytes > m_bytes)
        return false;
    return cudaMemcpy(m_device, source, bytes, cudaMemcpyHostToDevice) == cudaSuccess;
}

bool CudaSurface::copyToHost(uint8_t* destination, size_t bytes) const
{
    if (m_device == nullptr || destination == nullptr || bytes == 0 || bytes > m_bytes)
        return false;
    return cudaMemcpy(destination, m_device, bytes, cudaMemcpyDeviceToHost) == cudaSuccess;
}

bool CudaSurface::fill(uint8_t value)
{
    if (m_device == nullptr)
        return false;
    return cudaMemset(m_device, value, m_bytes) == cudaSuccess;
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_CUDA
