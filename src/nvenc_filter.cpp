/*
 * @file    nvenc_filter.cpp
 * @brief   NVENC 编码节点实现。
 */
#include "mediafilter2/filters/nvenc_filter.h"

#if defined(MEDIAFILTER2_WITH_CUDA)

#include <algorithm>
#include <utility>
#include <vector>

#include "mediafilter2/avcommon/fourcc.h"
#include "mediafilter2/buffer/gl_texture_surface.h"

namespace zMedia
{

NvencFilter::NvencFilter(std::string id, int fps, int bitrateKbps, int gopLength, int width,
                         int height, size_t inputCapacity, size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_fps(fps > 0 ? fps : 30)
    , m_bitrateKbps(bitrateKbps)
    , m_gopLength(gopLength > 0 ? gopLength : 60)
    , m_width(width > 0 ? width : 0)
    , m_height(height > 0 ? height : 0)
{
}

NvencFilter::~NvencFilter()
{
    onStop();
}

bool NvencFilter::requestKeyframe()
{
    m_keyframeRequested.store(true, std::memory_order_release);
    return true;
}

void NvencFilter::setError(const std::string& error)
{
    std::lock_guard<std::mutex> lock(m_errorMutex);
    m_error = error;
}

std::string NvencFilter::lastError() const
{
    std::lock_guard<std::mutex> lock(m_errorMutex);
    return m_error;
}

bool NvencFilter::ensureOpen(const PICTURE_FORMAT& format)
{
    if (m_encoder.isOpen())
    {
        if (format.w != m_width || format.h != m_height)
        {
            setError("input size changed while encoder is open");
            return false;
        }
        return true;
    }

    const int width = m_width > 0 ? m_width : format.w;
    const int height = m_height > 0 ? m_height : format.h;
    if (width <= 0 || height <= 0)
    {
        setError("invalid encoder dimensions");
        return false;
    }

    NvencEncoder::Config config;
    config.width = width;
    config.height = height;
    config.fps = m_fps;
    config.bitrateKbps = m_bitrateKbps;
    config.gopLength = m_gopLength;

    std::string error;
    if (!m_encoder.open(config, &error))
    {
        setError(error);
        return false;
    }

    m_width = width;
    m_height = height;
    setError(std::string());
    return true;
}

int NvencFilter::onProcess(frame_ptr in, output_sink& out)
{
    const auto raw = in->getRawData();
    if (!raw)
        return out.emit(std::move(in));  // 纯码流帧直接透传

    const PICTURE_FORMAT& format = raw->format();
    if (!ensureOpen(format))
        return MF_ERR_UNSUPPORTED;

    const BufferPtr& buffer = raw->mediaBuffer();
    const int64_t pts = raw->timestamp();
    const bool keyframe = (m_frameIndex == 0)
                          || (m_gopLength > 0 && (m_frameIndex % m_gopLength) == 0)
                          || m_keyframeRequested.exchange(false, std::memory_order_acq_rel);

    std::vector<uint8_t> bitstream;
    std::string error;
    bool encoded = false;
    bool usedCudaArray = false;

    if (buffer && buffer->isDevice() && buffer->surface())
    {
        void* devicePtr = buffer->surface()->nativeHandle();
        if (devicePtr == nullptr)
        {
            setError("device buffer has no native handle");
            return MF_ERR_UNKNOWN;
        }

        // GL/EGL 纹理通过 CUDA-GL interop 映射成 CUarray，走 CUDAARRAY 输入
        if (auto* textureSurface = dynamic_cast<GlTextureSurface*>(buffer->surface().get()))
        {
            usedCudaArray = true;
            const uint32_t pitch = format.y_stride > 0
                                       ? static_cast<uint32_t>(format.y_stride)
                                       : static_cast<uint32_t>(format.w) * 4u;
            if (format.ePixfmt == PIXFMT_E_NV12)
            {
                encoded = m_encoder.encodeCudaArray(textureSurface->cudaArray(), pitch, format.w,
                                                    format.h, NvencBufferFormat::Nv12, pts,
                                                    keyframe, bitstream, &error);
            }
            else if (format.ePixfmt == PIXFMT_E_BGRX || format.ePixfmt == PIXFMT_E_BGRA)
            {
                encoded = m_encoder.encodeCudaArray(textureSurface->cudaArray(), pitch, format.w,
                                                    format.h, NvencBufferFormat::Argb, pts,
                                                    keyframe, bitstream, &error);
            }
            else
            {
                error = "unsupported GL texture pixel format for NVENC";
            }
        }
        else if (format.ePixfmt == PIXFMT_E_NV12)
        {
            const uint32_t pitch = format.y_stride > 0
                                       ? static_cast<uint32_t>(format.y_stride)
                                       : static_cast<uint32_t>(format.w);
            encoded = m_encoder.encodeDeviceBuffer(devicePtr, pitch, format.w, format.h,
                                                   NvencBufferFormat::Nv12, pts, keyframe,
                                                   bitstream, &error);
        }
        else if (format.ePixfmt == PIXFMT_E_BGRX || format.ePixfmt == PIXFMT_E_BGRA)
        {
            const uint32_t pitch = format.y_stride > 0
                                       ? static_cast<uint32_t>(format.y_stride)
                                       : static_cast<uint32_t>(format.w) * 4u;
            encoded = m_encoder.encodeDeviceBuffer(devicePtr, pitch, format.w, format.h,
                                                   NvencBufferFormat::Argb, pts, keyframe,
                                                   bitstream, &error);
        }
        else
        {
            error = "unsupported device pixel format for NVENC";
        }
    }
    else if (format.ePixfmt == PIXFMT_E_NV12)
    {
        const uint8_t* data = buffer ? buffer->data() : raw->data();
        const int pitch = format.y_stride > 0 ? format.y_stride : format.w;
        encoded = m_encoder.encodeHostNv12(data, pitch, format.w, format.h, pts, keyframe,
                                           bitstream, &error);
    }
    else
    {
        error = "unsupported host pixel format for NVENC (need NV12 or device BGRX/BGRA)";
    }

    if (!encoded)
    {
        setError(error.empty() ? "NVENC encode failed" : error);
        return MF_ERR_UNKNOWN;
    }

    auto codec = std::make_shared<PictureCodec>(
        FOURCC_H264, keyframe ? Frame_IDR : Frame_P, bitstream.data(), bitstream.size());
    codec->setPts(pts);
    codec->setDts(pts);

    auto output = std::make_shared<VideoData>(codec);
    output->setMetaData(in->getMetaData());

    m_frameIndex += 1;
    if (usedCudaArray)
        m_cudaArrayFrames.fetch_add(1, std::memory_order_relaxed);
    setError(std::string());
    return out.emit(std::move(output));
}

void NvencFilter::onStop()
{
    m_encoder.close();
}

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_CUDA
