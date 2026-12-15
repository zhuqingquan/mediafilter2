/*
 * @file    test_mov_avi_demux.cpp
 * @brief   MOV（QuickTime audio v1）与 AVI（RIFF/OpenDML）demux 测试。
 *
 *          测试数据在 tests/data/mov 与 tests/data/avi；被测代码不链接 FFmpeg。
 */
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

namespace fs = std::filesystem;

std::string fixturePath(const std::string& relative)
{
    return std::string(MEDIAFILTER2_TEST_DATA_DIR) + "/" + relative;
}

struct TempDir
{
    fs::path path;

    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        static int counter = 0;
        path = fs::temp_directory_path()
             / ("mediafilter2_mov_avi_test_" + std::to_string(stamp) + "_"
                + std::to_string(++counter));
        std::error_code ec;
        fs::remove_all(path, ec);
        fs::create_directories(path, ec);
    }

    ~TempDir()
    {
        std::error_code ec;
        fs::remove_all(path, ec);
    }
};

std::vector<uint8_t> readFile(const fs::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return {};
    stream.seekg(0, std::ios::end);
    const std::streamoff size = stream.tellg();
    if (size <= 0)
        return {};
    stream.seekg(0, std::ios::beg);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    stream.read(reinterpret_cast<char*>(data.data()), size);
    if (!stream)
        return {};
    return data;
}

void writeFile(const fs::path& path, const std::vector<uint8_t>& data)
{
    std::ofstream stream(path, std::ios::binary | std::ios::trunc);
    if (!data.empty())
        stream.write(reinterpret_cast<const char*>(data.data()),
                     static_cast<std::streamsize>(data.size()));
}

uint16_t readLE16(const uint8_t* p)
{
    return static_cast<uint16_t>(p[0] | (static_cast<uint16_t>(p[1]) << 8));
}

uint32_t readLE32(const uint8_t* p)
{
    return static_cast<uint32_t>(p[0])
         | (static_cast<uint32_t>(p[1]) << 8)
         | (static_cast<uint32_t>(p[2]) << 16)
         | (static_cast<uint32_t>(p[3]) << 24);
}

/// 读取一个轨道全部 packet 的 payload 副本（同时 rewind）
template <typename Demuxer>
std::vector<std::vector<uint8_t>> collectTrackPayloads(Demuxer& demuxer, uint32_t trackId)
{
    demuxer.rewind();
    std::vector<std::vector<uint8_t>> payloads;
    DemuxPacket packet;
    std::string error;
    while (demuxer.readNextPacket(packet, &error) == DemuxReadStatus::Ok)
    {
        if (packet.trackId == trackId)
            payloads.emplace_back(packet.data, packet.data + packet.size);
    }
    CHECK(error.empty());
    return payloads;
}

struct AdtsInfo
{
    size_t frameCount = 0;
    uint32_t profile = 0;
    uint32_t frequencyIndex = 0;
    uint32_t channelConfig = 0;
    std::vector<std::vector<uint8_t>> payloads;
};

bool parseAdts(const std::vector<uint8_t>& bytes, AdtsInfo& info)
{
    info = AdtsInfo{};
    size_t pos = 0;
    while (pos < bytes.size())
    {
        if (bytes.size() - pos < 7)
            return false;
        const uint8_t* h = bytes.data() + pos;
        if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0 || ((h[1] >> 1) & 0x03) != 0
            || (h[1] & 0x08) != 0 || (h[1] & 0x01) == 0)
        {
            return false;
        }
        if (info.frameCount == 0)
        {
            info.profile = (h[2] >> 6) & 0x03;
            info.frequencyIndex = (h[2] >> 2) & 0x0F;
            info.channelConfig = ((h[2] & 0x01) << 2) | ((h[3] >> 6) & 0x03);
        }
        const uint32_t frameLength = ((static_cast<uint32_t>(h[3]) & 0x03) << 11)
                                   | (static_cast<uint32_t>(h[4]) << 3)
                                   | (static_cast<uint32_t>(h[5]) >> 5);
        if (frameLength <= 7 || frameLength > bytes.size() - pos)
            return false;
        info.payloads.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 7),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(pos + frameLength));
        ++info.frameCount;
        pos += frameLength;
    }
    return pos == bytes.size();
}

