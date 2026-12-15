/*
 * @file    mp4_demuxer.cpp
 * @brief   非分片 MP4/MOV demuxer 实现。
 *
 *          依赖：标准 C++17 + POSIX mmap/open/stat；不链接 FFmpeg、GPAC、
 *          Bento4 等任何第三方容器/编解码库。
 *
 *          解析过程全部做边界检查：box 大小、描述符长度、sample table 数量、
 *          chunk 偏移与 sample 长度都会在 open() 阶段验证，避免读取时越界。
 */
#include "mediafilter2/demux/mp4_demuxer.h"
#include "demux_codec_config.h"
#include "demux_file.h"

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace zMedia
{
namespace
{

constexpr uint64_t kMaxSamples = 50000000;  ///< 单轨 sample 数上限（防恶意/损坏文件）
constexpr uint64_t kMaxChunks = 50000000;   ///< 单轨 chunk 数上限

constexpr uint32_t makeBoxType(char a, char b, char c, char d)
{
    return (static_cast<uint32_t>(static_cast<uint8_t>(a)) << 24)
         | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 16)
         | (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 8)
         | (static_cast<uint32_t>(static_cast<uint8_t>(d)));
}

constexpr uint32_t kBoxMoov = makeBoxType('m', 'o', 'o', 'v');
constexpr uint32_t kBoxMoof = makeBoxType('m', 'o', 'o', 'f');
constexpr uint32_t kBoxMvex = makeBoxType('m', 'v', 'e', 'x');
constexpr uint32_t kBoxTrak = makeBoxType('t', 'r', 'a', 'k');
constexpr uint32_t kBoxTkhd = makeBoxType('t', 'k', 'h', 'd');
constexpr uint32_t kBoxMdia = makeBoxType('m', 'd', 'i', 'a');
constexpr uint32_t kBoxMdhd = makeBoxType('m', 'd', 'h', 'd');
constexpr uint32_t kBoxHdlr = makeBoxType('h', 'd', 'l', 'r');
constexpr uint32_t kBoxMinf = makeBoxType('m', 'i', 'n', 'f');
constexpr uint32_t kBoxStbl = makeBoxType('s', 't', 'b', 'l');
constexpr uint32_t kBoxStsd = makeBoxType('s', 't', 's', 'd');
constexpr uint32_t kBoxStts = makeBoxType('s', 't', 't', 's');
constexpr uint32_t kBoxCtts = makeBoxType('c', 't', 't', 's');
constexpr uint32_t kBoxStsc = makeBoxType('s', 't', 's', 'c');
constexpr uint32_t kBoxStsz = makeBoxType('s', 't', 's', 'z');
constexpr uint32_t kBoxStco = makeBoxType('s', 't', 'c', 'o');
constexpr uint32_t kBoxCo64 = makeBoxType('c', 'o', '6', '4');
constexpr uint32_t kBoxStss = makeBoxType('s', 't', 's', 's');
constexpr uint32_t kBoxAvcC = makeBoxType('a', 'v', 'c', 'C');
constexpr uint32_t kBoxHvcC = makeBoxType('h', 'v', 'c', 'C');
constexpr uint32_t kBoxEsds = makeBoxType('e', 's', 'd', 's');
constexpr uint32_t kBoxWave = makeBoxType('w', 'a', 'v', 'e');

constexpr uint32_t kHandlerVide = makeBoxType('v', 'i', 'd', 'e');
constexpr uint32_t kHandlerSoun = makeBoxType('s', 'o', 'u', 'n');

constexpr uint32_t kSampleEntryAvc1 = makeBoxType('a', 'v', 'c', '1');
constexpr uint32_t kSampleEntryAvc3 = makeBoxType('a', 'v', 'c', '3');
constexpr uint32_t kSampleEntryHvc1 = makeBoxType('h', 'v', 'c', '1');
constexpr uint32_t kSampleEntryHev1 = makeBoxType('h', 'e', 'v', '1');
constexpr uint32_t kSampleEntryMp4a = makeBoxType('m', 'p', '4', 'a');

constexpr uint32_t kObjectTypeMpeg4Audio = 0x40;
constexpr uint32_t kObjectTypeMpeg2AacMain = 0x66;
constexpr uint32_t kObjectTypeMpeg2AacLc = 0x67;
constexpr uint32_t kObjectTypeMpeg2AacSsr = 0x68;
constexpr uint32_t kObjectTypeMp3 = 0x6B;
constexpr uint32_t kObjectTypeMpeg2Mp3 = 0x69;

uint16_t readBE16(const uint8_t* p)
{
    return static_cast<uint16_t>((static_cast<uint16_t>(p[0]) << 8) | p[1]);
}

uint32_t readBE32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24)
         | (static_cast<uint32_t>(p[1]) << 16)
         | (static_cast<uint32_t>(p[2]) << 8)
         | static_cast<uint32_t>(p[3]);
}

uint64_t readBE64(const uint8_t* p)
{
    return (static_cast<uint64_t>(readBE32(p)) << 32) | readBE32(p + 4);
}

std::string typeName(uint32_t type)
{
    char text[4] = {
        static_cast<char>((type >> 24) & 0xFF),
        static_cast<char>((type >> 16) & 0xFF),
        static_cast<char>((type >> 8) & 0xFF),
        static_cast<char>(type & 0xFF),
    };
    for (char& c : text)
    {
        if (c < 0x20 || c > 0x7E)
            c = '?';
    }
    return std::string(text, 4);
}

bool fail(std::string& error, const std::string& message)
{
    error = message;
    return false;
}

struct Box
{
    uint64_t begin = 0;
    uint64_t payload = 0;
    uint64_t end = 0;
    uint32_t type = 0;

    bool found() const { return type != 0; }
};

