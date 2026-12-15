/*
 * @file    media_splitter.cpp
 * @brief   MP4/MOV/AVI -> 裸流文件拆分实现。
 *
 *          输出：H.264/H.265 Annex-B、AAC ADTS、MP3、MJPEG、MPEG-4 Visual、WAV(PCM)。
 *
 *          仅使用标准 C++17 与 POSIX 文件接口；不依赖任何第三方音视频库。
 */
#include "mediafilter2/demux/media_splitter.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <exception>
#include <limits>
#include <memory>
#include <utility>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#endif

namespace zMedia
{
namespace
{

constexpr size_t kWriteBufferSize = 256 * 1024;
const uint8_t kAnnexBStartCode[4] = {0x00, 0x00, 0x00, 0x01};

bool fail(std::string& error, const std::string& message)
{
    error = message;
    return false;
}

bool isDirectory(const std::string& path, std::string& error)
{
#if defined(_WIN32)
    (void)path;
    return fail(error, "拆流当前仅支持 POSIX 平台");
#else
    struct stat st {};
    if (::stat(path.c_str(), &st) != 0)
        return fail(error, "输出目录不可用：" + path + "（" + std::strerror(errno) + "）");
    if (!S_ISDIR(st.st_mode))
        return fail(error, "输出路径不是目录：" + path);
    return true;
#endif
}

std::string joinPath(const std::string& directory, const std::string& file)
{
    if (directory.empty())
        return file;
    if (directory.back() == '/')
        return directory + file;
    return directory + "/" + file;
}

std::string baseName(const std::string& path)
{
    const size_t slash = path.find_last_of("/\\");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string errnoText(int errorNumber)
{
    return std::string(std::strerror(errorNumber));
}

/// 带固定缓冲区的顺序写文件；大块写入绕过缓冲区，避免额外拷贝。
class FileWriter
{
public:
    FileWriter() = default;
    ~FileWriter() { closeQuietly(); }

    FileWriter(const FileWriter&) = delete;
    FileWriter& operator=(const FileWriter&) = delete;

    bool open(const std::string& filePath, bool overwrite, std::string& error)
    {
        if (fd_ >= 0)
            return fail(error, "输出文件已打开：" + filePath);
        buffer_.resize(kWriteBufferSize);
        used_ = 0;
        bytes_ = 0;

#if defined(_WIN32)
        (void)overwrite;
        return fail(error, "拆流当前仅支持 POSIX 平台");
#else
        int flags = O_WRONLY | O_CREAT | O_CLOEXEC;
        flags |= overwrite ? O_TRUNC : O_EXCL;
        path_ = filePath;
        fd_ = ::open(filePath.c_str(), flags, 0666);
        if (fd_ < 0)
        {
            const int saved = errno;
            path_.clear();
            return fail(error, "创建输出文件失败：" + filePath + "（"
                                   + errnoText(saved) + "）");
        }
        return true;
#endif
    }

    bool write(const void* data, size_t length, std::string& error)
    {
        if (fd_ < 0)
            return fail(error, "输出文件尚未打开");
        if (length == 0)
            return true;
        if (data == nullptr)
            return fail(error, "写入空指针");

        if (length <= buffer_.size() - used_)
        {
            std::memcpy(buffer_.data() + used_, data, length);
            used_ += length;
            bytes_ += length;
            return true;
        }

        // 大块数据直接写，且把缓冲区里已有的小段（例如 Annex-B 起始码）
        // 一起交给 writev，避免先 flush 一个 4 字节头再单独写 payload。
        // 4K 视频帧经常超过写缓冲，这个路径能明显减少小 syscall 和页缓存
        // 的非连续写。
        if (length >= buffer_.size())
        {
            if (used_ > 0)
            {
                if (!writevAll(buffer_.data(), used_, data, length, error))
                    return false;
                used_ = 0;
                bytes_ += length;
                return true;
            }
            if (!writeAll(data, length, error))
                return false;
            bytes_ += length;
            return true;
        }

        if (!flush(error))
            return false;
        std::memcpy(buffer_.data(), data, length);
        used_ = length;
        bytes_ += length;
        return true;
    }

    bool close(std::string& error)
    {
        if (fd_ < 0)
            return true;

        bool ok = flush(error);
#if !defined(_WIN32)
        const int fd = fd_;
        fd_ = -1;
        if (::close(fd) != 0 && ok)
        {
            error = "关闭输出文件失败：" + path_ + "（" + errnoText(errno) + "）";
            ok = false;
        }
#else
        fd_ = -1;
#endif
        if (ok)
            path_.clear();
        return ok;
    }

    void closeQuietly()
    {
        std::string ignored;
        close(ignored);
    }

    bool isOpen() const { return fd_ >= 0; }
    uint64_t bytesWritten() const { return bytes_; }

private:
    bool flush(std::string& error)
    {
        if (used_ == 0)
            return true;
        if (!writeAll(buffer_.data(), used_, error))
            return false;
        used_ = 0;
        return true;
    }

    bool writeAll(const void* data, size_t length, std::string& error)
    {
#if defined(_WIN32)
        (void)data;
        (void)length;
        return fail(error, "拆流当前仅支持 POSIX 平台");
#else
        const uint8_t* p = static_cast<const uint8_t*>(data);
        size_t left = length;
        while (left > 0)
        {
            const ssize_t written = ::write(fd_, p, left);
            if (written < 0)
            {
                if (errno == EINTR)
                    continue;
                return fail(error, "写入输出文件失败：" + path_ + "（"
                                       + errnoText(errno) + "）");
            }
            if (written == 0)
                return fail(error, "写入输出文件返回 0：" + path_);
            p += static_cast<size_t>(written);
            left -= static_cast<size_t>(written);
        }
        return true;
#endif
    }

    bool writevAll(const void* first, size_t firstLength, const void* second,
                   size_t secondLength, std::string& error)
    {
#if defined(_WIN32)
        (void)first;
        (void)firstLength;
        (void)second;
        (void)secondLength;
        return fail(error, "拆流当前仅支持 POSIX 平台");
#else
        iovec iov[2];
        iov[0].iov_base = const_cast<uint8_t*>(static_cast<const uint8_t*>(first));
        iov[0].iov_len = firstLength;
        iov[1].iov_base = const_cast<uint8_t*>(static_cast<const uint8_t*>(second));
        iov[1].iov_len = secondLength;
        int count = 2;
        iovec* current = iov;
        while (count > 0)
        {
            const ssize_t written = ::writev(fd_, current, count);
            if (written < 0)
            {
                if (errno == EINTR)
                    continue;
                return fail(error, "写入输出文件失败：" + path_ + "（"
                                       + errnoText(errno) + "）");
            }
            if (written == 0)
                return fail(error, "写入输出文件返回 0：" + path_);

            size_t consumed = static_cast<size_t>(written);
            while (count > 0 && consumed >= current[0].iov_len)
            {
                consumed -= current[0].iov_len;
                ++current;
                --count;
            }
            if (count > 0 && consumed > 0)
            {
                current[0].iov_base = static_cast<uint8_t*>(current[0].iov_base) + consumed;
                current[0].iov_len -= consumed;
            }
        }
        return true;
#endif
    }

    int fd_ = -1;
    std::string path_;
    std::vector<uint8_t> buffer_;
    size_t used_ = 0;
    uint64_t bytes_ = 0;
};

enum class Framing
{
    None = 0,
    NalToAnnexB,      ///< 长度前缀 NAL -> Annex-B
    Adts,             ///< raw AAC access unit -> ADTS
    Raw,              ///< 原样写 packet（Annex-B / MP3 / JPEG / MPEG-4 / ADTS）
    Wav,              ///< raw PCM，带预先写好的 WAV header
};

struct CodecPlan
{
    Framing framing = Framing::None;
    uint32_t fourcc = FOURCC_Unknown;
    uint32_t nalLengthSize = 0;
    std::vector<std::vector<uint8_t>> parameterSets;
    uint32_t aacObjectType = 0;
    uint32_t aacSampleRateIndex = 0;
    uint32_t aacChannelConfiguration = 0;
    std::string extension;

    /// 文件开头固定写入的字节（WAV header）；其余 codec 为空
    std::vector<uint8_t> preamble;

    /// 拆流结束时校验 payloadBytes 与 demuxer 的 totalPayloadBytes 一致
    uint64_t expectedPayloadBytes = 0;
};

void appendLE16(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
}

void appendLE32(std::vector<uint8_t>& out, uint32_t value)
{
    out.push_back(static_cast<uint8_t>(value & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 8) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 16) & 0xFF));
    out.push_back(static_cast<uint8_t>((value >> 24) & 0xFF));
}

bool buildWavHeader(const DemuxTrackInfo& track, std::vector<uint8_t>& header,
                    std::string& error)
{
    if (track.channels == 0 || track.channels > 0xFFFF
        || track.sampleRate == 0 || track.blockAlign == 0
        || (track.bitsPerSample != 8 && track.bitsPerSample != 16
            && track.bitsPerSample != 24 && track.bitsPerSample != 32))
    {
        return fail(error, "PCM 参数非法（channels/sampleRate/bits/blockAlign）");
    }
    if (track.blockAlign != track.channels * (track.bitsPerSample / 8))
        return fail(error, "PCM blockAlign 与 channels*bitsPerSample 不一致");
    const uint64_t byteRate = static_cast<uint64_t>(track.sampleRate) * track.blockAlign;
    if (byteRate > 0xFFFFFFFFull)
        return fail(error, "PCM byteRate 超出 WAV 32-bit 字段范围");
    if (track.totalPayloadBytes > 0xFFFFFFFFull - 36)
        return fail(error, "PCM 数据过大，当前只写标准 RIFF/WAV（<4GiB）");

    const uint32_t dataSize = static_cast<uint32_t>(track.totalPayloadBytes);
    header.clear();
    header.reserve(44);
    header.insert(header.end(), {'R', 'I', 'F', 'F'});
    appendLE32(header, dataSize + 36);
    header.insert(header.end(), {'W', 'A', 'V', 'E'});
    header.insert(header.end(), {'f', 'm', 't', ' '});
    appendLE32(header, 16);
    appendLE16(header, 1);  // PCM
    appendLE16(header, track.channels);
    appendLE32(header, track.sampleRate);
    appendLE32(header, static_cast<uint32_t>(byteRate));
    appendLE16(header, track.blockAlign);
    appendLE16(header, track.bitsPerSample);
    header.insert(header.end(), {'d', 'a', 't', 'a'});
    appendLE32(header, dataSize);
    return true;
}

bool validateH264H265ParameterSets(const DemuxTrackInfo& track, std::string& error)
{
    if (track.fourcc == FOURCC_H264)
    {
        bool hasSps = false;
        bool hasPps = false;
        for (const auto& nal : track.parameterSets)
        {
            if (nal.empty())
                return fail(error, "H.264 参数集为空");
            if ((nal[0] & 0x1F) == 7)
                hasSps = true;
            else if ((nal[0] & 0x1F) == 8)
                hasPps = true;
        }
        if (!hasSps || !hasPps)
            return fail(error, "H.264 参数集缺少 SPS 或 PPS");
    }
    else
    {
        bool hasVps = false;
        bool hasSps = false;
        bool hasPps = false;
        for (const auto& nal : track.parameterSets)
        {
            if (nal.size() < 2)
                return fail(error, "H.265 参数集为空");
            const uint32_t type = (static_cast<uint32_t>(nal[0]) >> 1) & 0x3F;
            if (type == 32)
                hasVps = true;
            else if (type == 33)
                hasSps = true;
            else if (type == 34)
                hasPps = true;
        }
        if (!hasVps || !hasSps || !hasPps)
            return fail(error, "H.265 参数集缺少 VPS/SPS/PPS");
    }
    return true;
}

bool buildCodecPlan(const DemuxTrackInfo& track, CodecPlan& plan, std::string& error)
{
    plan = CodecPlan{};
    plan.fourcc = track.fourcc;
    plan.extension = demuxCodecExtension(track.fourcc);
    plan.expectedPayloadBytes = track.totalPayloadBytes;

    if (plan.extension.empty())
    {
        return fail(error, "不支持的编码 " + std::string(demuxCodecName(track.fourcc))
                               + "（track " + std::to_string(track.trackId) + "）");
    }

    switch (track.fourcc)
    {
    case FOURCC_H264:
    case FOURCC_H265:
    {
        if (track.framing == DemuxFraming::AnnexB)
        {
            // AVI 等容器里已经保存 Annex-B；原样透传，避免重复插入参数集。
            plan.framing = Framing::Raw;
            return true;
        }
        if (track.framing != DemuxFraming::NalLengthPrefixed)
            return fail(error, "H.264/H.265 输入 framing 既不是 Annex-B 也不是长度前缀 NAL");
        plan.framing = Framing::NalToAnnexB;
        if (track.nalLengthSize != 1 && track.nalLengthSize != 2 && track.nalLengthSize != 4)
            return fail(error, "NAL 长度前缀非法");
        if (!validateH264H265ParameterSets(track, error))
            return false;
        plan.nalLengthSize = track.nalLengthSize;
        plan.parameterSets = track.parameterSets;
        return true;
    }

    case FOURCC_AAC:
    {
        if (track.framing == DemuxFraming::Adts)
        {
            plan.framing = Framing::Raw;
            return true;
        }
        if (track.framing != DemuxFraming::Raw)
            return fail(error, "AAC 输入 framing 既不是 raw access unit 也不是 ADTS");
        plan.framing = Framing::Adts;
        if (track.aacObjectType < 1 || track.aacObjectType > 4)
            return fail(error, "AAC objectType 超出 ADTS 支持范围");
        if (track.aacSampleRateIndex > 12)
            return fail(error, "AAC samplingFrequencyIndex 非法");
        if (track.aacChannelConfiguration < 1 || track.aacChannelConfiguration > 7)
            return fail(error, "AAC channelConfiguration 超出 ADTS 支持范围");
        plan.aacObjectType = track.aacObjectType;
        plan.aacSampleRateIndex = track.aacSampleRateIndex;
        plan.aacChannelConfiguration = track.aacChannelConfiguration;
        return true;
    }

    case FOURCC_MP3:
    case FOURCC_MJPG:
    case FOURCC_MPEG4:
    {
        if (track.framing != DemuxFraming::Raw)
            return fail(error, "该编码要求输入 framing 为 Raw");
        plan.framing = Framing::Raw;
        return true;
    }

    case FOURCC_PCM:
    {
        if (track.framing != DemuxFraming::Raw)
            return fail(error, "PCM 输入 framing 非法");
        if (!buildWavHeader(track, plan.preamble, error))
            return false;
        plan.framing = Framing::Wav;
        return true;
    }

    default:
        return fail(error, "不支持的编码 " + std::string(demuxCodecName(track.fourcc)));
    }
}

void buildAdtsHeader(uint32_t objectType, uint32_t frequencyIndex,
                     uint32_t channelConfig, uint32_t frameLength, uint8_t header[7])
{
    const uint32_t profile = objectType - 1;
    header[0] = 0xFF;
    header[1] = 0xF1;  // MPEG-4, layer 0, protection_absent=1
    header[2] = static_cast<uint8_t>(((profile & 0x03) << 6)
                                     | ((frequencyIndex & 0x0F) << 2)
                                     | ((channelConfig >> 2) & 0x01));
    header[3] = static_cast<uint8_t>(((channelConfig & 0x03) << 6)
                                     | ((frameLength >> 11) & 0x03));
    header[4] = static_cast<uint8_t>((frameLength >> 3) & 0xFF);
    header[5] = static_cast<uint8_t>(((frameLength & 0x07) << 5) | 0x1F);
    header[6] = 0xFC;  // buffer_fullness=0x7FF, one raw_data_block
}

struct OutputState
{
    CodecPlan plan;
    FileWriter file;
    MediaSplitTrackResult result;
    bool created = false;
};

bool writeAnnexBPacket(OutputState& state, const DemuxPacket& packet,
                       std::string& error)
{
    if (packet.size == 0)
        return true;

    if (packet.sampleIndex == 0 || packet.keyframe)
    {
        for (const auto& parameterSet : state.plan.parameterSets)
        {
            if (!state.file.write(kAnnexBStartCode, sizeof(kAnnexBStartCode), error)
                || !state.file.write(parameterSet.data(), parameterSet.size(), error))
            {
                return false;
            }
        }
    }

    const size_t prefixSize = state.plan.nalLengthSize;
    size_t pos = 0;
    while (pos < packet.size)
    {
        if (packet.size - pos < prefixSize)
            return fail(error, "track " + std::to_string(state.result.trackId)
                                   + ": NAL 长度前缀被截断");
        uint32_t nalLength = 0;
        for (size_t i = 0; i < prefixSize; ++i)
            nalLength = (nalLength << 8) | packet.data[pos + i];
        pos += prefixSize;
        if (nalLength == 0)
            continue;
        if (nalLength > packet.size - pos)
            return fail(error, "track " + std::to_string(state.result.trackId)
                                   + ": NAL 长度超过 sample 剩余字节");
        if (!state.file.write(kAnnexBStartCode, sizeof(kAnnexBStartCode), error)
            || !state.file.write(packet.data + pos, nalLength, error))
        {
            return false;
        }
        pos += nalLength;
    }
    return true;
}

bool writeAdtsPacket(OutputState& state, const DemuxPacket& packet, std::string& error)
{
    if (packet.size == 0)
        return true;

    const uint64_t frameLength = packet.size + 7;
    if (frameLength > 0x1FFF)
        return fail(error, "track " + std::to_string(state.result.trackId)
                               + ": AAC 帧过大，无法写入 ADTS");

    uint8_t header[7];
    buildAdtsHeader(state.plan.aacObjectType, state.plan.aacSampleRateIndex,
                    state.plan.aacChannelConfiguration,
                    static_cast<uint32_t>(frameLength), header);
    if (!state.file.write(header, sizeof(header), error)
        || !state.file.write(packet.data, packet.size, error))
    {
        return false;
    }
    return true;
}

bool writePacket(OutputState& state, const DemuxPacket& packet, std::string& error)
{
    bool ok = true;
    if (state.plan.framing == Framing::NalToAnnexB)
        ok = writeAnnexBPacket(state, packet, error);
    else if (state.plan.framing == Framing::Adts)
        ok = writeAdtsPacket(state, packet, error);
    else if (state.plan.framing == Framing::Raw || state.plan.framing == Framing::Wav)
    {
        if (packet.size > 0)
            ok = state.file.write(packet.data, packet.size, error);
    }
    else
        return fail(error, "输出流 framing 未初始化");

    if (!ok)
        return false;

    state.result.payloadBytes += packet.size;
    if (packet.size > 0)
    {
        ++state.result.writtenSamples;
        ++state.result.framesWritten;
        if (packet.keyframe)
            ++state.result.keyframes;
    }
    return true;
}

void cleanupOutputs(std::vector<std::unique_ptr<OutputState>>& states)
{
    for (auto& state : states)
    {
        if (!state)
            continue;
        state->file.closeQuietly();
        if (state->created && !state->result.outputPath.empty())
        {
#if !defined(_WIN32)
            ::unlink(state->result.outputPath.c_str());
#endif
        }
        state->result.success = false;
        if (state->result.error.empty())
            state->result.error = "拆流中止，输出已清理";
    }
}

} // namespace

