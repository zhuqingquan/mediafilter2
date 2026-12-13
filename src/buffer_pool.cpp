/*
 * @file    buffer_pool.cpp
 * @brief   MediaBufferPool 实现。
 */
#include "mediafilter2/buffer/buffer_pool.h"

#include <algorithm>
#include <utility>

namespace zMedia
{

std::shared_ptr<MediaBufferPool> MediaBufferPool::create(size_t maxFreePerClass)
{
    return std::shared_ptr<MediaBufferPool>(new MediaBufferPool(maxFreePerClass));
}

MediaBufferPool::MediaBufferPool(size_t maxFreePerClass)
    : m_maxFree(maxFreePerClass)
{
}

MediaBufferPool::~MediaBufferPool()
{
    // 池销毁时释放空闲链表；仍在使用的 buffer 持有 weak_ptr，
    // 引用归零后会自行 delete，不会回到已销毁的池。
    for (auto& entry : m_free)
    {
        for (MediaBuffer* buffer : entry.second)
            delete buffer;
    }
    m_free.clear();
}

BufferPtr MediaBufferPool::acquire(const MediaBuffer::Desc& desc)
{
    if (!desc.valid())
        return BufferPtr();

    MediaBuffer* buffer = nullptr;
    bool reused = false;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        auto iter = m_free.find(desc);
        if (iter != m_free.end() && !iter->second.empty())
        {
            buffer = iter->second.back();
            iter->second.pop_back();
            reused = true;
        }
    }

    if (buffer == nullptr)
    {
        buffer = new MediaBuffer(desc);
        if (!buffer->isValid())
        {
            delete buffer;
            return BufferPtr();
        }
    }
    else
    {
        buffer->resetForReuse();
    }

    buffer->attachPool(weak_from_this());

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_stats.acquisitions;
        if (reused)
            ++m_stats.reuses;
        else
            ++m_stats.allocations;
        ++m_stats.inUse;
        m_stats.peakInUse = std::max(m_stats.peakInUse, m_stats.inUse);
    }

    return BufferPtr(buffer);
}

BufferPtr MediaBufferPool::acquireVideo(const PICTURE_FORMAT& format)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Video;
    desc.video = format;
    desc.payloadSize = GetPictureSize(format);
    return acquire(desc);
}

BufferPtr MediaBufferPool::acquireAudio(const PCM_FORMAT& format, size_t payloadSize)
{
    MediaBuffer::Desc desc;
    desc.type = MediaBuffer::Type::Audio;
    desc.audio = format;
    desc.payloadSize = payloadSize;
    return acquire(desc);
}

void MediaBufferPool::recycle(MediaBuffer* buffer)
{
    MediaBuffer* toDelete = nullptr;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        ++m_stats.releases;
        if (m_stats.inUse > 0)
            --m_stats.inUse;

        auto& list = m_free[buffer->m_desc];
        if (list.size() < m_maxFree)
        {
            buffer->resetForReuse();
            list.push_back(buffer);
        }
        else
        {
            toDelete = buffer;
        }
    }

    delete toDelete;
}

void MediaBufferPool::trim(size_t maxFreePerClass)
{
    std::vector<MediaBuffer*> toDelete;

    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& entry : m_free)
        {
            auto& list = entry.second;
            while (list.size() > maxFreePerClass)
            {
                toDelete.push_back(list.back());
                list.pop_back();
            }
        }
    }

    for (MediaBuffer* buffer : toDelete)
        delete buffer;
}

MediaBufferPool::Stats MediaBufferPool::stats() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_stats;
}

size_t MediaBufferPool::freeCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& entry : m_free)
        count += entry.second.size();
    return count;
}

size_t MediaBufferPool::maxFreePerClass() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_maxFree;
}

void MediaBufferPool::setMaxFreePerClass(size_t maxFreePerClass)
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_maxFree = maxFreePerClass;
}

} // namespace zMedia