/// 读取 [offset, limit) 内的一个 box；size==0/1 的扩展都按 ISO BMFF 规则处理。
bool readBox(const uint8_t* data, uint64_t limit, uint64_t offset, Box& out,
             std::string& error)
{
    if (offset > limit || limit - offset < 8)
        return fail(error, "box 头不完整：偏移 " + std::to_string(offset));

    const uint64_t rawSize = readBE32(data + offset);
    const uint32_t type = readBE32(data + offset + 4);
    uint64_t header = 8;
    uint64_t size = rawSize;

    if (rawSize == 1)
    {
        if (limit - offset < 16)
            return fail(error, "box '" + typeName(type) + "' 的 64-bit 头不完整");
        size = readBE64(data + offset + 8);
        header = 16;
    }
    else if (rawSize == 0)
    {
        size = limit - offset;
    }

    if (size < header)
        return fail(error, "box '" + typeName(type) + "' 的大小非法：" + std::to_string(size));
    if (size > limit - offset)
        return fail(error, "box '" + typeName(type) + "' 越界：大小 " + std::to_string(size)
                               + "，偏移 " + std::to_string(offset)
                               + "，容器结束 " + std::to_string(limit));

    out.begin = offset;
    out.payload = offset + header;
    out.end = offset + size;
    out.type = type;
    return true;
}

/// 在 [begin,end) 的直接子 box 中查找 type；找不到时 out 清空，不视为错误。
bool findBox(const uint8_t* data, uint64_t begin, uint64_t end, uint32_t type,
             Box& out, std::string& error)
{
    out = Box{};
    uint64_t offset = begin;
    while (offset < end)
    {
        Box box;
        if (!readBox(data, end, offset, box, error))
            return false;
        if (box.type == type)
        {
            out = box;
            return true;
        }
        offset = box.end;
    }
    return true;
}

struct SttsEntry
{
    uint32_t count = 0;
    uint32_t delta = 0;
};

struct CttsEntry
{
    uint32_t count = 0;
    int64_t offset = 0;
};

struct Track
{
    Mp4TrackInfo info;

    uint32_t constantSampleSize = 0;
    std::vector<uint32_t> sampleSizes;
    std::vector<uint64_t> chunkOffsets;
    std::vector<uint32_t> chunkSampleCounts;
    std::vector<uint32_t> syncSamples;  ///< 已排序去重的 1-based sample 号
    bool hasSyncTable = false;

    std::vector<SttsEntry> stts;
    std::vector<CttsEntry> ctts;

    struct Cursor
    {
        uint64_t sample = 0;
        uint64_t sampleOffset = 0;
        uint32_t chunk = 0;
        uint32_t sampleInChunk = 0;
        uint32_t chunkSamples = 0;

        int64_t dts = 0;
        int64_t ptsOffset = 0;
        uint32_t duration = 0;
        uint32_t sttsIndex = 0;
        uint32_t sttsRemaining = 0;
        uint32_t cttsIndex = 0;
        uint32_t cttsRemaining = 0;
    } cursor;

    uint32_t sampleSizeAt(uint64_t index) const
    {
        return constantSampleSize != 0 ? constantSampleSize : sampleSizes[index];
    }

    bool keyframeAt(uint64_t index) const
    {
        if (!hasSyncTable)
            return true;
        return std::binary_search(syncSamples.begin(), syncSamples.end(),
                                  static_cast<uint32_t>(index + 1));
    }

    void resetCursor()
    {
        cursor = Cursor{};
        if (!stts.empty())
        {
            cursor.sttsRemaining = stts[0].count;
            cursor.duration = stts[0].delta;
        }
        if (!ctts.empty())
        {
            cursor.cttsRemaining = ctts[0].count;
            cursor.ptsOffset = ctts[0].offset;
        }
        if (!chunkOffsets.empty())
        {
            cursor.sampleOffset = chunkOffsets[0];
            cursor.chunkSamples = chunkSampleCounts[0];
        }
    }

    void advanceCursor()
    {
        const uint64_t sample = cursor.sample;
        if (sample >= info.sampleCount)
            return;

        const uint32_t size = sampleSizeAt(sample);
        ++cursor.sample;
        cursor.sampleOffset += size;

        ++cursor.sampleInChunk;
        if (cursor.sampleInChunk >= cursor.chunkSamples)
        {
            ++cursor.chunk;
            cursor.sampleInChunk = 0;
            if (cursor.chunk < chunkOffsets.size())
            {
                cursor.chunkSamples = chunkSampleCounts[cursor.chunk];
                cursor.sampleOffset = chunkOffsets[cursor.chunk];
            }
            else
            {
                cursor.chunkSamples = 0;
                cursor.sampleOffset = 0;
            }
        }

        cursor.dts += cursor.duration;
        if (cursor.sttsRemaining > 0)
        {
            --cursor.sttsRemaining;
            if (cursor.sttsRemaining == 0)
            {
                ++cursor.sttsIndex;
                if (cursor.sttsIndex < stts.size())
                {
                    cursor.sttsRemaining = stts[cursor.sttsIndex].count;
                    cursor.duration = stts[cursor.sttsIndex].delta;
                }
                else
                {
                    cursor.duration = 0;
                }
            }
        }

        if (!ctts.empty() && cursor.cttsRemaining > 0)
        {
            --cursor.cttsRemaining;
            if (cursor.cttsRemaining == 0)
            {
                ++cursor.cttsIndex;
                if (cursor.cttsIndex < ctts.size())
                {
                    cursor.cttsRemaining = ctts[cursor.cttsIndex].count;
                    cursor.ptsOffset = ctts[cursor.cttsIndex].offset;
                }
                else
                {
                    cursor.ptsOffset = 0;
                }
            }
        }
    }
};

