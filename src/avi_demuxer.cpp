/*
 * @file    avi_demuxer.cpp
 * @brief   AVI（RIFF）demuxer 实现：容器解析、stream 头、movi 扫描与 packet 读取。
 *
 *          依赖：标准 C++17 + POSIX mmap；不依赖 FFmpeg 等第三方音视频库。
 */
#include "mediafilter2/demux/avi_demuxer.h"

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <exception>
#include <limits>
#include <utility>
#include <vector>

#include "demux_codec_config.h"
#include "demux_file.h"

namespace zMedia
{
namespace
{

constexpr uint32_t makeTag(char a, char b, char c, char d)
{
    return static_cast<uint32_t>(static_cast<uint8_t>(a))
         | (static_cast<uint32_t>(static_cast<uint8_t>(b)) << 8)
         | (static_cast<uint32_t>(static_cast<uint8_t>(c)) << 16)
         | (static_cast<uint32_t>(static_cast<uint8_t>(d)) << 24);
}

constexpr uint32_t kRiff = makeTag('R', 'I', 'F', 'F');
constexpr uint32_t kAvi = makeTag('A', 'V', 'I', ' ');
constexpr uint32_t kAvix = makeTag('A', 'V', 'I', 'X');
constexpr uint32_t kList = makeTag('L', 'I', 'S', 'T');
constexpr uint32_t kHdrl = makeTag('h', 'd', 'r', 'l');
constexpr uint32_t kStrl = makeTag('s', 't', 'r', 'l');
constexpr uint32_t kStrh = makeTag('s', 't', 'r', 'h');
constexpr uint32_t kStrf = makeTag('s', 't', 'r', 'f');
constexpr uint32_t kAvih = makeTag('a', 'v', 'i', 'h');
constexpr uint32_t kMovi = makeTag('m', 'o', 'v', 'i');
constexpr uint32_t kIdx1 = makeTag('i', 'd', 'x', '1');
constexpr uint32_t kRec = makeTag('r', 'e', 'c', ' ');
constexpr uint32_t kVids = makeTag('v', 'i', 'd', 's');
constexpr uint32_t kAuds = makeTag('a', 'u', 'd', 's');

constexpr uint32_t kWaveFormatPcm = 0x0001;
constexpr uint32_t kWaveFormatMp3 = 0x0055;
constexpr uint32_t kWaveFormatAac = 0x00FF;
constexpr uint32_t kAviKeyframeFlag = 0x00000010;
constexpr uint32_t kAviListFlag = 0x00000001;

constexpr uint32_t kMaxSamples = 50000000;

uint16_t readLE16(const uint8_t* p)
{
    return static_cast<uint16_t>(static_cast<uint16_t>(p[0])
                                 | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readLE32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

int32_t readLEI32(const uint8_t* p)
{
    return static_cast<int32_t>(readLE32(p));
}

uint32_t readBE32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24)
         | (static_cast<uint32_t>(p[1]) << 16)
         | (static_cast<uint32_t>(p[2]) << 8)
         | static_cast<uint32_t>(p[3]);
}

bool fail(std::string& error, const std::string& message)
{
    error = message;
    return false;
}

std::string tagText(uint32_t tag)
{
    char text[4] = {
        static_cast<char>(tag & 0xFF),
        static_cast<char>((tag >> 8) & 0xFF),
        static_cast<char>((tag >> 16) & 0xFF),
        static_cast<char>((tag >> 24) & 0xFF),
    };
    for (char& c : text)
    {
        if (c < 0x20 || c > 0x7E)
            c = '?';
    }
    return std::string(text, 4);
}

uint32_t upperTag(uint32_t tag)
{
    uint32_t result = 0;
    for (int i = 0; i < 4; ++i)
    {
        uint8_t value = static_cast<uint8_t>((tag >> (8 * i)) & 0xFF);
        if (value >= 'a' && value <= 'z')
            value = static_cast<uint8_t>(value - 'a' + 'A');
        result |= static_cast<uint32_t>(value) << (8 * i);
    }
    return result;
}

struct Chunk
{
    uint64_t header = 0;
    uint64_t payload = 0;
    uint64_t end = 0;
    uint64_t next = 0;
    uint32_t type = 0;
    uint32_t size = 0;
};

bool readChunk(const uint8_t* data, uint64_t limit, uint64_t offset, Chunk& out,
               std::string& error)
{
    if (offset > limit || limit - offset < 8)
        return fail(error, "chunk 头不完整：偏移 " + std::to_string(offset));

    const uint32_t size = readLE32(data + offset + 4);
    const uint64_t end = offset + 8 + size;
    if (end > limit)
    {
        return fail(error, "chunk '" + tagText(readLE32(data + offset)) + "' 越界：偏移 "
                               + std::to_string(offset) + "，大小 " + std::to_string(size));
    }

    out.header = offset;
    out.payload = offset + 8;
    out.end = end;
    out.type = readLE32(data + offset);
    out.size = size;
    out.next = end;
    if ((size & 1U) != 0 && end < limit)
        out.next = end + 1;
    return true;
}

uint32_t listTypeOf(const uint8_t* data, const Chunk& chunk)
{
    return chunk.size >= 4 ? readLE32(data + chunk.payload) : 0;
}

struct RiffChunk
{
    Chunk chunk;
    uint32_t form = 0;
};

struct StreamHeader
{
    uint32_t type = 0;
    uint32_t handler = 0;
    uint32_t flags = 0;
    uint32_t initialFrames = 0;
    uint32_t scale = 0;
    uint32_t rate = 0;
    uint32_t start = 0;
    uint32_t length = 0;
    uint32_t suggestedBufferSize = 0;
    uint32_t quality = 0;
    uint32_t sampleSize = 0;
};

struct AviMainHeader
{
    uint32_t microSecPerFrame = 0;
    uint32_t totalFrames = 0;
    uint32_t streams = 0;
    uint32_t width = 0;
    uint32_t height = 0;
};

struct AviStream
{
    uint32_t index = 0;
    uint32_t type = 0;
    uint32_t handler = 0;
    bool isVideo = false;
    bool isAudio = false;

