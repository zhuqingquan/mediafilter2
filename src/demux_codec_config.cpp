/*
 * @file    demux_codec_config.cpp
 * @brief   MP4/MOV/AVI 共用的 avcC/hvcC/AudioSpecificConfig 解析实现。
 */
#include "demux_codec_config.h"

#include <cstddef>
#include <utility>
#include <vector>

namespace zMedia
{
namespace demux_internal
{
namespace
{

const uint32_t kAacSampleRates[] = {
    96000, 88200, 64000, 48000, 44100, 32000,
    24000, 22050, 16000, 12000, 11025, 8000, 7350,
};

uint16_t readBE16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

bool fail(std::string& error, const std::string& message)
{
    error = message;
    return false;
}

struct BitReader
{
    const uint8_t* data = nullptr;
    size_t bitCount = 0;
    size_t bitPos = 0;

    bool get(uint32_t count, uint32_t& value)
    {
        if (count > 32 || bitPos + count > bitCount)
            return false;
        value = 0;
        for (uint32_t i = 0; i < count; ++i)
        {
            const size_t pos = bitPos++;
            value = (value << 1)
                  | static_cast<uint32_t>((data[pos >> 3] >> (7 - (pos & 7))) & 1);
        }
        return true;
    }
};

} // namespace

bool parseAvcC(const uint8_t* payload, uint64_t size, DemuxTrackInfo& info,
               std::string& error)
{
    if (size < 7)
        return fail(error, "avcC 太短");
    if (payload[0] != 1)
        return fail(error, "不支持的 avcC version " + std::to_string(payload[0]));

    const uint32_t lengthSize = (payload[4] & 0x03) + 1;
    if (lengthSize != 1 && lengthSize != 2 && lengthSize != 4)
        return fail(error, "avcC.NAL 长度前缀非法：" + std::to_string(lengthSize));

    uint64_t pos = 5;
    const uint32_t numSps = payload[pos++] & 0x1F;
    if (numSps == 0)
        return fail(error, "avcC 中没有 SPS");

    std::vector<std::vector<uint8_t>> sps;
    for (uint32_t i = 0; i < numSps; ++i)
    {
        if (size - pos < 2)
            return fail(error, "avcC SPS 长度字段越界");
        const uint16_t length = readBE16(payload + pos);
        pos += 2;
        if (length == 0 || size - pos < length)
            return fail(error, "avcC SPS 数据越界");
        if ((payload[pos] & 0x1F) != 7)
            return fail(error, "avcC 中的 SPS NAL 类型不正确");
        sps.emplace_back(payload + pos, payload + pos + length);
        pos += length;
    }

    if (pos >= size)
        return fail(error, "avcC 缺少 PPS 数量");
    const uint32_t numPps = payload[pos++];
    if (numPps == 0)
        return fail(error, "avcC 中没有 PPS");

    std::vector<std::vector<uint8_t>> pps;
    for (uint32_t i = 0; i < numPps; ++i)
    {
        if (size - pos < 2)
            return fail(error, "avcC PPS 长度字段越界");
        const uint16_t length = readBE16(payload + pos);
        pos += 2;
        if (length == 0 || size - pos < length)
            return fail(error, "avcC PPS 数据越界");
        if ((payload[pos] & 0x1F) != 8)
            return fail(error, "avcC 中的 PPS NAL 类型不正确");
        pps.emplace_back(payload + pos, payload + pos + length);
        pos += length;
    }

    info.nalLengthSize = lengthSize;
    info.parameterSets.clear();
    info.parameterSets.reserve(sps.size() + pps.size());
    for (auto& item : sps)
        info.parameterSets.push_back(std::move(item));
    for (auto& item : pps)
        info.parameterSets.push_back(std::move(item));
    return true;
}

bool parseHvcC(const uint8_t* payload, uint64_t size, DemuxTrackInfo& info,
               std::string& error)
{
    if (size < 23)
        return fail(error, "hvcC 太短");
    if (payload[0] != 1)
        return fail(error, "不支持的 hvcC version " + std::to_string(payload[0]));

    const uint32_t lengthSize = (payload[21] & 0x03) + 1;
    if (lengthSize != 1 && lengthSize != 2 && lengthSize != 4)
        return fail(error, "hvcC.NAL 长度前缀非法：" + std::to_string(lengthSize));

    const uint32_t numArrays = payload[22];
    uint64_t pos = 23;
    std::vector<std::vector<uint8_t>> vps;
    std::vector<std::vector<uint8_t>> sps;
    std::vector<std::vector<uint8_t>> pps;

    for (uint32_t array = 0; array < numArrays; ++array)
    {
        if (pos >= size)
            return fail(error, "hvcC array 头越界");
        const uint8_t header = payload[pos++];
        const uint32_t nalType = header & 0x3F;
        if (size - pos < 2)
            return fail(error, "hvcC array 的 numNalus 越界");
        const uint16_t numNalus = readBE16(payload + pos);
        pos += 2;
        if (numNalus == 0)
            return fail(error, "hvcC array 没有 NAL");
        for (uint32_t i = 0; i < numNalus; ++i)
        {
            if (size - pos < 2)
                return fail(error, "hvcC NAL 长度字段越界");
            const uint16_t length = readBE16(payload + pos);
            pos += 2;
            if (length == 0 || size - pos < length)
                return fail(error, "hvcC NAL 数据越界");
            if (nalType == 32 || nalType == 33 || nalType == 34)
            {
                std::vector<uint8_t> nal(payload + pos, payload + pos + length);
                if (nalType == 32)
                    vps.push_back(std::move(nal));
                else if (nalType == 33)
                    sps.push_back(std::move(nal));
                else
                    pps.push_back(std::move(nal));
            }
            pos += length;
        }
    }

    if (vps.empty() || sps.empty() || pps.empty())
        return fail(error, "hvcC 缺少 VPS/SPS/PPS");

    info.nalLengthSize = lengthSize;
    info.parameterSets.clear();
    info.parameterSets.reserve(vps.size() + sps.size() + pps.size());
    for (auto& item : vps)
        info.parameterSets.push_back(std::move(item));
    for (auto& item : sps)
        info.parameterSets.push_back(std::move(item));
    for (auto& item : pps)
        info.parameterSets.push_back(std::move(item));
    return true;
}

bool parseAudioSpecificConfig(const uint8_t* asc, uint64_t size, DemuxTrackInfo& info,
                              std::string& error)
{
    if (size < 2)
        return fail(error, "AudioSpecificConfig 太短");

    BitReader bits;
    bits.data = asc;
    bits.bitCount = static_cast<size_t>(size) * 8;

    uint32_t objectType = 0;
    uint32_t frequencyIndex = 0;
    uint32_t channelConfig = 0;
    uint32_t explicitRate = 0;

    if (!bits.get(5, objectType))
        return fail(error, "AudioSpecificConfig 读取 objectType 失败");
    if (objectType == 31)
    {
        uint32_t extension = 0;
        if (!bits.get(6, extension))
            return fail(error, "AudioSpecificConfig 读取 extended objectType 失败");
        objectType = 32 + extension;
    }
    if (!bits.get(4, frequencyIndex))
        return fail(error, "AudioSpecificConfig 读取采样率索引失败");
    if (frequencyIndex == 15)
    {
        if (!bits.get(24, explicitRate) || explicitRate == 0)
            return fail(error, "AudioSpecificConfig 读取显式采样率失败");
        uint32_t mapped = 15;
        for (uint32_t i = 0; i < sizeof(kAacSampleRates) / sizeof(kAacSampleRates[0]); ++i)
        {
            if (kAacSampleRates[i] == explicitRate)
            {
                mapped = i;
                break;
            }
        }
        if (mapped == 15)
            return fail(error, "AAC 显式采样率无法映射到 ADTS 索引");
        frequencyIndex = mapped;
    }
    if (!bits.get(4, channelConfig))
        return fail(error, "AudioSpecificConfig 读取 channelConfiguration 失败");

    if (objectType < 1 || objectType > 4)
        return fail(error, "AAC objectType " + std::to_string(objectType)
                               + " 无法用 ADTS 表达（仅支持 Main/LC/SSR/LTP）");
    if (channelConfig == 0 || channelConfig > 7)
        return fail(error, "AAC channelConfiguration " + std::to_string(channelConfig)
                               + " 无法用 ADTS 表达");
    if (frequencyIndex >= sizeof(kAacSampleRates) / sizeof(kAacSampleRates[0]))
        return fail(error, "AAC samplingFrequencyIndex 非法");

    info.aacObjectType = objectType;
    info.aacSampleRateIndex = frequencyIndex;
    info.aacChannelConfiguration = channelConfig;
    if (info.sampleRate == 0)
        info.sampleRate = kAacSampleRates[frequencyIndex];
    return true;
}

} // namespace demux_internal
} // namespace zMedia
