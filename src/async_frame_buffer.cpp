/*
 * @file    async_frame_buffer.cpp
 * @brief   LatestFrameBuffer 实现。
 */
#include "mediafilter2/buffer/async_frame_buffer.h"

#include <chrono>
#include <utility>

namespace zMedia
{

LatestFrameBuffer::LatestFrameBuffer(size_t capacity)
    : m_capacity(capacity == 0 ? 1 : capacity)
{
}

void LatestFrameBuffer::publish(const BufferPtr& frame)
{
    if (!frame)
        return;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        while (m_frames.size() >= m_capacity)
        {
            m_frames.pop_front();
            ++m_stats.dropped;
        }
        m_frames.push_back(frame);
        ++m_stats.published;
    }

    m_cv.notify_one();
}

BufferPtr LatestFrameBuffer::latest() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_frames.empty())
        return BufferPtr();
    return m_frames.back();
}

BufferPtr LatestFrameBuffer::take()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_frames.empty())
        return BufferPtr();

    BufferPtr frame = std::move(m_frames.front());
    m_frames.pop_front();
    ++m_stats.taken;
    return frame;
}

BufferPtr LatestFrameBuffer::takeLatest()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_frames.empty())
        return BufferPtr();

    BufferPtr frame = std::move(m_frames.back());
    m_frames.pop_back();
    ++m_stats.taken;
    return frame;
}

bool LatestFrameBuffer::waitForFrame(int timeoutMs)
{
    std::unique_lock<std::mutex> lock(m_mutex);
    return m_cv.wait_for(lock, std::chrono::milliseconds(timeoutMs),
                         [this]() { return !m_frames.empty(); });
}

void LatestFrameBuffer::clear()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_frames.clear();
}

size_t LatestFrameBuffer::size() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_frames.size();
}

size_t LatestFrameBuffer::capacity() const
{
    return m_capacity;
}

LatestFrameBuffer::Stats LatestFrameBuffer::stats() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stats;
}

} // namespace zMedia