    uint32_t scale = 0;
    uint32_t rate = 0;
    uint32_t length = 0;
    uint32_t sampleSize = 0;
    uint32_t videoFrameDuration = 0;

    uint32_t formatTag = 0;
    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    uint32_t avgBytesPerSec = 0;
    uint32_t blockAlign = 0;
    uint32_t bitsPerSample = 0;

    std::vector<uint8_t> codecExtra;

    int trackIndex = -1;
    uint64_t nextDts = 0;
    uint64_t nextSampleIndex = 0;
    uint64_t nonEmptySamples = 0;
    uint64_t totalBytes = 0;
};

struct AviSample
{
    uint64_t headerOffset = 0;
    uint64_t payloadOffset = 0;
    uint32_t size = 0;
    uint32_t streamIndex = 0;
    bool keyframe = false;
    bool keyframeKnown = false;
};

struct MoviRange
{
    uint64_t base = 0;
    uint64_t begin = 0;
    uint64_t end = 0;
};

struct Idx1Range
{
    uint64_t payload = 0;
    uint64_t end = 0;
    uint64_t base = 0;
    bool baseKnown = false;
};

uint32_t canonicalVideoCodec(uint32_t compression, uint32_t handler)
{
    auto map = [](uint32_t tag) -> uint32_t {
        switch (upperTag(tag))
        {
        case makeTag('H', '2', '6', '4'):
        case makeTag('X', '2', '6', '4'):
        case makeTag('A', 'V', 'C', '1'):
        case makeTag('D', 'A', 'V', 'C'):
            return FOURCC_H264;
        case makeTag('H', 'E', 'V', 'C'):
        case makeTag('H', '2', '6', '5'):
        case makeTag('H', 'V', 'C', '1'):
        case makeTag('H', 'E', 'V', '1'):
            return FOURCC_H265;
        case makeTag('F', 'M', 'P', '4'):
        case makeTag('X', 'V', 'I', 'D'):
        case makeTag('D', 'I', 'V', 'X'):
        case makeTag('D', 'X', '5', '0'):
        case makeTag('M', 'P', '4', 'V'):
        case makeTag('M', '4', 'S', '2'):
            return FOURCC_MPEG4;
        case makeTag('M', 'J', 'P', 'G'):
        case makeTag('J', 'P', 'E', 'G'):
            return FOURCC_MJPG;
        default:
            return FOURCC_Unknown;
        }
    };

    uint32_t codec = map(compression);
    if (codec == FOURCC_Unknown)
        codec = map(handler);
    return codec;
}

bool parseStrfVideo(const uint8_t* data, const Chunk& chunk, uint32_t handler,
                    AviStream& stream, DemuxTrackInfo& info, std::string& error)
{
    if (chunk.size < 40)
        return fail(error, "视频 strf 太短");
    const uint8_t* p = data + chunk.payload;
    const uint32_t biSize = readLE32(p);
    const int32_t rawWidth = readLEI32(p + 4);
    const int32_t rawHeight = readLEI32(p + 8);
    const uint32_t width = rawWidth < 0
                               ? static_cast<uint32_t>(-static_cast<int64_t>(rawWidth))
                               : static_cast<uint32_t>(rawWidth);
    const uint32_t height = rawHeight < 0
                                ? static_cast<uint32_t>(-static_cast<int64_t>(rawHeight))
                                : static_cast<uint32_t>(rawHeight);
    const uint32_t compression = readLE32(p + 16);

    uint64_t extraOffset = 40;
    if (biSize >= 40 && biSize <= chunk.size)
        extraOffset = biSize;
    if (extraOffset < chunk.size)
    {
        stream.codecExtra.assign(data + chunk.payload + extraOffset,
                                 data + chunk.payload + chunk.size);
    }

    info.width = width;
    info.height = height;
    info.sampleEntry = compression != 0 ? compression : handler;
    info.extractable = false;
    info.framing = DemuxFraming::Unknown;

    const uint32_t codec = canonicalVideoCodec(compression, handler);
    info.fourcc = codec;
    if (codec == FOURCC_H264 || codec == FOURCC_H265)
    {
        // framing / parameterSets 在扫描首帧后确定（Annex-B 或 avcC/hvcC）
    }
    else if (codec == FOURCC_MJPG || codec == FOURCC_MPEG4)
    {
        info.framing = DemuxFraming::Raw;
        info.extractable = true;
    }
    else
    {
        info.extractError = "不支持的 AVI 视频编码 FourCC '"
                          + tagText(compression != 0 ? compression : handler) + "'";
    }
    return true;
}

bool parseStrfAudio(const uint8_t* data, const Chunk& chunk, const StreamHeader& header,
                    AviStream& stream, DemuxTrackInfo& info, std::string& error)
{
    if (chunk.size < 16)
        return fail(error, "音频 strf 太短");
    const uint8_t* p = data + chunk.payload;
    const uint32_t formatTag = readLE16(p);
    const uint32_t channels = readLE16(p + 2);
    const uint32_t sampleRate = readLE32(p + 4);
    const uint32_t avgBytesPerSec = readLE32(p + 8);
    const uint32_t blockAlign = readLE16(p + 12);
    const uint32_t bitsPerSample = readLE16(p + 14);

    const uint8_t* extra = nullptr;
    uint64_t extraSize = 0;
    if (chunk.size >= 18)
    {
        const uint32_t cbSize = readLE16(p + 16);
        extra = p + 18;
        extraSize = std::min<uint64_t>(cbSize, chunk.size - 18);
    }

    stream.formatTag = formatTag;
    stream.channels = channels;
    stream.sampleRate = sampleRate;
    stream.avgBytesPerSec = avgBytesPerSec;
    stream.blockAlign = blockAlign;
    stream.bitsPerSample = bitsPerSample;

    info.sampleEntry = formatTag;
    info.channels = channels;
    info.sampleRate = sampleRate;
    info.bitsPerSample = bitsPerSample;
    info.blockAlign = blockAlign;
    info.timescale = sampleRate != 0 ? sampleRate : (header.rate != 0 ? header.rate : 1);
    info.extractable = false;
    info.framing = DemuxFraming::Unknown;

    switch (formatTag)
    {
    case kWaveFormatPcm:
    {
        if (channels == 0 || sampleRate == 0 || blockAlign == 0
            || (bitsPerSample != 8 && bitsPerSample != 16
                && bitsPerSample != 24 && bitsPerSample != 32))
        {
            info.extractError = "不支持的 AVI PCM 参数（channels/sampleRate/blockAlign/bits）";
            break;
        }
        info.fourcc = FOURCC_PCM;
        info.framing = DemuxFraming::Raw;
        info.extractable = true;
        break;
    }
    case kWaveFormatMp3:
    {
        if (channels == 0 || sampleRate == 0)
        {
            info.extractError = "AVI MP3 缺少 channels/sampleRate";
            break;
        }
        info.fourcc = FOURCC_MP3;
        info.framing = DemuxFraming::Raw;
        info.extractable = true;
        break;
    }
    case kWaveFormatAac:
    {
        info.fourcc = FOURCC_AAC;
        if (extra == nullptr || extraSize < 2)
        {
            info.extractError = "AVI AAC 缺少 AudioSpecificConfig";
            break;
        }
        std::string ascError;
        if (!demux_internal::parseAudioSpecificConfig(extra, extraSize, info, ascError))
        {
            info.extractError = ascError.empty() ? "AVI AAC AudioSpecificConfig 非法" : ascError;
            break;
        }
        info.codecConfig.assign(extra, extra + extraSize);
        info.framing = DemuxFraming::Raw;
        info.extractable = true;
        break;
    }
    default:
        info.extractError = "不支持的 AVI 音频格式 tag 0x"
                          + [formatTag]() {
                                static const char kHex[] = "0123456789abcdef";
                                std::string text(4, '0');
                                for (int i = 0; i < 4; ++i)
                                    text[3 - i] = kHex[(formatTag >> (4 * i)) & 0xF];
                                return text;
                            }();
        break;
    }
    return true;
}

bool parseStrl(const uint8_t* data, const Chunk& strl, std::vector<AviStream>& streams,
               std::vector<DemuxTrackInfo>& tracks, std::string& error)
{
    Chunk strh;
    Chunk strf;
    bool hasStrh = false;
    bool hasStrf = false;

    uint64_t offset = strl.payload + 4;
    while (offset < strl.end)
    {
        Chunk child;
        if (!readChunk(data, strl.end, offset, child, error))
            return false;
        if (child.type == kStrh && !hasStrh)
        {
            strh = child;
            hasStrh = true;
        }
        else if (child.type == kStrf && !hasStrf)
        {
            strf = child;
            hasStrf = true;
        }
        offset = child.next;
    }
    if (!hasStrh)
        return fail(error, "strl 缺少 strh");

    if (strh.size < 48)
        return fail(error, "strh 太短");
    const uint8_t* hp = data + strh.payload;
    StreamHeader header;
    header.type = readLE32(hp);
    header.handler = readLE32(hp + 4);
    header.flags = readLE32(hp + 8);
    header.initialFrames = readLE32(hp + 16);
    header.scale = readLE32(hp + 20);
    header.rate = readLE32(hp + 24);
    header.start = readLE32(hp + 28);
    header.length = readLE32(hp + 32);
    header.suggestedBufferSize = readLE32(hp + 36);
    header.quality = readLE32(hp + 40);
    header.sampleSize = readLE32(hp + 44);

    AviStream stream;
    stream.index = static_cast<uint32_t>(streams.size());
    stream.type = header.type;
    stream.handler = header.handler;
    stream.scale = header.scale;
    stream.rate = header.rate;
    stream.length = header.length;
    stream.sampleSize = header.sampleSize;
    stream.isVideo = header.type == kVids;
    stream.isAudio = header.type == kAuds;

    if (!stream.isVideo && !stream.isAudio)
    {
        streams.push_back(std::move(stream));
        return true;
    }
    if (!hasStrf)
        return fail(error, "strl 缺少 strf");

    DemuxTrackInfo info;
    info.trackId = stream.index + 1;
    info.kind = stream.isVideo ? MediaKind::Video : MediaKind::Audio;
    info.extractable = false;

    if (stream.isVideo)
    {
        if (!parseStrfVideo(data, strf, header.handler, stream, info, error))
            return false;
        info.timescale = header.rate != 0 ? header.rate : 25;
        stream.videoFrameDuration = header.scale != 0 ? header.scale : 1;
        const uint64_t frameDuration = stream.videoFrameDuration;
        if (frameDuration > std::numeric_limits<uint32_t>::max())
            return fail(error, "视频帧时长超出范围");
    }
    else
    {
        if (!parseStrfAudio(data, strf, header, stream, info, error))
            return false;
    }

    stream.trackIndex = static_cast<int>(tracks.size());
    tracks.push_back(std::move(info));
    streams.push_back(std::move(stream));
    return true;
}

bool parseHdrl(const uint8_t* data, const Chunk& hdrl, std::vector<AviStream>& streams,
               std::vector<DemuxTrackInfo>& tracks, std::string& error)
{
    AviMainHeader avih;
    bool haveAvih = false;
    std::vector<Chunk> strls;

    uint64_t offset = hdrl.payload + 4;
    while (offset < hdrl.end)
    {
        Chunk child;
        if (!readChunk(data, hdrl.end, offset, child, error))
            return false;
        if (child.type == kAvih && !haveAvih)
        {
            if (child.size < 40)
                return fail(error, "avih 太短");
            const uint8_t* p = data + child.payload;
            avih.microSecPerFrame = readLE32(p);
            avih.totalFrames = readLE32(p + 16);
            avih.streams = readLE32(p + 24);
            avih.width = readLE32(p + 32);
            avih.height = readLE32(p + 36);
            haveAvih = true;
        }
        else if (child.type == kList)
        {
            if (child.size < 4)
                return fail(error, "LIST 头太短");
            if (listTypeOf(data, child) == kStrl)
                strls.push_back(child);
        }
        offset = child.next;
    }

    if (strls.empty())
        return fail(error, "hdrl 中没有 strl");

    for (const Chunk& strl : strls)
    {
        if (!parseStrl(data, strl, streams, tracks, error))
            return false;
    }

    // avih 中的宽高作为视频 strf 宽高为 0 时的回退。
    if (haveAvih)
    {
        for (const AviStream& stream : streams)
        {
            if (!stream.isVideo || stream.trackIndex < 0)
                continue;
            DemuxTrackInfo& info = tracks[static_cast<size_t>(stream.trackIndex)];
            if (info.width == 0)
                info.width = avih.width;
            if (info.height == 0)
                info.height = avih.height;
        }
    }
    return true;
}

} // namespace

// ------------------------------------------------------------------ Impl

struct AviDemuxer::Impl
{
    std::string path;
    const uint8_t* data = nullptr;
    uint64_t size = 0;

