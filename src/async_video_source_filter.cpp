/*
 * @file    async_video_source_filter.cpp
 * @brief   AsyncVideoSourceFilter 实现（由 Executor worker 驱动）。
 */
#include "mediafilter2/filters/async_video_source_filter.h"

#include <algorithm>
#include <cstring>
#include <utility>

namespace zMedia
{
namespace
{
constexpr int kMinFps = 1;
constexpr int kMaxFps = 1000;
}

AsyncVideoSourceFilter::AsyncVideoSourceFilter(std::string id, int width, int height, int fps,
                                               int64_t maxFrames, size_t poolSize,
                                               size_t /*bufferCapacity*/, size_t inputCapacity,
                                               size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_pool(MediaBufferPool::create(poolSize))
    , m_width(width > 0 ? width : 320)
    , m_height(height > 0 ? height : 240)
    , m_fps(std::min(std::max(fps, kMinFps), kMaxFps))
    , m_maxFrames(maxFrames > 0 ? maxFrames : 0)
{
}

AsyncVideoSourceFilter::~AsyncVideoSourceFilter()
{
    onStop();
}

void AsyncVideoSourceFilter::onStart()
{
    m_running.store(true, std::memory_order_release);
    m_frameIndex.store(0, std::memory_order_relaxed);
    m_published.store(0, std::memory_order_relaxed);
    m_startTime = std::chrono::steady_clock::now();
}

void AsyncVideoSourceFilter::onStop()
{
    m_running.store(false, std::memory_order_release);
}

void AsyncVideoSourceFilter::onFlush()
{
}

int64_t AsyncVideoSourceFilter::elapsedMicros() const
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now() - m_startTime)
        .count();
}

void AsyncVideoSourceFilter::fillFrame(MediaBuffer& buffer, int64_t index)
{
    const PICTURE_FORMAT& format = buffer.videoFormat();
    const int width = format.w;
    const int height = format.h;

    uint8_t* base = buffer.data();
    if (base == nullptr)
        return;

    const MediaBuffer::Plane& yPlane = buffer.plane(0);
    const MediaBuffer::Plane& uPlane = buffer.plane(1);
    const MediaBuffer::Plane& vPlane = buffer.plane(2);

    const int barWidth = std::max(1, width / 8);
    const int barX = static_cast<int>((index * 4) % std::max(1, width));

    for (int y = 0; y < height; ++y)
    {
        uint8_t* row = yPlane.data + static_cast<size_t>(y) * yPlane.stride;
        for (int x = 0; x < width; ++x)
        {
            int value = (width > 1) ? 32 + x * 160 / (width - 1) : 32;
            if (x >= barX && x < barX + barWidth)
                value = 235;
            row[x] = static_cast<uint8_t>(std::clamp(value, 0, 255));
        }
    }

    if (uPlane.data != nullptr)
        std::memset(uPlane.data, 128, static_cast<size_t>(uPlane.stride) * uPlane.height);
    if (vPlane.data != nullptr)
        std::memset(vPlane.data, 128, static_cast<size_t>(vPlane.stride) * vPlane.height);
}

int AsyncVideoSourceFilter::onProduce(output_sink& out)
{
    if (!m_running.load(std::memory_order_acquire))
        return MF_ERR_EMPTY;

    const int64_t index = m_frameIndex.load(std::memory_order_relaxed);
    if (m_maxFrames > 0 && index >= m_maxFrames)
        return MF_ERR_EMPTY;

    BufferPtr buffer = m_pool->acquireVideo(PICTURE_FORMAT(m_width, m_height, PIXFMT_E_I420));
    if (!buffer)
        return MF_ERR_UNKNOWN;

    fillFrame(*buffer, index);
    buffer->setPts(elapsedMicros());
    buffer->setDuration(1000000 / m_fps);

    auto picture = std::make_shared<PictureRaw>();
    if (!picture->attachBuffer(buffer))
        return MF_ERR_UNKNOWN;

    auto frame = std::make_shared<VideoData>(picture);
    const int result = out.emit(std::move(frame));
    if (result == MF_SUCCESS)
    {
        m_frameIndex.store(index + 1, std::memory_order_relaxed);
        m_published.fetch_add(1, std::memory_order_relaxed);
    }
    return result;
}

} // namespace zMedia
