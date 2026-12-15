/*
 * @file    fourcc.h
 * @brief   编码格式的 FOURCC 常量。
 *
 *          参考 media_filter 中 fourcc.h。这里去掉对 windows.h 的依赖，
 *          统一使用等价的 mmioFOURCC 宏，保证 Linux/macOS 下可用。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_FOURCC_H_
#define MEDIAFILTER2_AVCOMMON_FOURCC_H_

#include <cstdint>

#ifndef mmioFOURCC
#define mmioFOURCC(ch0, ch1, ch2, ch3)                                \
    ((static_cast<uint32_t>(static_cast<uint8_t>(ch0)))               \
     | (static_cast<uint32_t>(static_cast<uint8_t>(ch1)) << 8)        \
     | (static_cast<uint32_t>(static_cast<uint8_t>(ch2)) << 16)       \
     | (static_cast<uint32_t>(static_cast<uint8_t>(ch3)) << 24))
#endif

namespace zMedia
{

#define FOURCC_Unknown 0u

// 视频像素格式
#define FOURCC_YUY2 mmioFOURCC('Y', 'U', 'Y', '2')
#define FOURCC_YUYV mmioFOURCC('Y', 'U', 'Y', 'V')
#define FOURCC_UYVY mmioFOURCC('U', 'Y', 'V', 'Y')
#define FOURCC_I420 mmioFOURCC('I', '4', '2', '0')
#define FOURCC_IYUV mmioFOURCC('I', 'Y', 'U', 'V')
#define FOURCC_YV12 mmioFOURCC('Y', 'V', '1', '2')
#define FOURCC_NV12 mmioFOURCC('N', 'V', '1', '2')
#define FOURCC_BGRA mmioFOURCC('B', 'G', 'R', 'A')
#define FOURCC_RGBA mmioFOURCC('R', 'G', 'B', 'A')
#define FOURCC_RGB24 mmioFOURCC('R', 'G', 'B', '3')
#define FOURCC_RGB32 mmioFOURCC('R', 'G', 'B', '4')
#define FOURCC_BGR32 mmioFOURCC('B', 'G', 'R', '4')

// 视频编码格式
#define FOURCC_H264 mmioFOURCC('H', '2', '6', '4')
#define FOURCC_H265 mmioFOURCC('H', '2', '6', '5')
#define FOURCC_HEVC FOURCC_H265
#define FOURCC_AV1  mmioFOURCC('A', 'V', '1', ' ')
#define FOURCC_MPEG4 mmioFOURCC('M', 'P', '4', 'V')
#define FOURCC_MJPG  mmioFOURCC('M', 'J', 'P', 'G')

// 音频编码格式
#define FOURCC_AAC  mmioFOURCC('A', 'A', 'C', ' ')
#define FOURCC_MP3  mmioFOURCC('M', 'P', '3', ' ')
#define FOURCC_OPUS mmioFOURCC('O', 'P', 'U', 'S')
#define FOURCC_PCM  mmioFOURCC('P', 'C', 'M', ' ')

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_FOURCC_H_
