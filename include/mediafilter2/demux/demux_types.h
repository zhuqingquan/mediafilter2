/*
 * @file    demux_types.h
 * @brief   容器 demux 的公共数据类型：track 元数据、packet、读取状态。
 *
 *          MP4/MOV（ISO BMFF）与 AVI 使用同一套 track/packet 描述，便于上层
 *          的拆分、benchmark 与后续解码节点复用。sample 数据始终不复制，
 *         由具体 demuxer 的 mmap 生命周期保证有效性。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_DEMUX_TYPES_H_
#define MEDIAFILTER2_DEMUX_DEMUX_TYPES_H_

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "mediafilter2/avcommon/fourcc.h"
#include "mediafilter2/graph/media_kind.h"

namespace zMedia
{

/// 已识别的容器格式
enum class DemuxFormat
{
    Unknown = 0,
    Mp4,
    Mov,
    Avi,
};

/// 读取 packet 的结果
enum class DemuxReadStatus
{
    Ok = 0,
    Eof,
    Error,
};

/// 轨道中 packet 的码流封装方式（决定 splitter 如何写裸流）
enum class DemuxFraming
{
    Unknown = 0,
    NalLengthPrefixed,  ///< H.264/H.265 sample 内是长度前缀 NAL（MP4/MOV avcC/hvcC）
    AnnexB,             ///< H.264/H.265 sample 已经是 Annex-B（常见 AVI H.264）
    Raw,                ///< codec 原生 payload（AAC access unit、MP3 帧、JPEG、MPEG-4 VOP、PCM）
    Adts,               ///< AAC 已经是 ADTS 帧
};

/// 一个音视频轨道的元数据与可拆流能力。
///
/// 时间字段（duration、Packet 的 pts/dts）以 track timescale 为单位。
/// MP4/MOV 使用 track 的媒体时间轴，AVI 使用 stream header / WAV 采样率推导的
/// 时间轴；AVI 的压缩音频时长为基于码流/平均码率的估算。
struct DemuxTrackInfo
{
    uint32_t trackId = 0;                        ///< MP4/MOV: tkhd.track_ID；AVI: stream index + 1
    MediaKind kind = MediaKind::Unknown;
    uint32_t fourcc = FOURCC_Unknown;            ///< 规范化编码：FOURCC_H264 / H265 / AAC / ...
    uint32_t sampleEntry = 0;                    ///< 容器中的编码 tag（stsd sample entry / AVI FourCC / WAV tag）
    bool extractable = false;                    ///< 是否可由 splitter 转为裸流
    std::string extractError;                    ///< extractable=false 时的原因

    uint32_t timescale = 0;
    uint64_t duration = 0;                       ///< timescale ticks
    uint64_t sampleCount = 0;
    uint64_t totalPayloadBytes = 0;              ///< 所有非空 sample 的原始码流字节数

    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t sampleRate = 0;
    uint32_t channels = 0;
    uint32_t bitsPerSample = 0;                  ///< PCM 用
    uint32_t blockAlign = 0;                     ///< PCM 用（每采样帧字节数）

    /// H.264/H.265：长度前缀字节数；Annex-B 时为 0
    uint32_t nalLengthSize = 0;

    /// 输入码流的封装方式
    DemuxFraming framing = DemuxFraming::Unknown;

    /// H.264：SPS、PPS；H.265：VPS、SPS、PPS（按写 Annex-B 的推荐顺序）
    std::vector<std::vector<uint8_t>> parameterSets;

    /// H.264/H.265 的 avcC/hvcC 原始 payload；AAC 的 AudioSpecificConfig
    std::vector<uint8_t> codecConfig;

    /// AAC AudioSpecificConfig 解析结果（供 ADTS 封装使用）
    uint32_t aacObjectType = 0;
    uint32_t aacSampleRateIndex = 0;
    uint32_t aacChannelConfiguration = 0;

    double durationSeconds() const noexcept
    {
        return timescale > 0 ? static_cast<double>(duration) / timescale : 0.0;
    }
};

/// 一个压缩 sample（不拥有内存）。data 指向 demuxer 的只读映射，
/// 在其 close()/析构前有效。
struct DemuxPacket
{
    uint32_t trackId = 0;
    MediaKind kind = MediaKind::Unknown;
    uint32_t fourcc = FOURCC_Unknown;
    uint64_t sampleIndex = 0;
    bool keyframe = false;
    int64_t dts = 0;
    int64_t pts = 0;
    uint32_t duration = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

struct DemuxStatistics
{
    uint64_t packets = 0;
    uint64_t bytes = 0;
    uint64_t videoPackets = 0;
    uint64_t audioPackets = 0;
    uint64_t keyframes = 0;
};

const char* demuxFormatName(DemuxFormat format);
const char* demuxCodecName(uint32_t fourcc);
const char* demuxCodecExtension(uint32_t fourcc);

} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_DEMUX_TYPES_H_