bool parseTkhd(const uint8_t* data, const Box& box, uint32_t& trackId,
               uint32_t& width, uint32_t& height, std::string& error)
{
    const uint64_t length = box.end - box.payload;
    if (length < 4)
        return fail(error, "tkhd 太短");
    const uint8_t version = data[box.payload];
    uint64_t offset = 0;
    if (version == 0)
    {
        if (length < 84)
            return fail(error, "tkhd(version 0) 太短");
        trackId = readBE32(data + box.payload + 12);
        offset = 76;
    }
    else if (version == 1)
    {
        if (length < 96)
            return fail(error, "tkhd(version 1) 太短");
        trackId = readBE32(data + box.payload + 20);
        offset = 88;
    }
    else
    {
        return fail(error, "不支持的 tkhd version " + std::to_string(version));
    }

    width = readBE32(data + box.payload + offset) >> 16;
    height = readBE32(data + box.payload + offset + 4) >> 16;
    if (trackId == 0)
        return fail(error, "tkhd.track_ID 为 0");
    return true;
}

bool parseMdhd(const uint8_t* data, const Box& box, uint32_t& timescale,
               uint64_t& duration, std::string& error)
{
    const uint64_t length = box.end - box.payload;
    if (length < 4)
        return fail(error, "mdhd 太短");
    const uint8_t version = data[box.payload];
    if (version == 0)
    {
        if (length < 24)
            return fail(error, "mdhd(version 0) 太短");
        timescale = readBE32(data + box.payload + 12);
        duration = readBE32(data + box.payload + 16);
    }
    else if (version == 1)
    {
        if (length < 36)
            return fail(error, "mdhd(version 1) 太短");
        timescale = readBE32(data + box.payload + 20);
        duration = readBE64(data + box.payload + 24);
    }
    else
    {
        return fail(error, "不支持的 mdhd version " + std::to_string(version));
    }

    if (timescale == 0)
        return fail(error, "mdhd.timescale 为 0");
    return true;
}

bool parseHdlr(const uint8_t* data, const Box& box, uint32_t& handler,
               std::string& error)
{
    if (box.end - box.payload < 12)
        return fail(error, "hdlr 太短");
    handler = readBE32(data + box.payload + 8);
    return true;
}

bool parseStts(const uint8_t* data, const Box& box, std::vector<SttsEntry>& out,
               std::string& error)
{
    if (box.end - box.payload < 8)
        return fail(error, "stts 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stts version");
    const uint32_t count = readBE32(data + box.payload + 4);
    const uint64_t available = box.end - box.payload - 8;
    if (static_cast<uint64_t>(count) * 8 > available)
        return fail(error, "stts 表长度与 entry_count 不一致");

    out.clear();
    out.reserve(count);
    const uint8_t* p = data + box.payload + 8;
    for (uint32_t i = 0; i < count; ++i)
    {
        SttsEntry entry;
        entry.count = readBE32(p);
        entry.delta = readBE32(p + 4);
        p += 8;
        if (entry.count == 0)
            return fail(error, "stts entry 的 sample_count 为 0");
        out.push_back(entry);
    }
    return true;
}

bool parseCtts(const uint8_t* data, const Box& box, std::vector<CttsEntry>& out,
               std::string& error)
{
    if (box.end - box.payload < 8)
        return fail(error, "ctts 太短");
    const uint8_t version = data[box.payload];
    if (version != 0 && version != 1)
        return fail(error, "不支持的 ctts version " + std::to_string(version));
    const uint32_t count = readBE32(data + box.payload + 4);
    const uint64_t available = box.end - box.payload - 8;
    if (static_cast<uint64_t>(count) * 8 > available)
        return fail(error, "ctts 表长度与 entry_count 不一致");

    out.clear();
    out.reserve(count);
    const uint8_t* p = data + box.payload + 8;
    for (uint32_t i = 0; i < count; ++i)
    {
        CttsEntry entry;
        entry.count = readBE32(p);
        const uint32_t rawOffset = readBE32(p + 4);
        entry.offset = version == 0 ? static_cast<int64_t>(rawOffset)
                                    : static_cast<int64_t>(static_cast<int32_t>(rawOffset));
        p += 8;
        if (entry.count == 0)
            return fail(error, "ctts entry 的 sample_count 为 0");
        out.push_back(entry);
    }
    return true;
}

bool parseStsz(const uint8_t* data, const Box& box, uint32_t& constantSize,
               uint64_t& sampleCount, std::vector<uint32_t>& sizes,
               std::string& error)
{
    if (box.end - box.payload < 12)
        return fail(error, "stsz 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stsz version");
    constantSize = readBE32(data + box.payload + 4);
    sampleCount = readBE32(data + box.payload + 8);
    if (sampleCount > kMaxSamples)
        return fail(error, "sample_count 超过实现上限（" + std::to_string(kMaxSamples) + "）");

    sizes.clear();
    if (constantSize != 0)
        return true;

    const uint64_t available = box.end - box.payload - 12;
    if (sampleCount * 4 > available)
        return fail(error, "stsz sample 表长度不足");

    sizes.reserve(static_cast<size_t>(sampleCount));
    const uint8_t* p = data + box.payload + 12;
    for (uint64_t i = 0; i < sampleCount; ++i)
    {
        sizes.push_back(readBE32(p));
        p += 4;
    }
    return true;
}

bool parseChunkOffsets(const uint8_t* data, const Box& box, bool co64,
                       std::vector<uint64_t>& offsets, std::string& error)
{
    if (box.end - box.payload < 8)
        return fail(error, "stco/co64 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stco/co64 version");
    const uint32_t count = readBE32(data + box.payload + 4);
    const uint64_t entrySize = co64 ? 8 : 4;
    if (static_cast<uint64_t>(count) * entrySize > box.end - box.payload - 8)
        return fail(error, "stco/co64 表长度不足");
    if (count > kMaxChunks)
        return fail(error, "chunk_count 超过实现上限（" + std::to_string(kMaxChunks) + "）");

    offsets.clear();
    offsets.reserve(count);
    const uint8_t* p = data + box.payload + 8;
    for (uint32_t i = 0; i < count; ++i)
    {
        offsets.push_back(co64 ? readBE64(p) : readBE32(p));
        p += entrySize;
    }
    return true;
}

