/*
 * @file    demux_common.cpp
 * @brief   容器 demux 公共辅助：格式名、规范化 codec 名与裸流扩展名。
 */
#include "mediafilter2/demux/demux_types.h"

namespace zMedia
{

const char* demuxFormatName(DemuxFormat format)
{
    switch (format)
    {
    case DemuxFormat::Mp4: return "mp4";
    case DemuxFormat::Mov: return "mov";
    case DemuxFormat::Avi: return "avi";
    default:               return "unknown";
    }
}

const char* demuxCodecName(uint32_t fourcc)
{
    switch (fourcc)
    {
    case FOURCC_H264:  return "h264";
    case FOURCC_H265:  return "h265";
    case FOURCC_AAC:   return "aac";
    case FOURCC_MP3:   return "mp3";
    case FOURCC_MPEG4: return "mpeg4";
    case FOURCC_MJPG:  return "mjpeg";
    case FOURCC_PCM:   return "pcm";
    default:           return "unknown";
    }
}

const char* demuxCodecExtension(uint32_t fourcc)
{
    switch (fourcc)
    {
    case FOURCC_H264:  return "h264";
    case FOURCC_H265:  return "h265";
    case FOURCC_AAC:   return "aac";
    case FOURCC_MP3:   return "mp3";
    case FOURCC_MPEG4: return "m4v";
    case FOURCC_MJPG:  return "mjpeg";
    case FOURCC_PCM:   return "wav";
    default:           return "";
    }
}

} // namespace zMedia