std::string demuxSplitOutputFileName(const std::string& inputPath,
                                   const DemuxTrackInfo& track)
{
    std::string stem = baseName(inputPath);
    const size_t dot = stem.find_last_of('.');
    if (dot != std::string::npos && dot != 0)
        stem.erase(dot);
    if (stem.empty())
        stem = "input";

    const char* extension = demuxCodecExtension(track.fourcc);
    const std::string ext = extension != nullptr && extension[0] != '\0'
                                ? extension
                                : "bin";
    return stem + ".track" + std::to_string(track.trackId) + "." + ext;
}

bool MediaSplitter::split(const std::string& inputPath,
                        const std::string& outputDir,
                        const MediaSplitOptions& options,
                        MediaSplitResult& result,
                        std::string* error)
{
    result = MediaSplitResult{};
    std::string localError;
    std::string* errorOut = error != nullptr ? error : &localError;
    errorOut->clear();

    try
    {
        if (!isDirectory(outputDir, *errorOut))
            return false;

        MediaDemuxer demuxer;
        std::string demuxError;
        if (!demuxer.open(inputPath, &demuxError))
        {
            *errorOut = demuxError;
            return false;
        }

        std::vector<std::unique_ptr<OutputState>> states;

        // 输出文件一旦创建，任何异常/提前返回都不能留下半成品。
        struct OutputGuard
        {
            std::vector<std::unique_ptr<OutputState>>* states = nullptr;
            bool armed = false;
            ~OutputGuard()
            {
                if (armed && states != nullptr)
                    cleanupOutputs(*states);
            }
        } outputGuard{&states, false};

        auto finishFailure = [&](const std::string& message) -> bool {
            if (!message.empty())
                *errorOut = message;
            cleanupOutputs(states);
            outputGuard.armed = false;
            result.tracks.clear();
            for (const auto& item : states)
                result.tracks.push_back(item->result);
            return false;
        };

        bool hasUnsupported = false;
        for (const DemuxTrackInfo& track : demuxer.tracks())
        {
            if (track.kind == MediaKind::Video && !options.extractVideo)
                continue;
            if (track.kind == MediaKind::Audio && !options.extractAudio)
                continue;
            if (track.kind != MediaKind::Video && track.kind != MediaKind::Audio)
                continue;

            auto state = std::make_unique<OutputState>();
            state->result.trackId = track.trackId;
            state->result.kind = track.kind;
            state->result.fourcc = track.fourcc;
            state->result.sampleCount = track.sampleCount;
            state->result.outputPath = joinPath(
                outputDir, demuxSplitOutputFileName(inputPath, track));

            if (!track.extractable)
            {
                state->result.success = false;
                state->result.error = track.extractError.empty()
                                          ? "轨道不支持拆流"
                                          : track.extractError;
                hasUnsupported = true;
            }
            else
            {
                std::string planError;
                if (!buildCodecPlan(track, state->plan, planError))
                {
                    state->result.success = false;
                    state->result.error = planError;
                    hasUnsupported = true;
                }
                else
                {
                    state->result.success = true;
                }
            }
            states.push_back(std::move(state));
        }

        if (states.empty())
        {
            *errorOut = "没有选中可拆流的音视频轨道";
            return false;
        }
        if (hasUnsupported)
        {
            for (const auto& state : states)
            {
                result.tracks.push_back(state->result);
                if (!state->result.success && !state->result.error.empty()
                    && errorOut->empty())
                {
                    *errorOut = "track " + std::to_string(state->result.trackId)
                                + ": " + state->result.error;
                }
            }
            if (errorOut->empty())
                *errorOut = "所选轨道中有不支持的流";
            return false;
        }

        // 预检通过后才创建输出文件，避免不支持轨道导致已有输出被截断。
        for (auto& state : states)
        {
            if (!state->file.open(state->result.outputPath, options.overwrite,
                                  *errorOut))
            {
                state->result.success = false;
                state->result.error = *errorOut;
                return finishFailure(std::string());
            }
            state->created = true;
            outputGuard.armed = true;
            if (!state->plan.preamble.empty())
            {
                std::string preambleError;
                if (!state->file.write(state->plan.preamble.data(),
                                       state->plan.preamble.size(), preambleError))
                {
                    state->result.error = preambleError;
                    return finishFailure(preambleError);
                }
            }
        }

        DemuxPacket packet;
        for (;;)
        {
            std::string readError;
            const DemuxReadStatus status = demuxer.readNextPacket(packet, &readError);
            if (status == DemuxReadStatus::Eof)
                break;
            if (status == DemuxReadStatus::Error)
            {
                return finishFailure(readError.empty() ? "读取媒体 packet 失败"
                                                        : readError);
            }

            OutputState* target = nullptr;
            for (auto& state : states)
            {
                if (state->result.trackId == packet.trackId)
                {
                    target = state.get();
                    break;
                }
            }
            if (target == nullptr)
                continue;

            std::string writeError;
            if (!writePacket(*target, packet, writeError))
            {
                target->result.error = writeError;
                target->result.success = false;
                return finishFailure(writeError);
            }
        }

        for (const auto& state : states)
        {
            if (state->result.payloadBytes != state->plan.expectedPayloadBytes)
            {
                const std::string mismatch =
                    "track " + std::to_string(state->result.trackId)
                    + ": 实际写入 payload 字节数与轨道元数据不一致";
                return finishFailure(mismatch);
            }
        }

        bool closeOk = true;
        for (auto& state : states)
        {
            std::string closeError;
            if (!state->file.close(closeError))
            {
                state->result.success = false;
                state->result.error = closeError;
                if (closeOk)
                    *errorOut = closeError;
                closeOk = false;
            }
            state->result.bytesWritten = state->file.bytesWritten();
        }
        if (!closeOk)
            return finishFailure(std::string());

        result.tracks.clear();
        for (const auto& state : states)
        {
            MediaSplitTrackResult item = state->result;
            item.success = true;
            item.bytesWritten = state->file.bytesWritten();
            result.tracks.push_back(std::move(item));
        }
        outputGuard.armed = false;
        return true;
    }
    catch (const std::exception& e)
    {
        *errorOut = std::string("拆流异常：") + e.what();
        return false;
    }
    catch (...)
    {
        *errorOut = "拆流异常：未知错误";
        return false;
    }
}

} // namespace zMedia