bool parseStss(const uint8_t* data, const Box& box, std::vector<uint32_t>& sync,
               std::string& error)
{
    if (box.end - box.payload < 8)
        return fail(error, "stss 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stss version");
    const uint32_t count = readBE32(data + box.payload + 4);
    if (static_cast<uint64_t>(count) * 4 > box.end - box.payload - 8)
        return fail(error, "stss 表长度不足");
    if (count > kMaxSamples)
        return fail(error, "stss entry_count 超过实现上限");

    sync.clear();
    sync.reserve(count);
    const uint8_t* p = data + box.payload + 8;
    for (uint32_t i = 0; i < count; ++i)
    {
        sync.push_back(readBE32(p));
        p += 4;
    }
    return true;
}

struct StscEntry
{
    uint32_t firstChunk = 0;
    uint32_t samplesPerChunk = 0;
    uint32_t sampleDescriptionIndex = 0;
};

bool parseStsc(const uint8_t* data, const Box& box, std::vector<StscEntry>& out,
               std::string& error)
{
    if (box.end - box.payload < 8)
        return fail(error, "stsc 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stsc version");
    const uint32_t count = readBE32(data + box.payload + 4);
    if (static_cast<uint64_t>(count) * 12 > box.end - box.payload - 8)
        return fail(error, "stsc 表长度不足");

    out.clear();
    out.reserve(count);
    const uint8_t* p = data + box.payload + 8;
    for (uint32_t i = 0; i < count; ++i)
    {
        StscEntry entry;
        entry.firstChunk = readBE32(p);
        entry.samplesPerChunk = readBE32(p + 4);
        entry.sampleDescriptionIndex = readBE32(p + 8);
        p += 12;
        if (entry.firstChunk == 0 || entry.samplesPerChunk == 0
            || entry.sampleDescriptionIndex == 0)
        {
            return fail(error, "stsc entry 含 0 字段");
        }
        if (!out.empty() && entry.firstChunk <= out.back().firstChunk)
            return fail(error, "stsc.first_chunk 未严格递增");
        out.push_back(entry);
    }
    if (!out.empty() && out.front().firstChunk != 1)
        return fail(error, "stsc 第一条 first_chunk 必须为 1");
    return true;
}

struct Descriptor
{
    uint8_t tag = 0;
    const uint8_t* body = nullptr;
    uint64_t size = 0;
};

bool readDescriptor(const uint8_t*& p, const uint8_t* end, Descriptor& out)
{
    if (p >= end)
        return false;
    out.tag = *p++;
    uint64_t length = 0;
    uint32_t bytes = 0;
    for (;;)
    {
        if (p >= end || bytes == 4)
            return false;
        const uint8_t b = *p++;
        length = (length << 7) | static_cast<uint64_t>(b & 0x7F);
        ++bytes;
        if ((b & 0x80) == 0)
            break;
    }
    if (length > static_cast<uint64_t>(end - p))
        return false;
    out.body = p;
    out.size = length;
    p += length;
    return true;
}

bool findDescriptor(const uint8_t* begin, const uint8_t* end, uint8_t tag,
                    Descriptor& out)
{
    const uint8_t* p = begin;
    while (p < end)
    {
        Descriptor descriptor;
        if (!readDescriptor(p, end, descriptor))
            return false;
        if (descriptor.tag == tag)
        {
            out = descriptor;
            return true;
        }
    }
    return false;
}

bool parseEsds(const uint8_t* payload, uint64_t size, Mp4TrackInfo& info,
               std::string& error)
{
    if (size < 5)
        return fail(error, "esds 太短");
    if (payload[0] != 0)
        return fail(error, "不支持的 esds version");

    const uint8_t* p = payload + 4;
    const uint8_t* end = payload + size;
    Descriptor esDesc;
    if (!findDescriptor(p, end, 0x03, esDesc))
        return fail(error, "esds 中找不到 ES_Descriptor");

    const uint8_t* body = esDesc.body;
    const uint8_t* bodyEnd = esDesc.body + esDesc.size;
    if (esDesc.size < 3)
        return fail(error, "ES_Descriptor 太短");

    const uint8_t flags = body[2];
    const uint8_t* nested = body + 3;
    if (flags & 0x80)
    {
        if (static_cast<uint64_t>(bodyEnd - nested) < 2)
            return fail(error, "ES_Descriptor streamDependence 字段越界");
        nested += 2;
    }
    if (flags & 0x40)
    {
        if (nested >= bodyEnd)
            return fail(error, "ES_Descriptor URL 字段越界");
        const uint8_t urlLength = *nested;
        nested += 1;
        if (static_cast<uint64_t>(bodyEnd - nested) < urlLength)
            return fail(error, "ES_Descriptor URL 数据越界");
        nested += urlLength;
    }
    if (flags & 0x20)
    {
        if (static_cast<uint64_t>(bodyEnd - nested) < 2)
            return fail(error, "ES_Descriptor OCR 字段越界");
        nested += 2;
    }

    Descriptor decoderDesc;
    if (!findDescriptor(nested, bodyEnd, 0x04, decoderDesc))
        return fail(error, "ES_Descriptor 中找不到 DecoderConfigDescriptor");
    if (decoderDesc.size < 13)
        return fail(error, "DecoderConfigDescriptor 太短");

    const uint8_t oti = decoderDesc.body[0];
    Descriptor specificDesc;
    const bool hasSpecific = findDescriptor(decoderDesc.body + 13,
                                            decoderDesc.body + decoderDesc.size,
                                            0x05, specificDesc);

    switch (oti)
    {
    case kObjectTypeMpeg4Audio:
        info.fourcc = FOURCC_AAC;
        if (!hasSpecific)
            return fail(error, "mp4a/esds 缺少 AAC AudioSpecificConfig");
        if (!demux_internal::parseAudioSpecificConfig(specificDesc.body, specificDesc.size, info, error))
            return false;
        info.codecConfig.assign(specificDesc.body, specificDesc.body + specificDesc.size);
        info.framing = DemuxFraming::Raw;
        return true;

    case kObjectTypeMpeg2AacMain:
    case kObjectTypeMpeg2AacLc:
    case kObjectTypeMpeg2AacSsr:
        info.fourcc = FOURCC_AAC;
        if (!hasSpecific)
            return fail(error, "mp4a/esds 缺少 AAC AudioSpecificConfig");
        if (!demux_internal::parseAudioSpecificConfig(specificDesc.body, specificDesc.size, info, error))
            return false;
        info.codecConfig.assign(specificDesc.body, specificDesc.body + specificDesc.size);
        info.framing = DemuxFraming::Raw;
        return true;

    case kObjectTypeMp3:
    case kObjectTypeMpeg2Mp3:
        info.fourcc = FOURCC_MP3;
        info.framing = DemuxFraming::Raw;
        return true;

    default:
        info.fourcc = FOURCC_Unknown;
        return fail(error, "不支持的 esds objectTypeIndication 0x"
                               + [oti]() {
                                     static const char kHex[] = "0123456789abcdef";
                                     std::string text(2, '0');
                                     text[0] = kHex[(oti >> 4) & 0xF];
                                     text[1] = kHex[oti & 0xF];
                                     return text;
                                 }());
    }
}