bool parseWav(const std::vector<uint8_t>& bytes, uint32_t& channels, uint32_t& sampleRate,
              uint32_t& bitsPerSample, uint32_t& blockAlign, uint32_t& byteRate,
              std::vector<uint8_t>& payload)
{
    if (bytes.size() < 44 || std::memcmp(bytes.data(), "RIFF", 4) != 0
        || std::memcmp(bytes.data() + 8, "WAVE", 4) != 0
        || std::memcmp(bytes.data() + 12, "fmt ", 4) != 0
        || std::memcmp(bytes.data() + 36, "data", 4) != 0)
    {
        return false;
    }
    if (readLE32(bytes.data() + 16) != 16 || readLE16(bytes.data() + 20) != 1)
        return false;
    channels = readLE16(bytes.data() + 22);
    sampleRate = readLE32(bytes.data() + 24);
    byteRate = readLE32(bytes.data() + 28);
    blockAlign = readLE16(bytes.data() + 32);
    bitsPerSample = readLE16(bytes.data() + 34);
    const uint32_t dataSize = readLE32(bytes.data() + 40);
    if (bytes.size() != 44 + static_cast<size_t>(dataSize))
        return false;
    if (readLE32(bytes.data() + 4) != 36 + dataSize)
        return false;
    payload.assign(bytes.begin() + 44, bytes.end());
    return true;
}

bool decodeWithFfmpeg(const std::string& path)
{
    const std::string command = "ffmpeg -v error -nostdin -i \"" + path
                              + "\" -f null - >/dev/null 2>&1";
    return std::system(command.c_str()) == 0;
}

} // namespace

TEST_CASE(mov_demux_v1_audio_metadata_and_split)
{
    const std::string input = fixturePath("mov/h264_aac.mov");
    MovDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK(error.empty());
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    const DemuxTrackInfo& video = demuxer.tracks()[0];
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_H264));
    CHECK(video.framing == DemuxFraming::NalLengthPrefixed);
    CHECK(video.extractable);
    CHECK_EQ(video.sampleCount, uint64_t(24));
    CHECK_EQ(video.width, uint32_t(160));
    CHECK_EQ(video.height, uint32_t(120));

    const DemuxTrackInfo& audio = demuxer.tracks()[1];
    CHECK_EQ(audio.fourcc, uint32_t(FOURCC_AAC));
    CHECK(audio.framing == DemuxFraming::Raw);
    CHECK(audio.extractable);
    CHECK_EQ(audio.sampleCount, uint64_t(48));
    CHECK_EQ(audio.sampleRate, uint32_t(48000));
    CHECK_EQ(audio.channels, uint32_t(2));
    CHECK_EQ(audio.aacObjectType, uint32_t(2));
    CHECK_EQ(audio.aacSampleRateIndex, uint32_t(3));
    CHECK_EQ(audio.aacChannelConfiguration, uint32_t(2));

    const auto sourceAudio = collectTrackPayloads(demuxer, 2);
    CHECK_EQ(sourceAudio.size(), size_t(48));

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK_EQ(result.tracks[0].outputPath,
             (dir.path / "h264_aac.track1.h264").string());
    CHECK_EQ(result.tracks[1].outputPath,
             (dir.path / "h264_aac.track2.aac").string());

    AdtsInfo adts;
    CHECK(parseAdts(readFile(result.tracks[1].outputPath), adts));
    CHECK_EQ(adts.frameCount, sourceAudio.size());
    CHECK_EQ(adts.profile, uint32_t(1));
    CHECK_EQ(adts.frequencyIndex, uint32_t(3));
    CHECK_EQ(adts.channelConfig, uint32_t(2));
    CHECK(adts.payloads == sourceAudio);
}

