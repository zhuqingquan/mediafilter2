/*
 * @file    mp4_splitter.h
 * @brief   兼容旧 API：MP4/MOV/AVI 拆流现在由 MediaSplitter 统一提供。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_MP4_SPLITTER_H_
#define MEDIAFILTER2_DEMUX_MP4_SPLITTER_H_

#include <string>

#include "mediafilter2/demux/media_splitter.h"
#include "mediafilter2/demux/mp4_demuxer.h"

namespace zMedia
{

using Mp4SplitOptions = MediaSplitOptions;
using Mp4SplitTrackResult = MediaSplitTrackResult;
using Mp4SplitResult = MediaSplitResult;
using Mp4Splitter = MediaSplitter;

inline std::string mp4SplitOutputFileName(const std::string& inputPath,
                                          const DemuxTrackInfo& track)
{
    return demuxSplitOutputFileName(inputPath, track);
}

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_MP4_SPLITTER_H_
