/*
 * @file    video_data.h
 * @brief   视频数据帧：编码数据 + 原始图像。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_VIDEO_DATA_H_
#define MEDIAFILTER2_FRAME_VIDEO_DATA_H_

#include "mediafilter2/frame/codec_data.h"
#include "mediafilter2/frame/media_data.h"
#include "mediafilter2/frame/picture_raw.h"

namespace zMedia
{

using VideoData = mediadata_tpl<PictureCodec, PictureRaw>;

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_VIDEO_DATA_H_
