/*
 * @file    video_source_filter.h
 * @brief   视频源节点：自己产生图像帧的节点（采集类节点的通用形态）。
 *
 *          典型用法是把它放在图的头部（没有上游），由 Graph 的驱动线程周期性
 *          调用 produce()；节点内部按帧率决定本次是否产帧。
 *
 *          本文件提供的是「合成测试图案」源，便于在没有真实采集设备时把整条
 *          链路跑通。屏幕采集 / 摄像头采集节点只需要继承 mediafilter<VideoData>，
 *          重载 isSource() 与 onProduce()，用同样的方式注册到 FilterRegistry，
 *          Graph 的 JSON 中即可把 "video.source" 换成真实采集类型。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_VIDEO_SOURCE_FILTER_H_
#define MEDIAFILTER2_FILTERS_VIDEO_SOURCE_FILTER_H_

#include <cstdint>
#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class VideoSourceFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    /**
     * @param width       图像宽
     * @param height      图像高
     * @param fps         采集帧率，驱动线程会按这个节奏产帧
     * @param maxFrames   最多产多少帧，0 表示不限制
     */
    explicit VideoSourceFilter(std::string id = "video_source",
                               int width = 320,
                               int height = 240,
                               int fps = 30,
                               int64_t maxFrames = 0,
                               size_t inputCapacity = 1,
                               size_t outputCapacity = 4);

    bool isSource() const override { return true; }
    int sourceFps() const override { return m_fps; }
    bool sourceEnded() const override { return finished(); }

    int width() const noexcept { return m_width; }
    int height() const noexcept { return m_height; }
    int fps() const noexcept { return m_fps; }
    int64_t frameIndex() const noexcept { return m_frameIndex; }
    int64_t maxFrames() const noexcept { return m_maxFrames; }
    bool finished() const noexcept { return m_maxFrames > 0 && m_frameIndex >= m_maxFrames; }

protected:
    int onProduce(output_sink& out) override;

private:
    int m_width;
    int m_height;
    int m_fps;
    int64_t m_maxFrames;
    int64_t m_frameIndex = 0;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTERS_VIDEO_SOURCE_FILTER_H_
