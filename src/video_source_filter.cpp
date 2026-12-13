/*
 * @file    video_source_filter.cpp
 * @brief   VideoSourceFilter 实现：按帧率生成移动竖条的 I420 测试图案。
 */
#include "mediafilter2/filters/video_source_filter.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <utility>

namespace zMedia
{
namespace
{
constexpr int kMinFps = 1;
constexpr int kMaxFps = 1000;
} // namespace

VideoSourceFilter::VideoSourceFilter(std::string id, int width, int height, int fps,
                                     int64_t maxFrames, size_t inputCapacity,
                                     size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_width(width > 0 ? width : 320)
    , m_height(height > 0 ? height : 240)
    , m_fps(std::min(std::max(fps, kMinFps), kMaxFps))
    , m_maxFrames(maxFrames > 0 ? maxFrames : 0)
{
}

int VideoSourceFilter::onProduce(output_sink& out)
{
    if (m_maxFrames > 0 && m_frameIndex >= m_maxFrames)
        return MF_ERR_EMPTY;

    auto picture = std::make_shared<PictureRaw>();
    const PICTURE_FORMAT format(m_width, m_height, PIXFMT_E_I420);
    if (!picture->allocData(format))
        return MF_ERR_UNKNOWN;

    PictureRaw::PlaneInfo yPlane;
    PictureRaw::PlaneInfo uPlane;
    PictureRaw::PlaneInfo vPlane;
    if (!picture->planeInfo(0, yPlane) || !picture->planeInfo(1, uPlane)
        || !picture->planeInfo(2, vPlane))
    {
        return MF_ERR_UNKNOWN;
    }

    const int barWidth = m_width / 8 + 1;
    const int barX = static_cast<int>(m_frameIndex * 4) % m_width;

    for (int y = 0; y < yPlane.height; ++y)
    {
        for (int x = 0; x < yPlane.width; ++x)
        {
            int value = (m_width > 1) ? 32 + x * 160 / (m_width - 1) : 32;
            if (x >= barX && x < barX + barWidth)
                value = 235;
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>(std::clamp(value, 0, 255));
        }
    }

    // 中性色度
    std::memset(uPlane.data, 128, static_cast<size_t>(uPlane.stride) * uPlane.height);
    std::memset(vPlane.data, 128, static_cast<size_t>(vPlane.stride) * vPlane.height);

    picture->setTimestamp(m_frameIndex * 1000000 / m_fps);

    ++m_frameIndex;

    auto frame = std::make_shared<VideoData>(picture);
    return out.emit(std::move(frame));
}

} // namespace zMedia