    std::vector<AviStream> streams;
    std::vector<DemuxTrackInfo> tracks;
    std::vector<AviSample> samples;
    size_t nextSample = 0;
    DemuxStatistics stats;

    ~Impl() { close(); }

    void close()
    {
        if (data != nullptr)
        {
            demux_internal::unmapReadOnlyFile(data, size);
            data = nullptr;
        }
        size = 0;
        streams.clear();
        tracks.clear();
        samples.clear();
        nextSample = 0;
        stats = DemuxStatistics{};
    }

    bool open(const std::string& filePath, std::string* errorOut);

    bool scanMoviRange(uint64_t begin, uint64_t end, std::string& error);
    bool applyIdx1(const std::vector<Idx1Range>& ranges, std::string& error);
    bool finalizeTracks(std::string& error);
    DemuxReadStatus readNextPacket(DemuxPacket& packet, std::string* error);
    void rewind();

private:
    void addSample(const Chunk& chunk, uint32_t streamIndex);
};

bool AviDemuxer::Impl::scanMoviRange(uint64_t begin, uint64_t end, std::string& error)
{
    uint64_t offset = begin;
    while (offset < end)
    {
        Chunk child;
        if (!readChunk(data, end, offset, child, error))
            return false;
        if (child.type == kList)
        {
            if (child.size < 4)
                return fail(error, "movi 内 LIST 头太短");
            if (listTypeOf(data, child) == kRec)
            {
                if (!scanMoviRange(child.payload + 4, child.end, error))
                    return false;
            }
            offset = child.next;
            continue;
        }

        const uint8_t* id = data + child.header;
        const char high = static_cast<char>(id[0]);
        const char low = static_cast<char>(id[1]);
        auto hexValue = [](char c) -> int {
            if (c >= '0' && c <= '9')
                return c - '0';
            if (c >= 'a' && c <= 'f')
                return 10 + c - 'a';
            if (c >= 'A' && c <= 'F')
                return 10 + c - 'A';
            return -1;
        };
        const int hi = hexValue(high);
        const int lo = hexValue(low);
        if (hi < 0 || lo < 0)
        {
            offset = child.next;
            continue;
        }
        const uint32_t streamIndex = static_cast<uint32_t>((hi << 4) | lo);
        if (streamIndex >= streams.size())
            return fail(error, "movi chunk 引用了不存在的 stream " + std::to_string(streamIndex));

        const AviStream& stream = streams[streamIndex];
        if (!stream.isVideo && !stream.isAudio)
        {
            offset = child.next;
            continue;
        }
        const char s2 = static_cast<char>(id[2] >= 'A' && id[2] <= 'Z'
                                              ? id[2] - 'A' + 'a' : id[2]);
        const char s3 = static_cast<char>(id[3] >= 'A' && id[3] <= 'Z'
                                              ? id[3] - 'A' + 'a' : id[3]);
        const bool isVideoData = s2 == 'd' && (s3 == 'c' || s3 == 'b');
        const bool isAudioData = s2 == 'w' && s3 == 'b';
        if (!(stream.isVideo && isVideoData) && !(stream.isAudio && isAudioData))
        {
            offset = child.next;
            continue;
        }

        if (child.size != 0)
        {
            if (samples.size() >= kMaxSamples)
                return fail(error, "AVI sample 数超过实现上限（"
                                       + std::to_string(kMaxSamples) + "）");
            addSample(child, streamIndex);
        }
        offset = child.next;
    }
    return true;
}

void AviDemuxer::Impl::addSample(const Chunk& chunk, uint32_t streamIndex)
{
    AviSample sample;
    sample.headerOffset = chunk.header;
    sample.payloadOffset = chunk.payload;
    sample.size = chunk.size;
    sample.streamIndex = streamIndex;
    samples.push_back(sample);

    AviStream& stream = streams[streamIndex];
    ++stream.nonEmptySamples;
    stream.totalBytes += chunk.size;
}

bool AviDemuxer::Impl::applyIdx1(const std::vector<Idx1Range>& ranges, std::string& error)
{
    (void)error;
    for (const Idx1Range& range : ranges)
    {
        if (!range.baseKnown || range.end <= range.payload)
            continue;
        for (uint64_t pos = range.payload; pos + 16 <= range.end; pos += 16)
        {
            const uint8_t* entry = data + pos;
            const uint32_t flags = readLE32(entry + 4);
            if ((flags & kAviListFlag) != 0)
                continue;
            const uint64_t offset = readLE32(entry + 8);
            const uint32_t entrySize = readLE32(entry + 12);
            if (offset > size || range.base > size - offset)
                continue;
            const uint64_t absolute = range.base + offset;
            auto it = std::lower_bound(samples.begin(), samples.end(), absolute,
                                       [](const AviSample& sample, uint64_t value) {
                                           return sample.headerOffset < value;
                                       });
            if (it == samples.end() || it->headerOffset != absolute)
                continue;
            if (it->size != entrySize)
                continue;
            it->keyframeKnown = true;
            it->keyframe = (flags & kAviKeyframeFlag) != 0;
        }
    }
    return true;
}

namespace
{

bool startsWithAnnexB(const uint8_t* data, size_t size)
{
    if (size >= 4 && data[0] == 0 && data[1] == 0 && data[2] == 0 && data[3] == 1)
        return true;
    return size >= 3 && data[0] == 0 && data[1] == 0 && data[2] == 1;
}

bool tryParseCodecConfig(const std::vector<uint8_t>& extra, bool hevc,
                         DemuxTrackInfo& info, std::string& error)
{
    if (extra.empty())
        return false;

    const uint8_t marker[4] = {'h', 'v', 'c', 'C'};
    const uint8_t avcMarker[4] = {'a', 'v', 'c', 'C'};
    const uint8_t* markerPtr = hevc ? marker : avcMarker;
    auto it = std::search(extra.begin(), extra.end(), markerPtr, markerPtr + 4);
    if (it != extra.end())
    {
        const size_t typePos = static_cast<size_t>(it - extra.begin());
        if (typePos >= 4)
        {
            const uint32_t boxSize = readBE32(extra.data() + typePos - 4);
            if (boxSize >= 8 && typePos - 4 + boxSize <= extra.size())
            {
                const uint8_t* payload = extra.data() + typePos + 4;
                const uint64_t payloadSize = boxSize - 8;
                std::string localError;
                const bool ok = hevc
                                    ? demux_internal::parseHvcC(payload, payloadSize, info, localError)
                                    : demux_internal::parseAvcC(payload, payloadSize, info, localError);
                if (ok)
                {
                    info.codecConfig.assign(payload, payload + payloadSize);
                    return true;
                }
            }
        }
    }

    std::string localError;
    const bool ok = hevc ? demux_internal::parseHvcC(extra.data(), extra.size(), info, localError)
                         : demux_internal::parseAvcC(extra.data(), extra.size(), info, localError);
    if (ok)
    {
        info.codecConfig = extra;
        return true;
    }
    error = localError;
    return false;
}

bool detectKeyframe(const DemuxTrackInfo& info, const uint8_t* data, size_t size)
{
    if (info.kind != MediaKind::Video)
        return true;
    if (info.fourcc == FOURCC_MJPG)
        return true;

    if (info.fourcc == FOURCC_H264 || info.fourcc == FOURCC_H265)
    {
        const bool hevc = info.fourcc == FOURCC_H265;
        if (info.framing == DemuxFraming::NalLengthPrefixed)
        {
            const size_t prefix = info.nalLengthSize;
            if (prefix != 1 && prefix != 2 && prefix != 4)
                return false;
            size_t pos = 0;
            while (pos + prefix < size)
            {
                uint32_t length = 0;
                for (size_t i = 0; i < prefix; ++i)
                    length = (length << 8) | data[pos + i];
                pos += prefix;
                if (length == 0)
                    continue;
                if (length > size - pos)
                    return false;
                const uint8_t* nal = data + pos;
                if (hevc)
                {
                    if (length >= 2)
                    {
                        const uint32_t type = (static_cast<uint32_t>(nal[0]) >> 1) & 0x3F;
                        if (type >= 16 && type <= 23)
                            return true;
                    }
                }
                else if ((nal[0] & 0x1F) == 5)
                {
                    return true;
                }
                pos += length;
            }
            return false;
        }
        if (info.framing == DemuxFraming::AnnexB)
        {
            size_t pos = 0;
            while (pos + 3 < size)
            {
                if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1)
                {
                    const size_t nalStart = pos + 3;
                    if (nalStart >= size)
                        break;
                    if (hevc)
                    {
                        if (nalStart + 1 < size)
                        {
                            const uint32_t type =
                                (static_cast<uint32_t>(data[nalStart]) >> 1) & 0x3F;
                            if (type >= 16 && type <= 23)
                                return true;
                        }
                    }
                    else if ((data[nalStart] & 0x1F) == 5)
                    {
                        return true;
                    }
                    pos = nalStart + 1;
                }
                else
                {
                    ++pos;
                }
            }
            return false;
        }
        return false;
    }