TEST_CASE(mov_demux_hevc_v1_audio_is_extractable)
{
    const std::string input = fixturePath("mov/hevc_aac.mov");
    MovDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    CHECK_EQ(demuxer.tracks()[0].fourcc, uint32_t(FOURCC_H265));
    CHECK(demuxer.tracks()[0].framing == DemuxFraming::NalLengthPrefixed);
    CHECK_EQ(demuxer.tracks()[0].parameterSets.size(), size_t(3));
    CHECK(demuxer.tracks()[0].extractable);
    CHECK_EQ(demuxer.tracks()[1].fourcc, uint32_t(FOURCC_AAC));
    CHECK(demuxer.tracks()[1].extractable);
    CHECK_EQ(demuxer.tracks()[1].sampleRate, uint32_t(44100));
    CHECK_EQ(demuxer.tracks()[1].channels, uint32_t(1));

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() == 2)
    {
        CHECK(fs::exists(result.tracks[0].outputPath));
        CHECK(fs::exists(result.tracks[1].outputPath));
        CHECK_EQ(result.tracks[0].sampleCount, uint64_t(24));
        CHECK_EQ(result.tracks[1].sampleCount, uint64_t(45));
    }
}

TEST_CASE(media_demux_detects_mp4_mov_avi)
{
    struct Case
    {
        const char* fixture;
        DemuxFormat format;
    };
    const Case cases[] = {
        {"mp4/h264_aac.mp4", DemuxFormat::Mp4},
        {"mov/h264_aac.mov", DemuxFormat::Mov},
        {"avi/h264_aac.avi", DemuxFormat::Avi},
    };
    for (const Case& item : cases)
    {
        MediaDemuxer demuxer;
        std::string error;
        CHECK(demuxer.open(fixturePath(item.fixture), &error));
        CHECK(error.empty());
        CHECK(demuxer.format() == item.format);
        CHECK_EQ(demuxer.tracks().size(), size_t(2));
        CHECK(demuxer.isOpen());
        CHECK(demuxer.fileSize() > 0);
    }
}

