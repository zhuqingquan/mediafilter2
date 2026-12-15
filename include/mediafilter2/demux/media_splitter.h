/*
 * @file    media_splitter.h
 * @brief   把 MP4/MOV/AVI 中的音视频轨道拆成多个裸流文件。
 *
 *          输出：
 *            - H.264 -> Annex-B .h264（MP4/MOV 的 length-prefixed 会转封装；
 *              AVI 已有的 Annex-B 直接透传）
 *            - H.265 -> Annex-B .h265
 *            - AAC   -> ADTS .aac
 *            - MP3   -> raw .mp3
 *            - MJPEG -> raw .mjpeg
 *            - MPEG-4 Visual -> raw .m4v
 *            - PCM   -> WAVE .wav
 *
 *          不依赖 FFmpeg 等第三方音视频库。输出文件命名：
 *              <outputDir>/<inputStem>.track<trackId>.<ext>
 *
 *          拆流过程中任何一步失败都会清理本次写入的输出文件（overwrite=true 时
 *          也包括已被覆盖的旧文件），不留下半成品。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_MEDIA_SPLITTER_H_
#define MEDIAFILTER2_DEMUX_MEDIA_SPLITTER_H_

#include <cstdint>
#include <string>
#include <vector>

#include "mediafilter2/demux/media_demuxer.h"

namespace zMedia
{

struct MediaSplitOptions
{
    bool overwrite = false;     ///< 覆盖已存在的输出文件
    bool extractVideo = true;   ///< 处理视频轨道
    bool extractAudio = true;   ///< 处理音频轨道
};

struct MediaSplitTrackResult
{
    uint32_t trackId = 0;
    MediaKind kind = MediaKind::Unknown;
    uint32_t fourcc = FOURCC_Unknown;
    std::string outputPath;

    uint64_t sampleCount = 0;
    uint64_t writtenSamples = 0;
    uint64_t framesWritten = 0;
    uint64_t keyframes = 0;
    uint64_t payloadBytes = 0;
    uint64_t bytesWritten = 0;
    bool success = false;
    std::string error;
};

struct MediaSplitResult
{
    std::vector<MediaSplitTrackResult> tracks;
};

/**
 * @brief 把 inputPath（MP4/MOV/AVI 自动识别）中选中的音视频轨道拆成裸流文件。
 *
 * @param outputDir 必须已存在且是目录；本函数不创建目录
 * @param options   轨道选择 / 覆盖策略
 * @param result    每个选中轨道的结果；失败时也尽量写入原因
 * @param error     失败时的第一条错误（含轨道/路径信息）
 * @return 所有选中轨道都成功时返回 true
 *
 * 选中的轨道只要有一个不支持拆流，整个调用在创建输出文件前失败。
 */
class MediaSplitter
{
public:
    static bool split(const std::string& inputPath,
                      const std::string& outputDir,
                      const MediaSplitOptions& options,
                      MediaSplitResult& result,
                      std::string* error = nullptr);
};

/// 生成裸流输出文件名（不含目录），规则见文件头说明
std::string demuxSplitOutputFileName(const std::string& inputPath,
                                     const DemuxTrackInfo& track);

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_MEDIA_SPLITTER_H_