    if (info.fourcc == FOURCC_MPEG4)
    {
        for (size_t pos = 0; pos + 4 < size; ++pos)
        {
            if (data[pos] == 0 && data[pos + 1] == 0 && data[pos + 2] == 1
                && data[pos + 3] == 0xB6)
            {
                const uint32_t codingType = (static_cast<uint32_t>(data[pos + 4]) >> 6) & 0x03;
                return codingType == 0;
            }
        }
    }
    return false;
}

uint32_t audioPacketDuration(const AviStream& stream, const DemuxTrackInfo& info,
                             size_t size)
{
    if (info.fourcc == FOURCC_PCM)
    {
        if (stream.blockAlign != 0)
        {
            const uint64_t samples = size / stream.blockAlign;
            return static_cast<uint32_t>(std::min<uint64_t>(
                std::max<uint64_t>(samples, size > 0 ? 1 : 0), 0xFFFFFFFFu));
        }
    }
    else if (info.fourcc == FOURCC_AAC)
    {
        return 1024;
    }
    else if (stream.avgBytesPerSec != 0 && info.timescale != 0)
    {
        const uint64_t duration =
            static_cast<uint64_t>(std::llround(static_cast<double>(size) * info.timescale
                                               / static_cast<double>(stream.avgBytesPerSec)));
        return static_cast<uint32_t>(std::min<uint64_t>(
            std::max<uint64_t>(duration, 1), 0xFFFFFFFFu));
    }
    if (info.fourcc == FOURCC_MP3)
        return 1152;
    return 1;
}

} // namespace