TEST_CASE(avi_demux_h264_aac_packets_and_split)
{
    const std::string input = fixturePath("avi/h264_aac.avi");
    AviDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK(error.empty());
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    const DemuxTrackInfo& video = demuxer.tracks()[0];
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_H264));
    CHECK(video.framing == DemuxFraming::AnnexB);
    CHECK_EQ(video.nalLengthSize, uint32_t(0));
    CHECK_EQ(video.sampleCount, uint64_t(24));   // 25 个 chunk 中有 1 个空 chunk
    CHECK_EQ(video.totalPayloadBytes, uint64_t(17892));
    CHECK_EQ(video.timescale, uint32_t(24));
    CHECK_EQ(video.duration, uint64_t(24));
    CHECK_EQ(video.width, uint32_t(160));
    CHECK_EQ(video.height, uint32_t(120));
    CHECK(video.extractable);

    const DemuxTrackInfo& audio = demuxer.tracks()[1];
    CHECK_EQ(audio.fourcc, uint32_t(FOURCC_AAC));
    CHECK(audio.framing == DemuxFraming::Raw);
    CHECK_EQ(audio.sampleCount, uint64_t(48));
    CHECK_EQ(audio.totalPayloadBytes, uint64_t(7963));
    CHECK_EQ(audio.sampleRate, uint32_t(48000));
    CHECK_EQ(audio.channels, uint32_t(2));
    CHECK_EQ(audio.aacSampleRateIndex, uint32_t(3));
    CHECK_EQ(audio.aacChannelConfiguration, uint32_t(2));
    CHECK(audio.extractable);

    DemuxPacket packet;
    uint64_t total = 0;
    uint64_t videoCount = 0;
    uint64_t audioCount = 0;
    uint64_t videoKeys = 0;
    bool firstIsAudio = false;
    uint64_t expectedIndex[2] = {0, 0};
    int64_t nextDts[2] = {0, 0};
    while (demuxer.readNextPacket(packet, &error) == DemuxReadStatus::Ok)
    {
        if (total == 0)
            firstIsAudio = packet.trackId == 2;
        ++total;
        const int slot = packet.trackId == 1 ? 0 : 1;
        CHECK_EQ(packet.sampleIndex, expectedIndex[slot]);
        CHECK_EQ(packet.dts, nextDts[slot]);
        nextDts[slot] = packet.dts + packet.duration;
        ++expectedIndex[slot];
        CHECK(packet.data != nullptr);
        CHECK(packet.size > 0);
        if (packet.trackId == 1)
        {
            ++videoCount;
            if (packet.keyframe)
                ++videoKeys;
        }
        else
        {
            ++audioCount;
        }
    }
    CHECK(error.empty());
    CHECK_EQ(total, uint64_t(72));
    CHECK_EQ(videoCount, uint64_t(24));
    CHECK_EQ(audioCount, uint64_t(48));
    CHECK_EQ(videoKeys, uint64_t(1));
    CHECK(firstIsAudio);  // AVI 保持 movi 文件顺序，第一个 chunk 是音频

    const DemuxStatistics stats = demuxer.statistics();
    CHECK_EQ(stats.packets, uint64_t(72));
    CHECK_EQ(stats.videoPackets, uint64_t(24));
    CHECK_EQ(stats.audioPackets, uint64_t(48));
    CHECK_EQ(stats.bytes, uint64_t(17892 + 7963));
    CHECK_EQ(stats.keyframes, uint64_t(49));

    demuxer.rewind();
    uint64_t reread = 0;
    while (demuxer.readNextPacket(packet, &error) == DemuxReadStatus::Ok)
        ++reread;
    CHECK_EQ(reread, total);
    CHECK_EQ(demuxer.statistics().packets, total);

    const auto sourceVideo = collectTrackPayloads(demuxer, 1);
    const auto sourceAudio = collectTrackPayloads(demuxer, 2);
    CHECK_EQ(sourceVideo.size(), size_t(24));
    CHECK_EQ(sourceAudio.size(), size_t(48));

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK(result.tracks[0].success);
    CHECK(result.tracks[1].success);
    CHECK_EQ(result.tracks[0].sampleCount, uint64_t(24));
    CHECK_EQ(result.tracks[1].sampleCount, uint64_t(48));

    // AVI 的 H.264 已经是 Annex-B，输出应逐字节等于源 video chunks 的拼接。
    std::vector<uint8_t> expectedVideo;
    for (const auto& payload : sourceVideo)
        expectedVideo.insert(expectedVideo.end(), payload.begin(), payload.end());
    CHECK(readFile(result.tracks[0].outputPath) == expectedVideo);
    CHECK_EQ(result.tracks[0].bytesWritten, expectedVideo.size());

    AdtsInfo adts;
    CHECK(parseAdts(readFile(result.tracks[1].outputPath), adts));
    CHECK_EQ(adts.frameCount, size_t(48));
    CHECK_EQ(adts.frequencyIndex, uint32_t(3));
    CHECK_EQ(adts.channelConfig, uint32_t(2));
    CHECK(adts.payloads == sourceAudio);
}


TEST_CASE(avi_demux_h264_avcc_length_prefixed)
{
    const std::string input = fixturePath("avi/h264_aac_avcc.avi");
    AviDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK(error.empty());
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    const DemuxTrackInfo& video = demuxer.tracks()[0];
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_H264));
    CHECK(video.framing == DemuxFraming::NalLengthPrefixed);
    CHECK_EQ(video.nalLengthSize, uint32_t(4));
    CHECK_EQ(video.parameterSets.size(), size_t(2));
    CHECK_EQ(video.sampleCount, uint64_t(24));
    CHECK_EQ(video.totalPayloadBytes, uint64_t(17857));
    CHECK(video.extractable);

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK(result.tracks[0].success);
    CHECK_EQ(result.tracks[0].outputPath,
             (dir.path / "h264_aac_avcc.track1.h264").string());

    const std::vector<uint8_t> out = readFile(result.tracks[0].outputPath);
    CHECK(out.size() > 4);
    if (out.size() >= 4)
    {
        // 转换后的流以参数集 start code 开头
        CHECK(out[0] == 0 && out[1] == 0 && out[2] == 0 && out[3] == 1);
        CHECK_EQ(static_cast<uint32_t>(out[4] & 0x1F), uint32_t(7));
    }
    CHECK_EQ(result.tracks[0].keyframes, uint64_t(1));
}

