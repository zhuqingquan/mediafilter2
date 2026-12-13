/*
 * @file    screen_capture_filter.h
 * @brief   X11 显示器采集源节点（XShm -> CUDA 设备内存）。
 *
 *          数据路径：
 *              XShmGetImage(root) -> XShm 共享内存(BGRX)
 *              -> cudaMemcpy2D H2D -> CudaSurface(BGRX, device)
 *              -> MediaBuffer(Device) -> NVENC（ARGB 输入，GPU 内部转 YUV）
 *
 *          节点内部不创建线程：Graph Executor 为 needsDedicatedWorker() 的源
 *          启动 worker，按 sourceFps() 调用 produce()；每次 produce() 在 worker
 *          线程上完成 makeCurrent + 一次阻塞采集 + emit。
 *          surface 使用固定 ring（默认 4 块），MediaBuffer 释放时归还，
 *          稳态没有 cudaMalloc。
 *
 *          只有同时启用 X11 与 CUDA 后端时该节点才可用。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_SCREEN_CAPTURE_FILTER_H_
#define MEDIAFILTER2_FILTERS_SCREEN_CAPTURE_FILTER_H_

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <cstdint>
#include <memory>
#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class ScreenCaptureFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    /**
     * @param width       采集区域宽（0/负数表示整个屏幕）
     * @param height      采集区域高（0/负数表示整个屏幕）
     * @param screenX     采集区域左上角 X
     * @param screenY     采集区域左上角 Y
     * @param fps         采集帧率
     * @param maxFrames   最多采集多少帧，0 表示不限制
     * @param bufferCount 设备 buffer ring 大小（建议 3~6）
     * @param backend     采集后端："auto"（默认，XComposite 失败退 XShm）/
     *                    "xcomposite" / "xshm"
     */
    explicit ScreenCaptureFilter(std::string id = "screen",
                                 int width = 0,
                                 int height = 0,
                                 int screenX = 0,
                                 int screenY = 0,
                                 int fps = 30,
                                 int64_t maxFrames = 0,
                                 size_t bufferCount = 4,
                                 size_t inputCapacity = 1,
                                 size_t outputCapacity = 4,
                                 std::string backend = "auto");

    ~ScreenCaptureFilter() override;

    bool isSource() const override { return true; }
    bool needsDedicatedWorker() const override { return true; }
    int sourceFps() const override { return fps(); }
    bool sourceEnded() const override;

    bool ready() const;
    std::string lastError() const;

    int width() const;
    int height() const;
    int fps() const;

    const char* backendName() const;
    /// auto 模式下 XComposite 初始化失败的原因（成功/显式指定时为空）
    std::string fallbackReason() const;

    uint64_t capturedFrames() const;
    uint64_t droppedFrames() const;
    uint64_t xErrors() const;

protected:
    int onProduce(output_sink& out) override;
    void onStart() override;
    void onStop() override;
    void onFlush() override;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA

#endif // MEDIAFILTER2_FILTERS_SCREEN_CAPTURE_FILTER_H_