bool AviDemuxer::Impl::finalizeTracks(std::string& error)
{
    // 按文件偏移排序，保证 packet 顺序等于 movi 中的文件顺序。
    std::sort(samples.begin(), samples.end(),
              [](const AviSample& a, const AviSample& b) {
                  return a.headerOffset < b.headerOffset;
              });

    for (const AviStream& stream : streams)
    {
        if (!stream.isVideo && !stream.isAudio)
            continue;
        if (stream.trackIndex < 0)
            continue;
        DemuxTrackInfo& info = tracks[static_cast<size_t>(stream.trackIndex)];
        info.sampleCount = stream.nonEmptySamples;
        info.totalPayloadBytes = stream.totalBytes;
    }

    // 每个 stream 的第一帧（排序后）用于判断 H.264/H.265 是 Annex-B 还是
    // length-prefixed + avcC/hvcC。
    std::vector<const AviSample*> firstSamples(streams.size(), nullptr);
    for (const AviSample& sample : samples)
    {
        if (sample.streamIndex < firstSamples.size() && firstSamples[sample.streamIndex] == nullptr)
            firstSamples[sample.streamIndex] = &sample;
    }

    for (AviStream& stream : streams)
    {
        if (!stream.isVideo && !stream.isAudio)
            continue;
        if (stream.trackIndex < 0)
            continue;
        DemuxTrackInfo& info = tracks[static_cast<size_t>(stream.trackIndex)];

        if (stream.isVideo)
        {
            if (info.fourcc == FOURCC_H264 || info.fourcc == FOURCC_H265)
            {
                const AviSample* first = stream.index < firstSamples.size()
                                             ? firstSamples[stream.index]
                                             : nullptr;
                if (first == nullptr)
                {
                    info.extractable = false;
                    info.extractError = "没有视频样本";
                }
                else
                {
                    const uint8_t* payload = data + first->payloadOffset;
                    if (startsWithAnnexB(payload, first->size))
                    {
                        info.framing = DemuxFraming::AnnexB;
                        info.nalLengthSize = 0;
                        info.parameterSets.clear();
                        info.extractable = true;
                        info.extractError.clear();
                    }
                    else
                    {
                        std::string configError;
                        if (tryParseCodecConfig(stream.codecExtra,
                                                info.fourcc == FOURCC_H265, info,
                                                configError))
                        {
                            info.framing = DemuxFraming::NalLengthPrefixed;
                            info.extractable = true;
                            info.extractError.clear();
                        }
                        else
                        {
                            info.extractable = false;
                            info.extractError =
                                std::string(info.fourcc == FOURCC_H265 ? "H.265" : "H.264")
                                + " AVI 码流既不是 Annex-B，也没有可解析的 avcC/hvcC";
                        }
                    }
                }
            }
            const uint64_t frameDuration = stream.videoFrameDuration != 0
                                               ? stream.videoFrameDuration : 1;
            if (info.sampleCount != 0
                && frameDuration <= std::numeric_limits<uint64_t>::max() / info.sampleCount)
            {
                info.duration = info.sampleCount * frameDuration;
            }
        }
        else
        {
            if (info.fourcc == FOURCC_PCM)
            {
                if (stream.blockAlign != 0)
                    info.duration = info.totalPayloadBytes / stream.blockAlign;
            }
            else if (info.fourcc == FOURCC_AAC)
            {
                if (info.sampleCount <= std::numeric_limits<uint64_t>::max() / 1024)
                    info.duration = info.sampleCount * 1024;
            }
            else if (info.timescale != 0 && stream.avgBytesPerSec != 0)
            {
                info.duration = static_cast<uint64_t>(std::llround(
                    static_cast<double>(info.totalPayloadBytes) * info.timescale
                    / static_cast<double>(stream.avgBytesPerSec)));
            }
        }
    }
    (void)error;
    return true;
}