TEST_CASE(avi_demux_mjpeg_pcm_and_wav_split)
{
    const std::string input = fixturePath("avi/mjpeg_pcm.avi");
    AviDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    const DemuxTrackInfo& video = demuxer.tracks()[0];
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_MJPG));
    CHECK(video.framing == DemuxFraming::Raw);
    CHECK_EQ(video.sampleCount, uint64_t(6));
    CHECK_EQ(video.totalPayloadBytes, uint64_t(8855));
    CHECK(video.extractable);

    const DemuxTrackInfo& audio = demuxer.tracks()[1];
    CHECK_EQ(audio.fourcc, uint32_t(FOURCC_PCM));
    CHECK(audio.framing == DemuxFraming::Raw);
    CHECK_EQ(audio.sampleCount, uint64_t(11));
    CHECK_EQ(audio.totalPayloadBytes, uint64_t(22050));
    CHECK_EQ(audio.sampleRate, uint32_t(22050));
    CHECK_EQ(audio.channels, uint32_t(1));
    CHECK_EQ(audio.bitsPerSample, uint32_t(16));
    CHECK_EQ(audio.blockAlign, uint32_t(2));
    CHECK_EQ(audio.duration, uint64_t(11025));
    CHECK(audio.extractable);

    const auto sourceVideo = collectTrackPayloads(demuxer, 1);
    const auto sourceAudio = collectTrackPayloads(demuxer, 2);
    CHECK_EQ(sourceVideo.size(), size_t(6));
    CHECK_EQ(sourceAudio.size(), size_t(11));

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK(result.tracks[0].success);
    CHECK(result.tracks[1].success);
    CHECK_EQ(result.tracks[0].outputPath, (dir.path / "mjpeg_pcm.track1.mjpeg").string());
    CHECK_EQ(result.tracks[1].outputPath, (dir.path / "mjpeg_pcm.track2.wav").string());

    std::vector<uint8_t> expectedVideo;
    for (const auto& payload : sourceVideo)
        expectedVideo.insert(expectedVideo.end(), payload.begin(), payload.end());
    CHECK(readFile(result.tracks[0].outputPath) == expectedVideo);

    std::vector<uint8_t> expectedAudio;
    for (const auto& payload : sourceAudio)
        expectedAudio.insert(expectedAudio.end(), payload.begin(), payload.end());

    uint32_t channels = 0;
    uint32_t sampleRate = 0;
    uint32_t bits = 0;
    uint32_t blockAlign = 0;
    uint32_t byteRate = 0;
    std::vector<uint8_t> wavPayload;
    const std::vector<uint8_t> wavBytes = readFile(result.tracks[1].outputPath);
    CHECK(parseWav(wavBytes, channels, sampleRate, bits, blockAlign, byteRate, wavPayload));
    CHECK_EQ(channels, uint32_t(1));
    CHECK_EQ(sampleRate, uint32_t(22050));
    CHECK_EQ(bits, uint32_t(16));
    CHECK_EQ(blockAlign, uint32_t(2));
    CHECK_EQ(byteRate, uint32_t(44100));
    CHECK_EQ(wavPayload.size(), expectedAudio.size());
    CHECK(wavPayload == expectedAudio);
    CHECK_EQ(wavBytes.size(), expectedAudio.size() + 44);
    CHECK_EQ(result.tracks[1].bytesWritten, wavBytes.size());
    CHECK_EQ(result.tracks[1].payloadBytes, expectedAudio.size());
}

