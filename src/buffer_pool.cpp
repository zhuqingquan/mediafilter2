/*
 * @file    buffer_pool.cpp
 * @brief   MediaBufferPool：每类 MPMC 指针空闲环 + 原子统计。
 */
#include "mediafilter2/buffer/buffer_pool.h"

#include <algorithm>
#include <thread>
#include <utility>

namespace zMedia
{

namespace
{
std::atomic<uint64_t> g_nextPoolId{1};

struct ThreadClassCache
{
    const MediaBufferPool* pool = nullptr;
    uint64_t poolId = 0;
    MediaBuffer::Desc desc;
    void* bufferClass = nullptr;
};

thread_local ThreadClassCache g_threadClass;
} // namespace

MediaBufferPool::BufferClass::BufferClass(size_t freeCapacity)
    : free(std::max<size_t>(freeCapacity, 1))
{
}

std::shared_ptr<MediaBufferPool> MediaBufferPool::create(size_t maxFreePerClass)
{
    return std::shared_ptr<MediaBufferPool>(new MediaBufferPool(maxFreePerClass));
}

MediaBufferPool::MediaBufferPool(size_t maxFreePerClass)
    : m_maxFree(maxFreePerClass)
    , m_poolId(g_nextPoolId.fetch_add(1, std::memory_order_relaxed))
{
}

MediaBufferPool::~MediaBufferPool()
{
    // 只删除空闲环中的 buffer；仍被引用的 buffer 持 weak_ptr，
    // 引用归零后会自行 delete，不会回到已销毁的池。
    for (auto& entry : m_classes)
    {
        MediaBuffer* buffer = nullptr;
        while (entry.second->free.try_pop(buffer))
            delete buffer;
    }
    m_classes.clear();
}

MediaBufferPool::BufferClass* MediaBufferPool::findClass(const MediaBuffer::Desc& desc)
{
    if (g_threadClass.pool == this && g_threadClass.poolId == m_poolId
        && g_threadClass.desc == desc)
    {
        return static_cast<BufferClass*>(g_threadClass.bufferClass);
    }

    std::lock_guard<std::mutex> lock(m_mutex);
    auto iter = m_classes.find(desc);
    if (iter == m_classes.end())
    {
        auto created = std::make_unique<BufferClass>(m_maxFree.load(std::memory_order_relaxed));
        iter = m_classes.emplace(desc, std::move(created)).first;
    }

    BufferClass* bufferClass = iter->second.get();
    g_threadClass.pool = this;
    g_threadClass.poolId = m_poolId;
    g_threadClass.desc = desc;
    g_threadClass.bufferClass = bufferClass;
    return bufferClass;
}

BufferPtr MediaBufferPool::acquire(const MediaBuffer::Desc& desc)
{
    if (!desc.valid())
        return BufferPtr();

    BufferClass* bufferClass = findClass(desc);
    MediaBuffer* buffer = nullptr;
    bool reused = false;

    // MPMC 槽位可能已被其他 producer 领取但尚未发布；size()>0 说明
    // 有空闲槽在途，等待其发布；size()==0 才真正需要 new。
    for (;;)
    {
        if (bufferClass->free.try_pop(buffer))
        {
            reused = true;
            buffer->resetForReuse();
            break;
        }
        if (bufferClass->free.size() == 0)
            break;
        std::this_thread::yield();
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

    buffer->attachPool(weak_from_this());
    buffer->attachPoolClass(bufferClass);

    m_acquisitions.fetch_add(1, std::memory_order_relaxed);
    if (reused)
        m_reuses.fetch_add(1, std::memory_order_relaxed);
    else
        m_allocations.fetch_add(1, std::memory_order_relaxed);

    const uint64_t inUse = m_inUse.fetch_add(1, std::memory_order_relaxed) + 1;
    uint64_t peak = m_peakInUse.load(std::memory_order_relaxed);
    while (peak < inUse
           && !m_peakInUse.compare_exchange_weak(peak, inUse, std::memory_order_relaxed))
    {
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
    m_releases.fetch_add(1, std::memory_order_relaxed);
    uint64_t inUse = m_inUse.load(std::memory_order_relaxed);
    while (inUse > 0
           && !m_inUse.compare_exchange_weak(inUse, inUse - 1, std::memory_order_relaxed))
    {
    }

    BufferClass* bufferClass = static_cast<BufferClass*>(buffer->m_poolClass);
    const size_t maxFree = m_maxFree.load(std::memory_order_relaxed);
    if (bufferClass != nullptr && maxFree > 0)
    {
        buffer->resetForReuse();
        if (bufferClass->free.try_push(buffer))
            return;
    }

    delete buffer;
}

void MediaBufferPool::trim(size_t maxFreePerClass)
{
    std::vector<MediaBuffer*> toDelete;
    std::vector<MediaBuffer*> keep;
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        for (auto& entry : m_classes)
        {
            keep.clear();
            MediaBuffer* buffer = nullptr;
            while (entry.second->free.try_pop(buffer))
            {
                if (keep.size() < maxFreePerClass)
                    keep.push_back(buffer);
                else
                    toDelete.push_back(buffer);
            }
            for (MediaBuffer* survivor : keep)
            {
                if (!entry.second->free.try_push(survivor))
                    toDelete.push_back(survivor);
            }
        }
    }

    for (MediaBuffer* buffer : toDelete)
        delete buffer;
}

MediaBufferPool::Stats MediaBufferPool::stats() const
{
    Stats snapshot;
    snapshot.acquisitions = m_acquisitions.load(std::memory_order_relaxed);
    snapshot.allocations = m_allocations.load(std::memory_order_relaxed);
    snapshot.reuses = m_reuses.load(std::memory_order_relaxed);
    snapshot.releases = m_releases.load(std::memory_order_relaxed);
    snapshot.inUse = m_inUse.load(std::memory_order_relaxed);
    snapshot.peakInUse = m_peakInUse.load(std::memory_order_relaxed);
    return snapshot;
}

size_t MediaBufferPool::freeCount() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    size_t count = 0;
    for (const auto& entry : m_classes)
        count += entry.second->free.size();
    return count;
}

size_t MediaBufferPool::maxFreePerClass() const
{
    return m_maxFree.load(std::memory_order_relaxed);
}

void MediaBufferPool::setMaxFreePerClass(size_t maxFreePerClass)
{
    m_maxFree.store(maxFreePerClass, std::memory_order_relaxed);
}

} // namespace zMedia