bool AviDemuxer::Impl::open(const std::string& filePath, std::string* errorOut)
{
    close();
    std::string error;
    const uint8_t* mapped = nullptr;
    uint64_t mappedSize = 0;
    if (!demux_internal::mapReadOnlyFile(filePath, mapped, mappedSize, error))
    {
        if (errorOut != nullptr)
            *errorOut = error;
        return false;
    }

    data = mapped;
    size = mappedSize;
    path = filePath;

    if (size < 12 || readLE32(data) != kRiff || readLE32(data + 8) != kAvi)
    {
        close();
        if (errorOut != nullptr)
            *errorOut = filePath + ": 不是 RIFF/AVI 文件";
        return false;
    }

    bool first = true;
    bool hdrlParsed = false;
    std::vector<MoviRange> moviRanges;
    std::vector<Idx1Range> idx1Ranges;
    std::string parseError;
    uint64_t pos = 0;

    while (pos < size)
    {
        Chunk chunk;
        if (!readChunk(data, size, pos, chunk, parseError))
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": " + parseError;
            return false;
        }
        if (chunk.type != kRiff)
        {
            if (first)
            {
                close();
                if (errorOut != nullptr)
                    *errorOut = filePath + ": 不是 RIFF/AVI 文件";
                return false;
            }
            pos = chunk.next;
            continue;
        }
        if (chunk.size < 4)
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": RIFF 头太短";
            return false;
        }
        const uint32_t form = readLE32(data + chunk.payload);
        if (first)
        {
            if (form != kAvi)
            {
                close();
                if (errorOut != nullptr)
                    *errorOut = filePath + ": 不是 RIFF/AVI 文件";
                return false;
            }
            first = false;
        }
        else if (form != kAvix && form != kAvi)
        {
            pos = chunk.next;
            continue;
        }

        std::vector<uint64_t> localMoviBases;
        std::vector<Idx1Range> localIdx1;
        uint64_t childPos = chunk.payload + 4;
        while (childPos < chunk.end)
        {
            Chunk child;
            if (!readChunk(data, chunk.end, childPos, child, parseError))
            {
                close();
                if (errorOut != nullptr)
                    *errorOut = filePath + ": " + parseError;
                return false;
            }
            if (child.type == kList)
            {
                if (child.size < 4)
                {
                    close();
                    if (errorOut != nullptr)
                        *errorOut = filePath + ": LIST 头太短";
                    return false;
                }
                const uint32_t listType = readLE32(data + child.payload);
                if (listType == kHdrl && !hdrlParsed)
                {
                    if (!parseHdrl(data, child, streams, tracks, parseError))
                    {
                        close();
                        if (errorOut != nullptr)
                            *errorOut = filePath + ": " + parseError;
                        return false;
                    }
                    hdrlParsed = true;
                }
                else if (listType == kMovi)
                {
                    localMoviBases.push_back(child.payload);
                    MoviRange range;
                    range.base = child.payload;
                    range.begin = child.payload + 4;
                    range.end = child.end;
                    moviRanges.push_back(range);
                }
            }
            else if (child.type == kIdx1)
            {
                Idx1Range range;
                range.payload = child.payload;
                range.end = child.end;
                localIdx1.push_back(range);
            }
            childPos = child.next;
        }

        if (localMoviBases.size() == 1)
        {
            for (Idx1Range& range : localIdx1)
            {
                range.base = localMoviBases.front();
                range.baseKnown = true;
            }
        }
        idx1Ranges.insert(idx1Ranges.end(), localIdx1.begin(), localIdx1.end());
        pos = chunk.next;
    }

    if (!hdrlParsed)
    {
        close();
        if (errorOut != nullptr)
            *errorOut = filePath + ": 找不到 hdrl";
        return false;
    }
    if (moviRanges.empty())
    {
        close();
        if (errorOut != nullptr)
            *errorOut = filePath + ": 找不到 movi";
        return false;
    }

    for (const MoviRange& range : moviRanges)
    {
        if (!scanMoviRange(range.begin, range.end, parseError))
        {
            close();
            if (errorOut != nullptr)
                *errorOut = filePath + ": " + parseError;
            return false;
        }
    }

    if (!applyIdx1(idx1Ranges, parseError) || !finalizeTracks(parseError))
    {
        close();
        if (errorOut != nullptr)
            *errorOut = filePath + ": " + parseError;
        return false;
    }

    nextSample = 0;
    stats = DemuxStatistics{};
    if (errorOut != nullptr)
        errorOut->clear();
    return true;
}

