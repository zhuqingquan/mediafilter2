/*
 * @file    async_video_source_filter.h
 * @brief   异步视频源：由 Graph Executor 的 worker 驱动产帧。
 *
 *          节点内部不再创建线程。Executor 为 needsDedicatedWorker()==true 的
 *          源启动一个 worker，按 sourceFps() 调用 produce()；本节点每次
 *          produce() 从帧池取一块 buffer、填充测试图案并 emit 一帧。
 *
 *          与同步 VideoSourceFilter 的区别只是产帧节奏由 Executor 按 fps 控制，
 *          不再由节点内部采集线程/双缓冲控制。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_ASYNC_VIDEO_SOURCE_FILTER_H_
#define MEDIAFILTER2_FILTERS_ASYNC_VIDEO_SOURCE_FILTER_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>

#include "mediafilter2/buffer/buffer_pool.h"
#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class AsyncVideoSourceFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    /**
     * @param bufferCapacity 兼容旧参数；当前由 Executor 直接驱动，不再使用
     *                       节点内部双缓冲。
     */
    explicit AsyncVideoSourceFilter(std::string id = "async_video_source",
                                    int width = 320,
                                    int height = 240,
                                    int fps = 30,
                                    int64_t maxFrames = 0,
                                    size_t poolSize = 8,
                                    size_t bufferCapacity = 2,
                                    size_t inputCapacity = 1,
                                    size_t outputCapacity = 4);

    ~AsyncVideoSourceFilter() override;

    bool isSource() const override { return true; }
    bool needsDedicatedWorker() const override { return true; }
    int sourceFps() const override { return m_fps; }
    bool sourceEnded() const override
    {
        return m_maxFrames > 0 && m_frameIndex.load(std::memory_order_relaxed) >= m_maxFrames;
    }

    bool captureRunning() const { return m_running.load(std::memory_order_acquire); }
    uint64_t publishedFrames() const { return m_published.load(std::memory_order_relaxed); }
    uint64_t droppedFrames() const { return 0; }
    size_t poolFreeCount() const { return m_pool ? m_pool->freeCount() : 0; }
    std::shared_ptr<MediaBufferPool> pool() const { return m_pool; }

protected:
    int onProduce(output_sink& out) override;
    void onStart() override;
    void onStop() override;
    void onFlush() override;

private:
    void fillFrame(MediaBuffer& buffer, int64_t index);
    int64_t elapsedMicros() const;

    std::shared_ptr<MediaBufferPool> m_pool;

    std::atomic<bool> m_running{false};
    std::atomic<uint64_t> m_published{0};

    int m_width;
    int m_height;
    int m_fps;
    int64_t m_maxFrames;
    std::atomic<int64_t> m_frameIndex{0};
    std::chrono::steady_clock::time_point m_startTime;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTERS_ASYNC_VIDEO_SOURCE_FILTER_H_
