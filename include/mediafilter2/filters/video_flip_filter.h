/*
 * @file    video_flip_filter.h
 * @brief   视频翻转节点：水平镜像 / 垂直翻转。
 *
 *          支持 YV12 / I420 / NV12 / YUY2 / UYVY / RGB565 / RGB24 /
 *          RGB32 / RGBA / BGRA / BGRX / R8，按平面原地处理。
 *
 *          注意：onProcess() 收到的帧所有权已经转移到本节点，因此可以安全地
 *          原地修改并直接输出，不需要克隆整帧。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTERS_VIDEO_FLIP_FILTER_H_
#define MEDIAFILTER2_FILTERS_VIDEO_FLIP_FILTER_H_

#include <string>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

class VideoFlipFilter : public mediafilter<VideoData>
{
public:
    using base_type = mediafilter<VideoData>;
    using frame_ptr = VideoData::SPtr;

    enum class Axis
    {
        Horizontal,  ///< 左右镜像
        Vertical,    ///< 上下翻转
        Both,
    };

    explicit VideoFlipFilter(Axis axis = Axis::Horizontal,
                             std::string id = "video_flip",
                             size_t inputCapacity  = base_type::kDefaultInputCapacity,
                             size_t outputCapacity = base_type::kDefaultOutputCapacity);

    void setAxis(Axis axis) noexcept { m_axis = axis; }
    Axis axis() const noexcept { return m_axis; }

protected:
    int onProcess(frame_ptr in, output_sink& out) override;

private:
    static bool flipPicture(PictureRaw& picture, bool horizontal, bool vertical);

    Axis m_axis;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTERS_VIDEO_FLIP_FILTER_H_
