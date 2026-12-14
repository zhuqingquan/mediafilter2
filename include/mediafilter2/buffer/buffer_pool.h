/*
 * @file    buffer_pool.h
 * @brief   帧池：按（类型 + 格式 + 尺寸）复用 MediaBuffer，稳态 0 次 malloc。
 *
 *          空闲链表使用 mpmc_ring<MediaBuffer*> 指针环（sequence cell，无 ABA），
 *          acquire/release 统计使用原子计数；release 路径不再获取池锁。
 *          class 查找有 thread-local cache，仅 desc 变化/首次时拿控制面锁。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_BUFFER_POOL_H_
#define MEDIAFILTER2_BUFFER_BUFFER_POOL_H_

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "mediafilter2/buffer/media_buffer.h"
#include "mediafilter2/lockfree/mpmc_ring.h"

namespace zMedia
{

class MediaBufferPool : public std::enable_shared_from_this<MediaBufferPool>
{
public:
    struct Stats
    {
        uint64_t acquisitions = 0;  ///< acquire 次数
        uint64_t allocations  = 0;  ///< 实际分配新 buffer 次数
        uint64_t reuses       = 0;  ///< 从空闲环复用次数
        uint64_t releases     = 0;  ///< 归还次数
        uint64_t inUse        = 0;  ///< 当前借出数量
        uint64_t peakInUse    = 0;  ///< 借出峰值
    };

    static std::shared_ptr<MediaBufferPool> create(size_t maxFreePerClass = 8);

    ~MediaBufferPool();

    MediaBufferPool(const MediaBufferPool&) = delete;
    MediaBufferPool& operator=(const MediaBufferPool&) = delete;

    BufferPtr acquire(const MediaBuffer::Desc& desc);
    BufferPtr acquireVideo(const PICTURE_FORMAT& format);
    BufferPtr acquireAudio(const PCM_FORMAT& format, size_t payloadSize);

    void trim(size_t maxFreePerClass = 0);

    Stats stats() const;
    size_t freeCount() const;

    size_t maxFreePerClass() const;
    void setMaxFreePerClass(size_t maxFreePerClass);

private:
    friend class MediaBuffer;

    struct BufferClass
    {
        explicit BufferClass(size_t freeCapacity);

        mpmc_ring<MediaBuffer*> free;
    };

    explicit MediaBufferPool(size_t maxFreePerClass);

    BufferClass* findClass(const MediaBuffer::Desc& desc);

    /// 由 MediaBuffer 在引用计数归零时调用
    void recycle(MediaBuffer* buffer);

private:
    mutable std::mutex m_mutex;
    std::map<MediaBuffer::Desc, std::unique_ptr<BufferClass>> m_classes;
    std::atomic<size_t> m_maxFree{0};

    std::atomic<uint64_t> m_acquisitions{0};
    std::atomic<uint64_t> m_allocations{0};
    std::atomic<uint64_t> m_reuses{0};
    std::atomic<uint64_t> m_releases{0};
    std::atomic<uint64_t> m_inUse{0};
    std::atomic<uint64_t> m_peakInUse{0};

    uint64_t m_poolId = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_BUFFER_POOL_H_
