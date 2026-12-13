/*
 * @file    buffer_pool.h
 * @brief   帧池：按（类型 + 格式 + 尺寸）复用 MediaBuffer，稳态 0 次 malloc。
 *
 *          池只负责 Host buffer；Device surface 由具体后端（NVMM/CUDA/dmabuf）
 *          管理生命周期，通过 MediaBuffer::create(desc, surface) 挂接。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_BUFFER_POOL_H_
#define MEDIAFILTER2_BUFFER_BUFFER_POOL_H_

#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <vector>

#include "mediafilter2/buffer/media_buffer.h"

namespace zMedia
{

class MediaBufferPool : public std::enable_shared_from_this<MediaBufferPool>
{
public:
    struct Stats
    {
        uint64_t acquisitions = 0;  ///< acquire 次数
        uint64_t allocations  = 0;  ///< 实际分配新 buffer 次数
        uint64_t reuses       = 0;  ///< 从空闲链表中复用次数
        uint64_t releases     = 0;  ///< 归还次数
        uint64_t inUse        = 0;  ///< 当前借出数量
        uint64_t peakInUse    = 0;  ///< 借出峰值
    };

    static std::shared_ptr<MediaBufferPool> create(size_t maxFreePerClass = 8);

    ~MediaBufferPool();

    MediaBufferPool(const MediaBufferPool&) = delete;
    MediaBufferPool& operator=(const MediaBufferPool&) = delete;

    /// 按描述申请 buffer；失败返回空 BufferPtr
    BufferPtr acquire(const MediaBuffer::Desc& desc);

    BufferPtr acquireVideo(const PICTURE_FORMAT& format);
    BufferPtr acquireAudio(const PCM_FORMAT& format, size_t payloadSize);

    /// 释放空闲链表（maxFreePerClass=0 表示全部释放）
    void trim(size_t maxFreePerClass = 0);

    Stats stats() const;
    size_t freeCount() const;

    size_t maxFreePerClass() const;
    void setMaxFreePerClass(size_t maxFreePerClass);

private:
    friend class MediaBuffer;

    explicit MediaBufferPool(size_t maxFreePerClass);

    /// 由 MediaBuffer 在引用计数归零时调用
    void recycle(MediaBuffer* buffer);

private:
    mutable std::mutex m_mutex;
    std::map<MediaBuffer::Desc, std::vector<MediaBuffer*>> m_free;
    size_t m_maxFree;
    Stats m_stats;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_BUFFER_POOL_H_
