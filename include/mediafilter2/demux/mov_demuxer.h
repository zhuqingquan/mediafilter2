/*
 * @file    mov_demuxer.h
 * @brief   QuickTime MOV 的 demuxer 入口。
 *
 *          MOV 与 MP4 共享 ISO BMFF 解析器（支持 QuickTime audio sample entry
 *          version 0/1、wave/esds、hvc1/avc1 等），因此 MovDemuxer 是
 *          Mp4Demuxer 的别名，避免复制一套 1000+ 行的容器解析代码。
 *          需要自动识别容器时使用 MediaDemuxer；已知是 MOV 时可直接用
 *          MovDemuxer。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_MOV_DEMUXER_H_
#define MEDIAFILTER2_DEMUX_MOV_DEMUXER_H_

#include "mediafilter2/demux/mp4_demuxer.h"

namespace zMedia
{

using MovDemuxer = Mp4Demuxer;
using MovTrackInfo = DemuxTrackInfo;
using MovPacket = DemuxPacket;
using MovReadStatus = DemuxReadStatus;

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_MOV_DEMUXER_H_
