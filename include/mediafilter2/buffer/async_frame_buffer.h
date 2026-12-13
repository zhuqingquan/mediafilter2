/*
 * @file    async_frame_buffer.h
 * @brief   异步生产者/消费者双缓冲工具。
 *
 *          生产者线程不断 publish 新帧，消费者线程取帧处理。当前
 *          AsyncVideoSourceFilter 已改由 Graph Executor 的 source worker
 *          直接 produce()，不再使用本类；保留它作为通用工具。
 *          容量默认 2（双缓冲）：消费者处理一帧时，生产者最多再准备一帧；
 *          超出容量时丢弃最旧的帧（live 语义），而不是阻塞生产者。
 *
 *          publish/latest/take 只做 BufferPtr 的引用计数，不拷贝帧数据。
 */
#pragma once
#ifndef MEDIAFILTER2_BUFFER_ASYNC_FRAME_BUFFER_H_
#define MEDIAFILTER2_BUFFER_ASYNC_FRAME_BUFFER_H_

#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <mutex>

#include "mediafilter2/buffer/media_buffer.h"

namespace zMedia
{

class LatestFrameBuffer
{
public:
    struct Stats
    {
        uint64_t published = 0;  ///< publish 次数
        uint64_t dropped   = 0;  ///< 因容量满被丢弃的旧帧数
        uint64_t taken     = 0;  ///< take/takeLatest 次数
    };

    explicit LatestFrameBuffer(size_t capacity = 2);

    LatestFrameBuffer(const LatestFrameBuffer&) = delete;
    LatestFrameBuffer& operator=(const LatestFrameBuffer&) = delete;

    /// 发布一帧；容量满时丢弃最旧帧。空帧被忽略。
    void publish(const BufferPtr& frame);

    /// 查看最新一帧（不取走），空则返回空 BufferPtr
    BufferPtr latest() const;

    /// 按 FIFO 取一帧
    BufferPtr take();

    /// 取最新一帧（丢弃更旧的排队帧）
    BufferPtr takeLatest();

    /// 等待至少一帧，超时返回 false
    bool waitForFrame(int timeoutMs);

    void clear();

    size_t size() const;
    size_t capacity() const;

    Stats stats() const;

private:
    mutable std::mutex m_mutex;
    mutable std::condition_variable m_cv;
    std::deque<BufferPtr> m_frames;
    size_t m_capacity;
    Stats m_stats;
};

} // namespace zMedia

#endif // MEDIAFILTER2_BUFFER_ASYNC_FRAME_BUFFER_H_