bool parseStsd(const uint8_t* data, const Box& box, MediaKind kind,
               Mp4TrackInfo& info, uint32_t& entryCountOut, uint32_t& width,
               uint32_t& height, std::string& error)
{
    const uint64_t length = box.end - box.payload;
    if (length < 8)
        return fail(error, "stsd 太短");
    if (data[box.payload] != 0)
        return fail(error, "不支持的 stsd version");
    const uint32_t count = readBE32(data + box.payload + 4);
    if (count == 0)
        return fail(error, "stsd.entry_count 为 0");
    entryCountOut = count;

    uint64_t offset = box.payload + 8;
    uint32_t index = 0;
    while (offset < box.end)
    {
        Box entry;
        if (!readBox(data, box.end, offset, entry, error))
            return false;
        if (index == 0)
        {
            info.sampleEntry = entry.type;
            if (kind == MediaKind::Video)
            {
                if (entry.end - entry.payload < 78)
                    return fail(error, "视频 sample entry 太短");
                width = readBE16(data + entry.payload + 24);
                height = readBE16(data + entry.payload + 26);
                const uint64_t children = entry.payload + 78;
                if (children > entry.end)
                    return fail(error, "视频 sample entry 子 box 越界");

                if (entry.type == kSampleEntryAvc1 || entry.type == kSampleEntryAvc3)
                {
                    info.fourcc = FOURCC_H264;
                    Box config;
                    if (!findBox(data, children, entry.end, kBoxAvcC, config, error))
                        return false;
                    if (!config.found())
                    {
                        info.extractable = false;
                        info.extractError = "H.264 sample entry 缺少 avcC";
                    }
                    else
                    {
                        info.codecConfig.assign(data + config.payload,
                                                data + config.payload
                                                    + (config.end - config.payload));
                        if (!demux_internal::parseAvcC(data + config.payload,
                                       config.end - config.payload, info, error))
                        {
                            info.extractable = false;
                            info.extractError = error;
                        }
                        else
                        {
                            info.extractable = true;
                            info.framing = DemuxFraming::NalLengthPrefixed;
                        }
                    }
                }
                else if (entry.type == kSampleEntryHvc1 || entry.type == kSampleEntryHev1)
                {
                    info.fourcc = FOURCC_H265;
                    Box config;
                    if (!findBox(data, children, entry.end, kBoxHvcC, config, error))
                        return false;
                    if (!config.found())
                    {
                        info.extractable = false;
                        info.extractError = "H.265 sample entry 缺少 hvcC";
                    }
                    else
                    {
                        info.codecConfig.assign(data + config.payload,
                                                data + config.payload
                                                    + (config.end - config.payload));
                        if (!demux_internal::parseHvcC(data + config.payload,
                                       config.end - config.payload, info, error))
                        {
                            info.extractable = false;
                            info.extractError = error;
                        }
                        else
                        {
                            info.extractable = true;
                            info.framing = DemuxFraming::NalLengthPrefixed;
                        }
                    }
                }
                else
                {
                    info.extractable = false;
                    info.extractError = "不支持的视频 sample entry '" + typeName(entry.type) + "'";
                }
            }
            else if (kind == MediaKind::Audio)
            {
                if (entry.end - entry.payload < 28)
                    return fail(error, "音频 sample entry 太短");
                const uint16_t version = readBE16(data + entry.payload + 8);
                info.channels = readBE16(data + entry.payload + 16);
                info.sampleRate = readBE32(data + entry.payload + 24) >> 16;
                // QuickTime SoundDescription v0: 28 字节基础字段；v1 追加 16 字节
                // （samplesPerPacket/bytesPerPacket/bytesPerFrame/bytesPerSample），
                // child atom 从 payload+44 开始。
                uint64_t children = entry.payload + 28;
                if (version == 1)
                    children += 16;

                if (version != 0 && version != 1)
                {
                    info.extractable = false;
                    info.extractError = "不支持的音频 sample entry version "
                                        + std::to_string(version);
                }
                else if (entry.type == kSampleEntryMp4a)
                {
                    if (children > entry.end)
                        return fail(error, "音频 sample entry 子 box 越界");
                    Box config;
                    if (!findBox(data, children, entry.end, kBoxEsds, config, error))
                        return false;
                    if (!config.found())
                    {
                        Box wave;
                        if (!findBox(data, children, entry.end, kBoxWave, wave, error))
                            return false;
                        if (wave.found()
                            && !findBox(data, wave.payload, wave.end, kBoxEsds, config, error))
                        {
                            return false;
                        }
                    }
                    if (!config.found())
                    {
                        info.extractable = false;
                        info.extractError = "mp4a sample entry 缺少 esds";
                    }
                    else if (!parseEsds(data + config.payload,
                                        config.end - config.payload, info, error))
                    {
                        info.extractable = false;
                        info.extractError = error;
                    }
                    else
                    {
                        info.extractable = true;
                        info.framing = DemuxFraming::Raw;
                    }
                }
                else
                {
                    info.extractable = false;
                    info.extractError = "不支持的音频 sample entry '" + typeName(entry.type) + "'";
                }
            }
        }
        ++index;
        offset = entry.end;
    }

    if (offset != box.end)
        return fail(error, "stsd 子 box 未对齐");
    if (index != count)
        return fail(error, "stsd.entry_count 与子 box 数量不一致");
    if (count != 1 && info.extractable)
    {
        info.extractable = false;
        info.extractError = "不支持多个 sample description";
    }
    return true;
}