DemuxReadStatus AviDemuxer::Impl::readNextPacket(DemuxPacket& packet, std::string* error)
{
    while (nextSample < samples.size())
    {
        const AviSample& sample = samples[nextSample++];
        if (sample.streamIndex >= streams.size())
            continue;
        AviStream& stream = streams[sample.streamIndex];
        if (stream.trackIndex < 0)
            continue;
        DemuxTrackInfo& info = tracks[static_cast<size_t>(stream.trackIndex)];

        const uint64_t offset = sample.payloadOffset;
        if (offset > size || sample.size > size - offset)
        {
            if (error != nullptr)
                *error = "读取 AVI sample 时发现范围越界";
            return DemuxReadStatus::Error;
        }

        bool keyframe = false;
        if (info.kind == MediaKind::Audio || info.fourcc == FOURCC_MJPG)
            keyframe = true;
        else if (sample.keyframeKnown)
            keyframe = sample.keyframe;
        else
            keyframe = detectKeyframe(info, data + offset, sample.size);

        uint32_t duration = 0;
        if (info.kind == MediaKind::Video)
            duration = stream.videoFrameDuration != 0 ? stream.videoFrameDuration : 1;
        else
            duration = audioPacketDuration(stream, info, sample.size);
        if (duration == 0)
            duration = 1;

        packet = DemuxPacket{};
        packet.trackId = info.trackId;
        packet.kind = info.kind;
        packet.fourcc = info.fourcc;
        packet.sampleIndex = stream.nextSampleIndex++;
        packet.keyframe = keyframe;
        packet.dts = static_cast<int64_t>(stream.nextDts);
        packet.pts = packet.dts;
        packet.duration = duration;
        packet.data = sample.size == 0 ? nullptr : data + offset;
        packet.size = sample.size;

        stream.nextDts += duration;
        if (info.kind == MediaKind::Video)
            ++stats.videoPackets;
        else
            ++stats.audioPackets;
        if (keyframe)
            ++stats.keyframes;
        ++stats.packets;
        stats.bytes += sample.size;
        if (error != nullptr)
            error->clear();
        return DemuxReadStatus::Ok;
    }

    if (error != nullptr)
        error->clear();
    return DemuxReadStatus::Eof;
}

