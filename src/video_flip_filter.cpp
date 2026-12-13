/*
 * @file    video_flip_filter.cpp
 * @brief   VideoFlipFilter 的实现：按平面原地翻转。
 */
#include "mediafilter2/filters/video_flip_filter.h"

#include <cstring>
#include <utility>
#include <vector>

namespace zMedia
{
namespace
{

/// 以 elemSize 个字节为一组，反转一行中的 elements 组
void flipRowHorizontal(uint8_t* row, int elements, int elemSize)
{
    for (int i = 0, j = elements - 1; i < j; ++i, --j)
    {
        uint8_t* left  = row + static_cast<size_t>(i) * elemSize;
        uint8_t* right = row + static_cast<size_t>(j) * elemSize;
        for (int k = 0; k < elemSize; ++k)
            std::swap(left[k], right[k]);
    }
}

/// 上下翻转：交换第 i 行与第 height-1-i 行
void flipRowsVertical(uint8_t* plane, int stride, int rowBytes, int height)
{
    std::vector<uint8_t> scratch(static_cast<size_t>(rowBytes));
    for (int top = 0, bottom = height - 1; top < bottom; ++top, --bottom)
    {
        uint8_t* a = plane + static_cast<size_t>(top) * stride;
        uint8_t* b = plane + static_cast<size_t>(bottom) * stride;
        std::memcpy(scratch.data(), a, static_cast<size_t>(rowBytes));
        std::memcpy(a, b, static_cast<size_t>(rowBytes));
        std::memcpy(b, scratch.data(), static_cast<size_t>(rowBytes));
    }
}

/// 平面中「一次翻转操作」的字节数：Y/灰度 1，NV12 的 UV 2，YUY2/UYVY 4 …
int elemSizeOf(const PICTURE_FORMAT& fmt, int planeIndex)
{
    switch (fmt.ePixfmt)
    {
    case PIXFMT_E_YV12:
    case PIXFMT_E_I420:
        return 1;
    case PIXFMT_E_NV12:
        return planeIndex == 1 ? 2 : 1;
    case PIXFMT_E_YUY2:
    case PIXFMT_E_UYVY:
        return 4;
    case PIXFMT_E_RGB24:
        return 3;
    case PIXFMT_E_RGB32:
    case PIXFMT_E_RGBA:
    case PIXFMT_E_BGRA:
    case PIXFMT_E_BGRX:
        return 4;
    case PIXFMT_E_RGB565:
        return 2;
    case PIXFMT_E_R8:
        return 1;
    default:
        return 0;
    }
}

} // namespace

VideoFlipFilter::VideoFlipFilter(Axis axis, std::string id,
                                 size_t inputCapacity, size_t outputCapacity)
    : base_type(std::move(id), inputCapacity, outputCapacity)
    , m_axis(axis)
{
}

bool VideoFlipFilter::flipPicture(PictureRaw& picture, bool horizontal, bool vertical)
{
    if (!picture.isValid())
        return false;

    const PICTURE_FORMAT& fmt = picture.format();
    const int planeCount = picture.planeCount();

    for (int p = 0; p < planeCount; ++p)
    {
        PictureRaw::PlaneInfo info;
        if (!picture.planeInfo(p, info))
            return false;

        const int elemSize = elemSizeOf(fmt, p);
        if (elemSize <= 0)
            return false;

        int elements = info.width;
        if (fmt.ePixfmt == PIXFMT_E_YUY2 || fmt.ePixfmt == PIXFMT_E_UYVY)
            elements = info.width / 2;  // 每 4 字节表示 2 个像素

        if (elements <= 0 || info.height <= 0)
            continue;

        const int rowBytes = elements * elemSize;

        if (horizontal)
        {
            for (int y = 0; y < info.height; ++y)
            {
                flipRowHorizontal(info.data + static_cast<size_t>(y) * info.stride,
                                  elements, elemSize);
            }
        }

        if (vertical)
            flipRowsVertical(info.data, info.stride, rowBytes, info.height);
    }

    return true;
}

int VideoFlipFilter::onProcess(frame_ptr in, output_sink& out)
{
    PictureRaw::SPtr raw = in->getRawData();
    if (!raw)
        return out.emit(std::move(in));  // 纯码流帧，原样透传

    const bool horizontal = (m_axis != Axis::Vertical);
    const bool vertical   = (m_axis != Axis::Horizontal);

    if (!flipPicture(*raw, horizontal, vertical))
        return MF_ERR_UNSUPPORTED;

    return out.emit(std::move(in));
}

} // namespace zMedia
