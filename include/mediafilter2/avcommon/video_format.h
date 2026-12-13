/*
 * @file    video_format.h
 * @brief   视频像素格式、图片格式描述。
 *
 *          参考 media_filter 中 picformat.h 的设计（E_PIXFMT / PICTURE_FORMAT /
 *          GetPictureSize），并做了如下整理：
 *          1. 统一由 PICTURE_FORMAT 根据宽高与像素格式计算 stride；
 *          2. 修正 NV12 的 UV plane stride 语义：UV 交错存放，一行 UV 占 w 字节，
 *             因此 u_stride 应为 w 对齐后的值（参考实现中 hasPadding/GetPictureSize
 *             使用 w/2 与 v_stride，会算出错误的 buffer 大小）；
 *          3. 增加 plane 数量与逐 plane 信息查询（见 PictureRaw::planeInfo）。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_VIDEO_FORMAT_H_
#define MEDIAFILTER2_AVCOMMON_VIDEO_FORMAT_H_

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "mediafilter2/avcommon/mem_buffer.h"

namespace zMedia
{

/// YUV 颜色空间标准
enum VideoColorSpace
{
    VIDEO_CS_DEFAULT = 0,
    VIDEO_CS_601,
    VIDEO_CS_709,
};

/// YUV 取值区间
enum VideoRange
{
    VIDEO_RANGE_DEFAULT = 0,
    VIDEO_RANGE_PARTIAL,
    VIDEO_RANGE_FULL,
};

/// 像素格式
enum E_PIXFMT
{
    PIXFMT_E_NONE = 0,
    PIXFMT_E_YV12,   ///< yyyy v u，planar
    PIXFMT_E_I420,   ///< yyyy u v，planar，等同 FOURCC_IYUV
    PIXFMT_E_NV12,   ///< yyyy uv，semi-planar
    PIXFMT_E_YUY2,   ///< y-u-y-v，packed，等同 FOURCC_YUYV
    PIXFMT_E_UYVY,   ///< u-y-v-y，packed
    PIXFMT_E_RGB565,
    PIXFMT_E_RGB24,  ///< 内存顺序为 BGR
    PIXFMT_E_RGB32,  ///< 内存顺序为 BGRA，A 未使用
    PIXFMT_E_RGBA,
    PIXFMT_E_BGRA,
    PIXFMT_E_BGRX,
    PIXFMT_E_R8,     ///< 单通道灰度
    PIXFMT_E_MAX,
};

/// 每个像素占用的字节数（YUV420 为 1.5）
inline double PixelBytes(E_PIXFMT pixfmt)
{
    switch (pixfmt)
    {
    case PIXFMT_E_YV12:
    case PIXFMT_E_I420:
    case PIXFMT_E_NV12:
        return 1.5;
    case PIXFMT_E_YUY2:
    case PIXFMT_E_UYVY:
    case PIXFMT_E_RGB565:
        return 2.0;
    case PIXFMT_E_RGB24:
        return 3.0;
    case PIXFMT_E_RGB32:
    case PIXFMT_E_RGBA:
    case PIXFMT_E_BGRA:
    case PIXFMT_E_BGRX:
        return 4.0;
    case PIXFMT_E_R8:
        return 1.0;
    default:
        return 0.0;
    }
}

/// 是否为 planar/semi-planar 的 YUV 格式
inline bool IsPlanarYUV(E_PIXFMT pixfmt)
{
    return pixfmt == PIXFMT_E_YV12 || pixfmt == PIXFMT_E_I420 || pixfmt == PIXFMT_E_NV12;
}

/// 是否为 packed 的 YUV 格式
inline bool IsPackedYUV(E_PIXFMT pixfmt)
{
    return pixfmt == PIXFMT_E_YUY2 || pixfmt == PIXFMT_E_UYVY;
}

/// 是否为 RGB 格式
inline bool IsRGB(E_PIXFMT pixfmt)
{
    switch (pixfmt)
    {
    case PIXFMT_E_RGB565:
    case PIXFMT_E_RGB24:
    case PIXFMT_E_RGB32:
    case PIXFMT_E_RGBA:
    case PIXFMT_E_BGRA:
    case PIXFMT_E_BGRX:
    case PIXFMT_E_R8:
        return true;
    default:
        return false;
    }
}

inline int ChromaWidth(int width)  { return (width + 1) / 2; }
inline int ChromaHeight(int height) { return (height + 1) / 2; }

/**
 * @brief 图片（一帧原始图像）的格式描述。
 *        宽、高、像素格式、对齐后的各 plane stride。
 */
struct PICTURE_FORMAT
{
    PICTURE_FORMAT() = default;

    PICTURE_FORMAT(int width, int height, E_PIXFMT pixfmt)
        : w(width), h(height), ePixfmt(pixfmt)
    {
        const int bytesPerPixel = static_cast<int>(std::ceil(width * PixelBytes(pixfmt)));
        switch (pixfmt)
        {
        case PIXFMT_E_YV12:
        case PIXFMT_E_I420:
            y_stride = Align16Bytes(width);
            u_stride = Align16Bytes(ChromaWidth(width));
            v_stride = u_stride;
            break;
        case PIXFMT_E_NV12:
            y_stride = Align16Bytes(width);
            u_stride = Align16Bytes(width);  // UV 交错，一行 UV 占 w 字节
            v_stride = 0;
            break;
        default:
            y_stride = Align16Bytes(bytesPerPixel);
            break;
        }
    }