void AviDemuxer::Impl::rewind()
{
    nextSample = 0;
    for (AviStream& stream : streams)
    {
        stream.nextDts = 0;
        stream.nextSampleIndex = 0;
    }
    stats = DemuxStatistics{};
}

AviDemuxer::AviDemuxer() : m_impl(new Impl()) {}

AviDemuxer::~AviDemuxer() = default;

AviDemuxer::AviDemuxer(AviDemuxer&&) noexcept = default;

AviDemuxer& AviDemuxer::operator=(AviDemuxer&&) noexcept = default;

bool AviDemuxer::open(const std::string& path, std::string* error)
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

void AviDemuxer::close()
{
    m_impl->close();
}

bool AviDemuxer::isOpen() const
{
    return m_impl->data != nullptr;
}

const std::string& AviDemuxer::path() const
{
    return m_impl->path;
}

uint64_t AviDemuxer::fileSize() const
{
    return m_impl->size;
}

const std::vector<DemuxTrackInfo>& AviDemuxer::tracks() const
{
    return m_impl->tracks;
}

DemuxReadStatus AviDemuxer::readNextPacket(DemuxPacket& packet, std::string* error)
{
    if (m_impl->data == nullptr)
    {
        if (error != nullptr)
            *error = "AVI demuxer 尚未打开";
        return DemuxReadStatus::Error;
    }
    return m_impl->readNextPacket(packet, error);
}

void AviDemuxer::rewind()
{
    m_impl->rewind();
}

AviDemuxer::Statistics AviDemuxer::statistics() const
{
    return m_impl->stats;
}

void AviDemuxer::resetStatistics()
{
    m_impl->stats = DemuxStatistics{};
}

} // namespace zMedia
