/*
 * @file    video_display_filter.h
 * @brief   X11 窗口显示节点：把采集/解码帧画到窗口，用于端到端验证。
 *
 *          设备帧（CudaSurface / GlTextureSurface）先做一次显式 D2H 到窗口
 *          缓冲，再 XPutImage；这是验证节点，不参与零拷贝链路。
 *          节点内部无线程，显示由 Executor 的媒体/池 worker 驱动。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_VIDEO_DISPLAY_FILTER_H_
#define MEDIAFILTER2_FILTERS_VIDEO_DISPLAY_FILTER_H_

#if defined(MEDIAFILTER2_WITH_X11) && defined(MEDIAFILTER2_WITH_CUDA)

#include <cstdint>
#include <memory>
#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class VideoDisplayFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    explicit VideoDisplayFilter(std::string id = "display",
                                std::string title = "mediafilter2 preview",
                                size_t inputCapacity = 4,
                                size_t outputCapacity = 1,
                                std::string xDisplay = std::string(),
                                int windowWidth = 0,
                                int windowHeight = 0);

    ~VideoDisplayFilter() override;

    bool ready() const;
    bool windowClosed() const;
    uint64_t displayedFrames() const;
    std::string lastError() const;

protected:
    int onProcess(frame_ptr in, output_sink& out) override;
    void onStart() override;
    void onStop() override;
    void onFlush() override;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_WITH_X11 && MEDIAFILTER2_WITH_CUDA

#endif // MEDIAFILTER2_FILTERS_VIDEO_DISPLAY_FILTER_H_