bool uniqueTrackId(const std::vector<Track>& tracks, uint32_t trackId)
{
    for (const Track& track : tracks)
    {
        if (track.info.trackId == trackId)
            return false;
    }
    return true;
}

bool parseVideoOrAudioTrack(const uint8_t* data, uint64_t fileSize, const Box& trak,
                            const Box& mdia, MediaKind kind,
                            std::vector<Track>& tracks, std::string& error)
{

    Box tkhd;
    if (!findBox(data, trak.payload, trak.end, kBoxTkhd, tkhd, error))
        return false;
    if (!tkhd.found())
        return fail(error, "trak 缺少 tkhd");

    uint32_t trackId = 0;
    uint32_t tkhdWidth = 0;
    uint32_t tkhdHeight = 0;
    if (!parseTkhd(data, tkhd, trackId, tkhdWidth, tkhdHeight, error))
        return false;
    if (!uniqueTrackId(tracks, trackId))
        return fail(error, "trak 的 track_ID 重复：" + std::to_string(trackId));

    Box mdhd;
    if (!findBox(data, mdia.payload, mdia.end, kBoxMdhd, mdhd, error))
        return false;
    if (!mdhd.found())
        return fail(error, "mdia 缺少 mdhd");
    uint32_t timescale = 0;
    uint64_t duration = 0;
    if (!parseMdhd(data, mdhd, timescale, duration, error))
        return false;

    Box minf;
    if (!findBox(data, mdia.payload, mdia.end, kBoxMinf, minf, error))
        return false;
    if (!minf.found())
        return fail(error, "mdia 缺少 minf");
    Box stbl;
    if (!findBox(data, minf.payload, minf.end, kBoxStbl, stbl, error))
        return false;
    if (!stbl.found())
        return fail(error, "minf 缺少 stbl");

    Box stsd;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStsd, stsd, error))
        return false;
    if (!stsd.found())
        return fail(error, "stbl 缺少 stsd");

    Track track;
    track.info.trackId = trackId;
    track.info.kind = kind;
    track.info.timescale = timescale;
    track.info.duration = duration;
    track.info.extractable = false;

    uint32_t entryCount = 0;
    uint32_t stsdWidth = 0;
    uint32_t stsdHeight = 0;
    if (!parseStsd(data, stsd, kind, track.info, entryCount,
                   stsdWidth, stsdHeight, error))
    {
        return false;
    }
    if (kind == MediaKind::Video)
    {
        track.info.width = stsdWidth != 0 ? stsdWidth : tkhdWidth;
        track.info.height = stsdHeight != 0 ? stsdHeight : tkhdHeight;
    }
    if (kind == MediaKind::Audio && track.info.sampleRate == 0)
        track.info.sampleRate = timescale;

    Box stsz;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStsz, stsz, error))
        return false;
    if (!stsz.found())
        return fail(error, "stbl 缺少 stsz");
    if (!parseStsz(data, stsz, track.constantSampleSize, track.info.sampleCount,
                   track.sampleSizes, error))
    {
        return false;
    }

    Box stts;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStts, stts, error))
        return false;
    if (!stts.found())
        return fail(error, "stbl 缺少 stts");
    if (!parseStts(data, stts, track.stts, error))
        return false;
    uint64_t sttsSamples = 0;
    for (const SttsEntry& entry : track.stts)
        sttsSamples += entry.count;
    if (sttsSamples != track.info.sampleCount)
    {
        return fail(error, "stts 总 sample 数（" + std::to_string(sttsSamples)
                               + "）与 stsz（" + std::to_string(track.info.sampleCount)
                               + "）不一致");
    }

    Box ctts;
    if (!findBox(data, stbl.payload, stbl.end, kBoxCtts, ctts, error))
        return false;
    if (ctts.found())
    {
        if (!parseCtts(data, ctts, track.ctts, error))
            return false;
        uint64_t cttsSamples = 0;
        for (const CttsEntry& entry : track.ctts)
            cttsSamples += entry.count;
        if (cttsSamples > track.info.sampleCount)
        {
            return fail(error, "ctts 总 sample 数超过 stsz");
        }
    }

    Box stsc;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStsc, stsc, error))
        return false;
    if (!stsc.found())
        return fail(error, "stbl 缺少 stsc");
    std::vector<StscEntry> stscEntries;
    if (!parseStsc(data, stsc, stscEntries, error))
        return false;

    Box stco;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStco, stco, error))
        return false;
    bool co64 = false;
    if (!stco.found())
    {
        if (!findBox(data, stbl.payload, stbl.end, kBoxCo64, stco, error))
            return false;
        co64 = true;
    }
    if (!stco.found())
        return fail(error, "stbl 缺少 stco/co64");
    if (!parseChunkOffsets(data, stco, co64, track.chunkOffsets, error))
        return false;
    const uint64_t chunkCount = track.chunkOffsets.size();

    if (track.info.sampleCount == 0)
    {
        if (chunkCount != 0 || !stscEntries.empty())
            return fail(error, "空轨道却包含 chunk/stsc 数据");
    }
    else
    {
        if (chunkCount == 0)
            return fail(error, "sample_count 大于 0 但 chunk 数为 0");
        if (stscEntries.empty())
            return fail(error, "chunk 数为 " + std::to_string(chunkCount) + " 但缺少 stsc");
    }

    track.chunkSampleCounts.assign(static_cast<size_t>(chunkCount), 0);
    uint64_t mappedSamples = 0;
    size_t stscIndex = 0;
    for (uint64_t chunk = 0; chunk < chunkCount; ++chunk)
    {
        const uint64_t chunkNumber = chunk + 1;
        while (stscIndex + 1 < stscEntries.size()
               && stscEntries[stscIndex + 1].firstChunk <= chunkNumber)
        {
            ++stscIndex;
        }
        if (stscEntries[stscIndex].firstChunk > chunkNumber)
            return fail(error, "stsc 未覆盖 chunk " + std::to_string(chunkNumber));

        const StscEntry& entry = stscEntries[stscIndex];
        if (entry.sampleDescriptionIndex == 0 || entry.sampleDescriptionIndex > entryCount)
            return fail(error, "stsc.sample_description_index 越界");
        if (entryCount == 1 && entry.sampleDescriptionIndex != 1)
            return fail(error, "stsc.sample_description_index 应为 1");
        track.chunkSampleCounts[static_cast<size_t>(chunk)] = entry.samplesPerChunk;
        mappedSamples += entry.samplesPerChunk;
        if (mappedSamples > track.info.sampleCount)
            return fail(error, "stsc 映射的 sample 数超过 stsz");
    }
    if (mappedSamples != track.info.sampleCount)
    {
        return fail(error, "stsc 映射的 sample 数（" + std::to_string(mappedSamples)
                               + "）与 stsz（" + std::to_string(track.info.sampleCount)
                               + "）不一致");
    }

    // 校验每个 chunk 指向的文件范围；同时确认 sample 表索引完整。
    uint64_t sampleIndex = 0;
    uint64_t totalPayloadBytes = 0;
    for (uint64_t chunk = 0; chunk < chunkCount; ++chunk)
    {
        const uint64_t offset = track.chunkOffsets[static_cast<size_t>(chunk)];
        uint64_t total = 0;
        const uint32_t samples = track.chunkSampleCounts[static_cast<size_t>(chunk)];
        for (uint32_t i = 0; i < samples; ++i)
        {
            if (sampleIndex >= track.info.sampleCount)
                return fail(error, "sample 表实际条目数不足");
            const uint32_t sampleSize = track.sampleSizeAt(sampleIndex);
            total += sampleSize;
            totalPayloadBytes += sampleSize;
            ++sampleIndex;
        }
        if (offset > fileSize || total > fileSize - offset)
        {
            return fail(error, "chunk " + std::to_string(chunk)
                                   + " 的数据范围超出文件");
        }
    }
    if (sampleIndex != track.info.sampleCount)
        return fail(error, "sample 表实际条目数与 sample_count 不一致");
    track.info.totalPayloadBytes = totalPayloadBytes;

    Box stss;
    if (!findBox(data, stbl.payload, stbl.end, kBoxStss, stss, error))
        return false;
    if (stss.found())
    {
        track.hasSyncTable = true;
        if (!parseStss(data, stss, track.syncSamples, error))
            return false;
        for (uint32_t value : track.syncSamples)
        {
            if (value == 0 || value > track.info.sampleCount)
                return fail(error, "stss 的 sample 号越界");
        }
        std::sort(track.syncSamples.begin(), track.syncSamples.end());
        track.syncSamples.erase(
            std::unique(track.syncSamples.begin(), track.syncSamples.end()),
            track.syncSamples.end());
    }

    track.resetCursor();
    tracks.push_back(std::move(track));
    return true;
}

