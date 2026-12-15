/*
 * @file    demux_codec_config.h
 * @brief   容器 demux 共用的 codec private data 解析（内部头文件）。
 *
 *          MP4/MOV 的 avcC/hvcC/ASC 与 AVI 的 AVI/AVCC/AAC extradata 共用这些
 *          解析函数；解析结果写入 DemuxTrackInfo 的 parameterSets / AAC 字段。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_CODEC_CONFIG_H_
#define MEDIAFILTER2_DEMUX_CODEC_CONFIG_H_

#include <cstdint>
#include <string>

#include "mediafilter2/demux/demux_types.h"

namespace zMedia
{
namespace demux_internal
{

/// AVCDecoderConfigurationRecord（无外层 box 头）
bool parseAvcC(const uint8_t* payload, uint64_t size, DemuxTrackInfo& info,
               std::string& error);

/// HEVCDecoderConfigurationRecord（无外层 box 头）
bool parseHvcC(const uint8_t* payload, uint64_t size, DemuxTrackInfo& info,
               std::string& error);

/// AAC AudioSpecificConfig；只接受 ADTS 可表达的 object type / channel config
bool parseAudioSpecificConfig(const uint8_t* asc, uint64_t size, DemuxTrackInfo& info,
                              std::string& error);

} // namespace demux_internal
} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_CODEC_CONFIG_H_
