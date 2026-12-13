/*
 * @file    frame_clone.h
 * @brief   帧深拷贝。
 *
 *          Graph 中一个节点如果有多条输出边（fan-out / tee），下游各自拿到的必须
 *          是独立的帧对象，否则一个分支原地修改帧会污染另一个分支。
 *          这里提供视频帧、音频帧的深拷贝：原始数据/码流数据完整复制，
 *          元数据也复制一份。
 */
#pragma once
#ifndef MEDIAFILTER2_FRAME_FRAME_CLONE_H_
#define MEDIAFILTER2_FRAME_FRAME_CLONE_H_

#include "mediafilter2/frame/audio_data.h"
#include "mediafilter2/frame/video_data.h"

namespace zMedia
{

/// 深拷贝一帧视频数据；失败返回 nullptr
VideoData::SPtr cloneVideoFrame(const VideoData::SPtr& source);

/// 深拷贝一帧音频数据；失败返回 nullptr
AudioData::SPtr cloneAudioFrame(const AudioData::SPtr& source);

} // namespace zMedia

#endif // MEDIAFILTER2_FRAME_FRAME_CLONE_H_