bool parseTrak(const uint8_t* data, uint64_t fileSize, const Box& trak,
               std::vector<Track>& tracks, std::string& error)
{
    Box mdia;
    if (!findBox(data, trak.payload, trak.end, kBoxMdia, mdia, error))
        return false;
    if (!mdia.found())
        return fail(error, "trak 缺少 mdia");

    Box hdlr;
    if (!findBox(data, mdia.payload, mdia.end, kBoxHdlr, hdlr, error))
        return false;
    if (!hdlr.found())
        return fail(error, "mdia 缺少 hdlr");
    uint32_t handler = 0;
    if (!parseHdlr(data, hdlr, handler, error))
        return false;

    MediaKind kind = MediaKind::Unknown;
    if (handler == kHandlerVide)
        kind = MediaKind::Video;
    else if (handler == kHandlerSoun)
        kind = MediaKind::Audio;
    else
        return true;  // 字幕、元数据、hint 等轨道不进入 demux 输出

    return parseVideoOrAudioTrack(data, fileSize, trak, mdia, kind, tracks, error);
}

bool parseMoov(const uint8_t* data, uint64_t fileSize, const Box& moov,
               std::vector<Track>& tracks, std::string& error)
{
    uint64_t offset = moov.payload;
    while (offset < moov.end)
    {
        Box child;
        if (!readBox(data, moov.end, offset, child, error))
            return false;
        if (child.type == kBoxMvex)
            return fail(error, "分片 MP4（mvex/moof）暂不支持");
        if (child.type == kBoxTrak)
        {
            if (!parseTrak(data, fileSize, child, tracks, error))
                return false;
        }
        offset = child.end;
    }
    return true;
}

bool mapFile(const std::string& path, std::string& error, const uint8_t*& mapped,
             uint64_t& mappedSize)
{
    return demux_internal::mapReadOnlyFile(path, mapped, mappedSize, error);
}

void unmapFile(const uint8_t* mapped, uint64_t mappedSize)
{
    demux_internal::unmapReadOnlyFile(mapped, mappedSize);
}

} // namespace

// ------------------------------------------------------------------ Impl

struct Mp4Demuxer::Impl
{
    std::string path;
    const uint8_t* data = nullptr;
    uint64_t size = 0;
    std::vector<Track> tracks;
    std::vector<Mp4TrackInfo> publicTrackInfo;
    Statistics stats;

    ~Impl() { close(); }

