/*
 * @file    media_buffer.cpp
 * @brief   MediaBuffer / BufferPtr 实现。
 */
#include "mediafilter2/buffer/media_buffer.h"

#include <algorithm>
#include <cstdlib>
#include <cstring>

#if defined(_WIN32)
#include <malloc.h>
#endif

#include "mediafilter2/buffer/buffer_pool.h"

namespace zMedia
{
namespace
{

void* allocateAligned(size_t bytes)
{
    const size_t aligned = AlignTo<size_t>(bytes, 64);
#if defined(_WIN32)
    return _aligned_malloc(aligned, 64);
#else
    void* pointer = nullptr;
    if (posix_memalign(&pointer, 64, aligned) != 0)
        return nullptr;
    return pointer;
#endif
}

void freeAligned(void* pointer)
{
#if defined(_WIN32)
    _aligned_free(pointer);
#else
    std::free(pointer);
#endif
}

} // namespace

// ---------------------------------------------------------------------------
// Desc
// ---------------------------------------------------------------------------

bool MediaBuffer::Desc::valid() const
{
    if (type == Type::Video)
        return video.isValid();
    if (type == Type::Audio)
        return audio.isValid() && payloadSize > 0;
    return false;
}

size_t MediaBuffer::Desc::byteSize() const
{
    if (type == Type::Video)
        return GetPictureSize(video);
    if (type == Type::Audio)
        return payloadSize;
    return 0;
}

bool MediaBuffer::Desc::operator<(const Desc& other) const
{
    if (type != other.type)
        return static_cast<int>(type) < static_cast<int>(other.type);

    if (type == Type::Video)
    {
        if (video.w != other.video.w) return video.w < other.video.w;
        if (video.h != other.video.h) return video.h < other.video.h;
        if (video.ePixfmt != other.video.ePixfmt) return video.ePixfmt < other.video.ePixfmt;
        if (video.y_stride != other.video.y_stride) return video.y_stride < other.video.y_stride;
        if (video.u_stride != other.video.u_stride) return video.u_stride < other.video.u_stride;
        if (video.v_stride != other.video.v_stride) return video.v_stride < other.video.v_stride;
        return video.a_stride < other.video.a_stride;
    }

    if (type == Type::Audio)
    {
        if (audio.channel != other.audio.channel) return audio.channel < other.audio.channel;
        if (audio.samplerate != other.audio.samplerate) return audio.samplerate < other.audio.samplerate;
        if (audio.pcmfmt != other.audio.pcmfmt) return audio.pcmfmt < other.audio.pcmfmt;
        if (audio.bitsPerSample != other.audio.bitsPerSample)
            return audio.bitsPerSample < other.audio.bitsPerSample;
        if (audio.isPlanar != other.audio.isPlanar) return audio.isPlanar < other.audio.isPlanar;
        return payloadSize < other.payloadSize;
    }

    return false;
}

bool MediaBuffer::Desc::operator==(const Desc& other) const
{
    return !(*this < other) && !(other < *this);
}

// ---------------------------------------------------------------------------
// 生命周期
// ---------------------------------------------------------------------------

MediaBuffer::MediaBuffer(const Desc& desc, const Surface::Ptr& surface)
    : m_desc(desc), m_surface(surface)
{
    if (m_surface)
    {
        m_domain = m_surface->domain();
        m_bytes = m_surface->byteSize();
    }
    else if (allocateHost())
    {
        m_domain = MemoryDomain::Host;
    }
}

MediaBuffer::~MediaBuffer()
{
    releaseResources();
}

bool MediaBuffer::allocateHost()
{
    const size_t bytes = m_desc.byteSize();
    if (bytes == 0)
        return false;

    m_data = static_cast<uint8_t*>(allocateAligned(bytes));
    if (m_data == nullptr)
        return false;

    m_bytes = bytes;
    m_ownsData = true;
    buildPlanes();
    return true;
}

void MediaBuffer::buildPlanes()
{
    m_planes.clear();
    if (m_data == nullptr)
        return;

    if (m_desc.isAudio())
    {
        Plane plane;
        plane.data = m_data;
        plane.size = m_bytes;
        plane.stride = m_desc.audio.bytesPerFrame();
        plane.width = 0;
        plane.height = 0;
        m_planes.push_back(plane);
        return;
    }

    const PICTURE_FORMAT& format = m_desc.video;
    const int width = format.w;
    const int height = format.h;
    const int chromaWidth = ChromaWidth(width);
    const int chromaHeight = ChromaHeight(height);

    const size_t ySize = static_cast<size_t>(format.y_stride) * height;
    const size_t uSize = static_cast<size_t>(format.u_stride) * chromaHeight;
    const size_t vSize = static_cast<size_t>(format.v_stride) * chromaHeight;

    switch (format.ePixfmt)
    {
    case PIXFMT_E_I420:
        m_planes.push_back(Plane{m_data, ySize, format.y_stride, width, height});
        m_planes.push_back(Plane{m_data + ySize, uSize, format.u_stride, chromaWidth, chromaHeight});
        m_planes.push_back(Plane{m_data + ySize + uSize, vSize, format.v_stride, chromaWidth, chromaHeight});
        break;

    case PIXFMT_E_YV12:
        // yyyy vv uu
        m_planes.push_back(Plane{m_data, ySize, format.y_stride, width, height});
        m_planes.push_back(Plane{m_data + ySize, vSize, format.v_stride, chromaWidth, chromaHeight});
        m_planes.push_back(Plane{m_data + ySize + vSize, uSize, format.u_stride, chromaWidth, chromaHeight});
        break;

    case PIXFMT_E_NV12:
        // yyyy uvuv
        m_planes.push_back(Plane{m_data, ySize, format.y_stride, width, height});
        m_planes.push_back(Plane{m_data + ySize, uSize, format.u_stride, chromaWidth, chromaHeight});
        break;

    default:
        m_planes.push_back(Plane{m_data, ySize, format.y_stride, width, height});
        break;
    }
}

void MediaBuffer::releaseResources()
{
    if (m_ownsData && m_data != nullptr)
        freeAligned(m_data);

    m_data = nullptr;
    m_bytes = 0;
    m_ownsData = false;
    m_planes.clear();
    m_ownerToken.reset();
    m_texture.reset();
    m_surface.reset();
}

void MediaBuffer::resetForReuse()
{
    m_pts = 0;
    m_dts = 0;
    m_duration = 0;
    m_flags = 0;
    m_captureUs = 0;
    m_ownerToken.reset();
    m_texture.reset();
    m_releaseCallback = nullptr;
}

void MediaBuffer::addRef() const noexcept
{
    m_refCount.fetch_add(1, std::memory_order_relaxed);
}

void MediaBuffer::release() const
{
    if (m_refCount.fetch_sub(1, std::memory_order_acq_rel) == 1)
    {
        ReleaseCallback callback;
        callback.swap(m_releaseCallback);

        if (auto pool = m_pool.lock())
        {
            pool->recycle(const_cast<MediaBuffer*>(this));
        }
        else
        {
            delete this;
        }

        if (callback)
            callback();
    }
}

void MediaBuffer::setReleaseCallback(ReleaseCallback callback)
{
    m_releaseCallback = std::move(callback);
}

// ---------------------------------------------------------------------------
// 访问
// ---------------------------------------------------------------------------

MemoryDomain MediaBuffer::domain() const noexcept
{
    if (m_surface)
        return m_surface->domain();
    return MemoryDomain::Host;
}

bool MediaBuffer::isValid() const noexcept
{
    if (!m_desc.valid())
        return false;
    if (m_surface)
        return m_surface->byteSize() > 0;
    return m_data != nullptr;
}

size_t MediaBuffer::size() const noexcept
{
    return m_bytes;
}

uint8_t* MediaBuffer::data() noexcept
{
    return m_data;
}

const uint8_t* MediaBuffer::data() const noexcept
{
    return m_data;
}

const MediaBuffer::Plane& MediaBuffer::plane(int index) const
{
    static const Plane kEmpty;
    if (index < 0 || index >= static_cast<int>(m_planes.size()))
        return kEmpty;
    return m_planes[static_cast<size_t>(index)];
}

bool MediaBuffer::mapHost(uint8_t** data, int* stride)
{
    if (m_data != nullptr)
    {
        if (data)
            *data = m_data;
        if (stride)
            *stride = m_planes.empty() ? 0 : m_planes.front().stride;
        return true;
    }

    if (m_surface)
        return m_surface->mapHost(data, stride);

    return false;
}

void MediaBuffer::unmapHost()
{
    if (m_surface)
        m_surface->unmapHost();
}

void MediaBuffer::setSurface(const Surface::Ptr& surface)
{
    if (m_ownsData && m_data != nullptr)
    {
        freeAligned(m_data);
        m_data = nullptr;
        m_ownsData = false;
    }

    m_surface = surface;
    m_planes.clear();

    if (m_surface)
    {
        m_domain = m_surface->domain();
        m_bytes = m_surface->byteSize();
    }
    else
    {
        m_domain = MemoryDomain::Host;
        m_bytes = 0;
        allocateHost();
    }
}

void MediaBuffer::setTexture(const TextureRef::Ptr& texture)
{
    m_texture = texture;
}

// ---------------------------------------------------------------------------
// 共享 / 复制 / COW
// ---------------------------------------------------------------------------

BufferPtr MediaBuffer::share()
{
    return BufferPtr(this);
}

BufferPtr MediaBuffer::clone() const
{
    BufferPtr copy;

    if (m_surface)
    {
        copy = create(m_desc, m_surface);
    }
    else
    {
        auto pool = m_pool.lock();
        copy = pool ? pool->acquire(m_desc) : create(m_desc);
        if (!copy || copy->data() == nullptr || m_data == nullptr)
            return BufferPtr();
        std::memcpy(copy->data(), m_data, std::min(m_bytes, copy->size()));
    }

    if (m_texture)
        copy->setTexture(m_texture);

    copy->setPts(m_pts);
    copy->setDts(m_dts);
    copy->setDuration(m_duration);
    copy->setFlags(m_flags);
    copy->setCaptureUs(m_captureUs);
    copy->setOwnerToken(m_ownerToken);
    return copy;
}

BufferPtr MediaBuffer::makeWritable()
{
    if (isWritable())
        return share();

    if (isDevice())
        return BufferPtr();  // 设备内存无法在 CPU 侧复制

    return clone();
}

// ---------------------------------------------------------------------------
// 创建
// ---------------------------------------------------------------------------

BufferPtr MediaBuffer::create(const Desc& desc)
{
    if (!desc.valid())
        return BufferPtr();

    auto* buffer = new MediaBuffer(desc);
    if (!buffer->isValid())
    {
        delete buffer;
        return BufferPtr();
    }
    return BufferPtr(buffer);
}

BufferPtr MediaBuffer::create(const Desc& desc, const Surface::Ptr& surface)
{
    if (!desc.valid() || !surface)
        return BufferPtr();

    auto* buffer = new MediaBuffer(desc, surface);
    if (!buffer->isValid())
    {
        delete buffer;
        return BufferPtr();
    }
    return BufferPtr(buffer);
}

} // namespace zMedia