    PICTURE_FORMAT(int width, int height, E_PIXFMT pixfmt,
                   int yStride, int uStride, int vStride, int aStride = 0)
        : w(width), h(height), ePixfmt(pixfmt)
        , y_stride(yStride), u_stride(uStride), v_stride(vStride), a_stride(aStride)
    {
    }

    bool isValid() const
    {
        if (w <= 0 || h <= 0)
            return false;
        switch (ePixfmt)
        {
        case PIXFMT_E_YV12:
        case PIXFMT_E_I420:
            return y_stride > 0 && u_stride > 0 && v_stride > 0;
        case PIXFMT_E_NV12:
            return y_stride > 0 && u_stride > 0;
        case PIXFMT_E_NONE:
        case PIXFMT_E_MAX:
            return false;
        default:
            return y_stride > 0;
        }
    }

    /// 每行数据后面是否存在 padding
    bool hasPadding() const
    {
        if (!isValid())
            return false;
        if (IsPackedYUV(ePixfmt) || (!IsPlanarYUV(ePixfmt)))
            return y_stride != static_cast<int>(std::ceil(w * PixelBytes(ePixfmt)));

        switch (ePixfmt)
        {
        case PIXFMT_E_YV12:
        case PIXFMT_E_I420:
            return y_stride != w || u_stride != ChromaWidth(w) || v_stride != ChromaWidth(w);
        case PIXFMT_E_NV12:
            return y_stride != w || u_stride != w;
        default:
            return false;
        }
    }

    /// plane 个数：planar YUV 为 3（NV12 为 2），packed 为 1
    int planeCount() const
    {
        switch (ePixfmt)
        {
        case PIXFMT_E_YV12:
        case PIXFMT_E_I420:
            return 3;
        case PIXFMT_E_NV12:
            return 2;
        case PIXFMT_E_NONE:
        case PIXFMT_E_MAX:
            return 0;
        default:
            return 1;
        }
    }

    bool operator==(const PICTURE_FORMAT& other) const
    {
        return w == other.w && h == other.h && ePixfmt == other.ePixfmt
            && y_stride == other.y_stride && u_stride == other.u_stride
            && v_stride == other.v_stride && a_stride == other.a_stride;
    }
    bool operator!=(const PICTURE_FORMAT& other) const { return !(*this == other); }

    int      w          = 0;
    int      h          = 0;
    E_PIXFMT ePixfmt    = PIXFMT_E_NONE;
    VideoColorSpace colorspace = VIDEO_CS_DEFAULT;
    VideoRange      range      = VIDEO_RANGE_DEFAULT;

    int y_stride = 0;   ///< Y 或 packed 数据的行字节数
    int u_stride = 0;   ///< U 或 NV12 中 UV 交错数据的行字节数
    int v_stride = 0;   ///< V 的行字节数
    int a_stride = 0;   ///< Alpha plane 的行字节数（预留）

    bool isDirectionDownToUp = false;  ///< 内存中是否为倒置存储
};

/// 一帧图片占用的字节数（各 plane 之和，向上 16 字节对齐）
inline size_t GetPictureSize(const PICTURE_FORMAT& fmt)
{
    if (!fmt.isValid())
        return 0;

    const size_t chromaHeight = static_cast<size_t>(ChromaHeight(fmt.h));
    size_t size = 0;
    switch (fmt.ePixfmt)
    {
    case PIXFMT_E_YV12:
    case PIXFMT_E_I420:
        size = static_cast<size_t>(fmt.y_stride) * fmt.h
             + static_cast<size_t>(fmt.u_stride) * chromaHeight
             + static_cast<size_t>(fmt.v_stride) * chromaHeight;
        break;
    case PIXFMT_E_NV12:
        size = static_cast<size_t>(fmt.y_stride) * fmt.h
             + static_cast<size_t>(fmt.u_stride) * chromaHeight;
        break;
    default:
        size = static_cast<size_t>(fmt.y_stride) * fmt.h;
        break;
    }
    return AlignTo<size_t>(size, 16);
}

/// 每个像素的 bit 数
inline int GetBitCount(E_PIXFMT pixfmt)
{
    const double bytes = PixelBytes(pixfmt);
    return static_cast<int>(bytes * 8.0);
}

/// 编码后视频帧的类型
enum EncVideoFrameType
{
    Frame_UNKNOW   = 0xFF,
    Frame_I        = 0,
    Frame_P        = 1,
    Frame_B        = 2,
    Frame_PSEI     = 3,
    Frame_IDR      = 4,
    Frame_SPS      = 32,   ///< 可通过位或判断帧是否携带 SPS/PPS
    Frame_PPS      = 64,
    Frame_HEVCHeader = 7,
};

template <typename T>
inline T EnsureRange(const T value, const T minValue, const T maxValue)
{
    if (value < minValue)
        return minValue;
    if (value > maxValue)
        return maxValue;
    return value;
}

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_VIDEO_FORMAT_H_