    void close()
    {
        if (data != nullptr)
        {
            unmapFile(data, size);
            data = nullptr;
        }
        size = 0;
        tracks.clear();
        publicTrackInfo.clear();
        stats = Statistics{};
    }

    bool open(const std::string& filePath, std::string* errorOut)
    {
        close();
        std::string error;
        const uint8_t* mapped = nullptr;
        uint64_t mappedSize = 0;
        if (!mapFile(filePath, error, mapped, mappedSize))
        {
            if (errorOut != nullptr)
                *errorOut = error;
            return false;
        }

        data = mapped;
        size = mappedSize;
        path = filePath;

        std::vector<Track> parsedTracks;
        Box moov;
        bool foundMoov = false;
        bool fragmented = false;
        std::string parseError;
        uint64_t offset = 0;
        while (offset < mappedSize)
        {
            Box box;
            if (!readBox(mapped, mappedSize, offset, box, parseError))
            {
                close();
                if (errorOut != nullptr)
                    *errorOut = filePath + ": " + parseError;
                return false;
            }
            if (box.type == kBoxMoof)
                fragmented = true;
            if (box.type == kBoxMoov)
            {
                if (foundMoov)
                {
                    close();
                    if (errorOut != nullptr)
                        *errorOut = filePath + ": 包含多个 moov box";
                    return false;
                }
                moov = box;
                foundMoov = true;
            }
            offset = box.end;
        }

        if (fragmented)
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": 分片 MP4（moof）暂不支持";
            return false;
        }
        if (!foundMoov)
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": 找不到 moov box";
            return false;
        }
        if (!parseMoov(mapped, mappedSize, moov, parsedTracks, parseError))
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": " + parseError;
            return false;
        }

        tracks = std::move(parsedTracks);
        publicTrackInfo.clear();
        publicTrackInfo.reserve(tracks.size());
        for (const Track& track : tracks)
            publicTrackInfo.push_back(track.info);
        stats = Statistics{};
        if (errorOut != nullptr)
            errorOut->clear();
        return true;
    }
};

Mp4Demuxer::Mp4Demuxer() : m_impl(new Impl()) {}

Mp4Demuxer::~Mp4Demuxer() = default;

Mp4Demuxer::Mp4Demuxer(Mp4Demuxer&&) noexcept = default;

Mp4Demuxer& Mp4Demuxer::operator=(Mp4Demuxer&&) noexcept = default;

bool Mp4Demuxer::open(const std::string& path, std::string* error)
{
    try
    {
        return m_impl->open(path, error);
    }
    catch (const std::exception& e)
    {
        close();
        if (error != nullptr)
            *error = path + ": " + e.what();
        return false;
    }
    catch (...)
    {
        close();
        if (error != nullptr)
            *error = path + ": 未知异常";
        return false;
    }
}

void Mp4Demuxer::close()
{
    m_impl->close();
}

bool Mp4Demuxer::isOpen() const
{
    return m_impl->data != nullptr;
}

const std::string& Mp4Demuxer::path() const
{
    return m_impl->path;
}

uint64_t Mp4Demuxer::fileSize() const
{
    return m_impl->size;
}

const std::vector<Mp4TrackInfo>& Mp4Demuxer::tracks() const
{
    return m_impl->publicTrackInfo;
}

Mp4ReadStatus Mp4Demuxer::readNextPacket(Mp4Packet& packet, std::string* error)
{
    if (m_impl->data == nullptr)
    {
        if (error != nullptr)
            *error = "MP4 demuxer 尚未打开";
        return Mp4ReadStatus::Error;
    }

    std::vector<Track>& tracks = m_impl->tracks;
    size_t chosen = tracks.size();
    int64_t chosenDts = 0;
    for (size_t i = 0; i < tracks.size(); ++i)
    {
        Track& track = tracks[i];
        if (track.cursor.sample >= track.info.sampleCount)
            continue;
        if (chosen == tracks.size() || track.cursor.dts < chosenDts)
        {
            chosen = i;
            chosenDts = track.cursor.dts;
        }
    }
    if (chosen == tracks.size())
    {
        if (error != nullptr)
            error->clear();
        return Mp4ReadStatus::Eof;
    }

    Track& track = tracks[chosen];
    const uint64_t sample = track.cursor.sample;
    const uint32_t sampleSize = track.sampleSizeAt(sample);
    const uint64_t offset = track.cursor.sampleOffset;
    if (offset > m_impl->size || sampleSize > m_impl->size - offset)
    {
        if (error != nullptr)
            *error = "读取 sample 时发现范围越界";
        return Mp4ReadStatus::Error;
    }

    packet = Mp4Packet{};
    packet.trackId = track.info.trackId;
    packet.kind = track.info.kind;
    packet.fourcc = track.info.fourcc;
    packet.sampleIndex = sample;
    packet.keyframe = track.keyframeAt(sample);
    packet.dts = track.cursor.dts;
    packet.pts = track.cursor.dts + track.cursor.ptsOffset;
    packet.duration = track.cursor.duration;
    packet.data = sampleSize == 0 ? nullptr : m_impl->data + offset;
    packet.size = sampleSize;
    if (error != nullptr)
        error->clear();

    if (packet.kind == MediaKind::Video)
        ++m_impl->stats.videoPackets;
    else if (packet.kind == MediaKind::Audio)
        ++m_impl->stats.audioPackets;
    if (packet.keyframe)
        ++m_impl->stats.keyframes;
    ++m_impl->stats.packets;
    m_impl->stats.bytes += sampleSize;

    track.advanceCursor();
    return Mp4ReadStatus::Ok;
}

void Mp4Demuxer::rewind()
{
    for (Track& track : m_impl->tracks)
        track.resetCursor();
    m_impl->stats = Statistics{};
}

Mp4Demuxer::Statistics Mp4Demuxer::statistics() const
{
    return m_impl->stats;
}

void Mp4Demuxer::resetStatistics()
{
    m_impl->stats = Statistics{};
}

} // namespace zMedia
