/*
 * @file    media_kind.h
 * @brief   媒体类型：视频 / 音频。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_MEDIA_KIND_H_
#define MEDIAFILTER2_GRAPH_MEDIA_KIND_H_

namespace zMedia
{

enum class MediaKind
{
    Unknown = 0,
    Video,
    Audio,
};

inline const char* mediaKindName(MediaKind kind)
{
    switch (kind)
    {
    case MediaKind::Video: return "video";
    case MediaKind::Audio: return "audio";
    default:               return "unknown";
    }
}

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_MEDIA_KIND_H_