TEST_CASE(avi_demux_mpeg4_mp3_and_raw_split)
{
    const std::string input = fixturePath("avi/mpeg4_mp3.avi");
    AviDemuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;

    CHECK_EQ(demuxer.tracks()[0].fourcc, uint32_t(FOURCC_MPEG4));
    CHECK(demuxer.tracks()[0].framing == DemuxFraming::Raw);
    CHECK_EQ(demuxer.tracks()[0].sampleCount, uint64_t(24));
    CHECK_EQ(demuxer.tracks()[0].totalPayloadBytes, uint64_t(44575));
    CHECK_EQ(demuxer.tracks()[1].fourcc, uint32_t(FOURCC_MP3));
    CHECK(demuxer.tracks()[1].framing == DemuxFraming::Raw);
    CHECK_EQ(demuxer.tracks()[1].sampleCount, uint64_t(40));
    CHECK_EQ(demuxer.tracks()[1].totalPayloadBytes, uint64_t(8359));
    CHECK_EQ(demuxer.tracks()[1].sampleRate, uint32_t(44100));
    CHECK_EQ(demuxer.tracks()[1].channels, uint32_t(2));

    const auto sourceVideo = collectTrackPayloads(demuxer, 1);
    const auto sourceAudio = collectTrackPayloads(demuxer, 2);

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(input, dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK_EQ(result.tracks[0].outputPath, (dir.path / "mpeg4_mp3.track1.m4v").string());
    CHECK_EQ(result.tracks[1].outputPath, (dir.path / "mpeg4_mp3.track2.mp3").string());

    std::vector<uint8_t> expectedVideo;
    for (const auto& payload : sourceVideo)
        expectedVideo.insert(expectedVideo.end(), payload.begin(), payload.end());
    std::vector<uint8_t> expectedAudio;
    for (const auto& payload : sourceAudio)
        expectedAudio.insert(expectedAudio.end(), payload.begin(), payload.end());
    CHECK(readFile(result.tracks[0].outputPath) == expectedVideo);
    CHECK(readFile(result.tracks[1].outputPath) == expectedAudio);
    CHECK_EQ(result.tracks[0].bytesWritten, uint64_t(44575));
    CHECK_EQ(result.tracks[1].bytesWritten, uint64_t(8359));
}

TEST_CASE(avi_demux_opendml_avix_without_idx1)
{
    AviDemuxer openDml;
    AviDemuxer single;
    std::string error;
    CHECK(openDml.open(fixturePath("avi/h264_aac_opendml.avi"), &error));
    CHECK(single.open(fixturePath("avi/h264_aac.avi"), &error));
    CHECK_EQ(openDml.tracks().size(), size_t(2));
    CHECK_EQ(single.tracks().size(), size_t(2));
    if (openDml.tracks().size() != 2 || single.tracks().size() != 2)
        return;

    for (size_t i = 0; i < 2; ++i)
    {
        CHECK_EQ(openDml.tracks()[i].fourcc, single.tracks()[i].fourcc);
        CHECK_EQ(openDml.tracks()[i].sampleCount, single.tracks()[i].sampleCount);
        CHECK_EQ(openDml.tracks()[i].totalPayloadBytes,
                 single.tracks()[i].totalPayloadBytes);
        CHECK(openDml.tracks()[i].framing == single.tracks()[i].framing);
    }

    const auto singleVideo = collectTrackPayloads(single, 1);
    const auto singleAudio = collectTrackPayloads(single, 2);
    const auto openVideo = collectTrackPayloads(openDml, 1);
    const auto openAudio = collectTrackPayloads(openDml, 2);
    CHECK(singleVideo == openVideo);
    CHECK(singleAudio == openAudio);

    // 这个 fixture 删除了 idx1；关键帧应通过 H.264 IDR NAL 回退识别。
    openDml.rewind();
    DemuxPacket packet;
    std::string readError;
    uint64_t videoKeyframes = 0;
    while (openDml.readNextPacket(packet, &readError) == DemuxReadStatus::Ok)
    {
        if (packet.trackId == 1 && packet.keyframe)
            ++videoKeyframes;
    }
    CHECK(readError.empty());
    CHECK_EQ(videoKeyframes, uint64_t(1));

    TempDir dir;
    MediaSplitOptions options;
    MediaSplitResult result;
    CHECK(MediaSplitter::split(fixturePath("avi/h264_aac_opendml.avi"),
                               dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() == 2)
    {
        CHECK(result.tracks[0].success);
        CHECK(result.tracks[0].sampleCount == 24);
        CHECK(result.tracks[0].keyframes == 1);
    }
}

TEST_CASE(avi_demux_rejects_bad_inputs)
{
    std::string error;
    {
        AviDemuxer demuxer;
        CHECK(!demuxer.open(fixturePath("mp4/h264_aac.mp4"), &error));
        CHECK(!error.empty());
        CHECK(!demuxer.isOpen());
    }
    {
        AviDemuxer demuxer;
        CHECK(!demuxer.open("/tmp/mediafilter2_avi_does_not_exist.avi", &error));
        CHECK(!error.empty());
    }
    {
        TempDir dir;
        const std::vector<uint8_t> original = readFile(fixturePath("avi/h264_aac.avi"));
        CHECK(!original.empty());
        const size_t cuts[] = {8, 20, original.size() / 2, original.size() - 8};
        for (size_t cut : cuts)
        {
            if (cut >= original.size())
                continue;
            const fs::path path = dir.path / ("trunc_" + std::to_string(cut) + ".avi");
            writeFile(path, std::vector<uint8_t>(original.begin(),
                                                 original.begin() + static_cast<std::ptrdiff_t>(cut)));
            AviDemuxer demuxer;
            CHECK(!demuxer.open(path.string(), &error));
            CHECK(!error.empty());
        }

        std::vector<uint8_t> corrupt = original;
        // RIFF size 改成 0xFFFFFFFF，确保越界检测生效。
        corrupt[4] = 0xFF;
        corrupt[5] = 0xFF;
        corrupt[6] = 0xFF;
        corrupt[7] = 0xFF;
        const fs::path corruptPath = dir.path / "corrupt_riff_size.avi";
        writeFile(corruptPath, corrupt);
        AviDemuxer demuxer;
        CHECK(!demuxer.open(corruptPath.string(), &error));
        CHECK(!error.empty());
    }
}

TEST_CASE(mov_avi_ffmpeg_decode_validation_if_available)
{
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0)
    {
        std::printf("    skip: ffmpeg not found\n");
        return;
    }

    TempDir dir;
    const char* fixtures[] = {
        "mov/h264_aac.mov",
        "mov/hevc_aac.mov",
        "avi/h264_aac.avi",
        "avi/mjpeg_pcm.avi",
        "avi/mpeg4_mp3.avi",
        "avi/h264_aac_opendml.avi",
        "avi/h264_aac_avcc.avi",
    };
    int index = 0;
    for (const char* fixture : fixtures)
    {
        ++index;
        const fs::path outputDir = dir.path / ("run" + std::to_string(index));
        std::error_code ec;
        fs::create_directories(outputDir, ec);
        MediaSplitOptions options;
        MediaSplitResult result;
        std::string error;
        const std::string input = fixturePath(fixture);
        CHECK(MediaSplitter::split(input, outputDir.string(), options, result, &error));
        CHECK(error.empty());
        for (const MediaSplitTrackResult& track : result.tracks)
        {
            CHECK(track.success);
            CHECK(fs::exists(track.outputPath));
            if (!decodeWithFfmpeg(track.outputPath))
            {
                std::fprintf(stderr, "    ffmpeg decode failed: %s\n",
                             track.outputPath.c_str());
                CHECK(false);
            }
        }
    }
}
