/*
 * @file    test_mp4_demux.cpp
 * @brief   MP4 demux / 裸流拆分测试。
 *
 *          测试数据是仓库内 tests/data/mp4 下由 FFmpeg 生成的合成 testsrc2 +
 *          sine MP4；被测代码本身不链接 FFmpeg。最后一个用例仅在系统有
 *          ffmpeg 命令时做解码验证，否则打印 skip 并返回。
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

std::string fixturePath(const std::string& name)
{
    return std::string(MEDIAFILTER2_TEST_DATA_DIR) + "/mp4/" + name;
}

struct TempDir
{
    fs::path path;

    TempDir()
    {
        const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
        static int counter = 0;
        path = fs::temp_directory_path()
             / ("mediafilter2_mp4_test_" + std::to_string(stamp) + "_"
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

struct NalView
{
    uint8_t type = 0;
    const uint8_t* data = nullptr;
    size_t size = 0;
};

/// 解析本实现输出的 Annex-B（统一使用 4 字节起始码）。
std::vector<NalView> parseAnnexB(const std::vector<uint8_t>& bytes, bool hevc)
{
    std::vector<NalView> nals;
    const size_t prefixSize = 4;
    size_t pos = 0;
    while (pos + prefixSize < bytes.size())
    {
        bool startCode = bytes[pos] == 0 && bytes[pos + 1] == 0
                         && bytes[pos + 2] == 0 && bytes[pos + 3] == 1;
        CHECK(startCode);
        if (!startCode)
            break;

        pos += prefixSize;
        size_t next = pos;
        while (next < bytes.size())
        {
            if (next + prefixSize <= bytes.size()
                && bytes[next] == 0 && bytes[next + 1] == 0
                && bytes[next + 2] == 0 && bytes[next + 3] == 1)
            {
                break;
            }
            ++next;
        }

        NalView nal;
        nal.data = bytes.data() + pos;
        nal.size = next - pos;
        if (nal.size > 0)
            nal.type = hevc ? static_cast<uint8_t>((nal.data[0] >> 1) & 0x3F)
                            : static_cast<uint8_t>(nal.data[0] & 0x1F);
        nals.push_back(nal);
        pos = next;
    }
    return nals;
}

std::vector<std::vector<uint8_t>> splitLengthPrefixed(const std::vector<uint8_t>& sample,
                                                      uint32_t prefixSize)
{
    std::vector<std::vector<uint8_t>> nals;
    if (prefixSize != 1 && prefixSize != 2 && prefixSize != 4)
        return nals;
    size_t pos = 0;
    while (pos + prefixSize < sample.size())
    {
        uint32_t length = 0;
        for (uint32_t i = 0; i < prefixSize; ++i)
            length = (length << 8) | sample[pos + i];
        pos += prefixSize;
        if (length == 0)
            continue;
        if (length > sample.size() - pos)
            return {};
        nals.emplace_back(sample.begin() + static_cast<std::ptrdiff_t>(pos),
                          sample.begin() + static_cast<std::ptrdiff_t>(pos + length));
        pos += length;
    }
    if (pos != sample.size())
        return {};
    return nals;
}

std::vector<std::vector<uint8_t>> readTrackSamples(Mp4Demuxer& demuxer, MediaKind kind,
                                                   uint32_t trackId, uint32_t* sampleCount,
                                                   uint64_t* keyframes)
{
    std::vector<std::vector<uint8_t>> samples;
    *sampleCount = 0;
    *keyframes = 0;
    demuxer.rewind();
    Mp4Packet packet;
    std::string error;
    while (demuxer.readNextPacket(packet, &error) == Mp4ReadStatus::Ok)
    {
        if (packet.trackId != trackId || packet.kind != kind)
            continue;
        ++*sampleCount;
        if (packet.keyframe)
            ++*keyframes;
        samples.emplace_back(packet.data, packet.data + packet.size);
    }
    CHECK(error.empty());
    return samples;
}

struct AdtsInfo
{
    size_t frameCount = 0;
    uint32_t profile = 0;
    uint32_t frequencyIndex = 0;
    uint32_t channelConfig = 0;
    std::vector<std::vector<uint8_t>> payloads;
};

bool parseAdts(const std::vector<uint8_t>& bytes, AdtsInfo& info, std::string& error)
{
    info = AdtsInfo{};
    size_t pos = 0;
    while (pos < bytes.size())
    {
        if (bytes.size() - pos < 7)
        {
            error = "ADTS 头不完整";
            return false;
        }
        const uint8_t* h = bytes.data() + pos;
        if (h[0] != 0xFF || (h[1] & 0xF0) != 0xF0 || ((h[1] >> 1) & 0x03) != 0
            || (h[1] & 0x08) != 0 || (h[1] & 0x01) == 0)
        {
            error = "ADTS 同步/层/保护位不正确";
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
        const uint32_t bufferFullness = ((static_cast<uint32_t>(h[5]) & 0x1F) << 6)
                                      | (static_cast<uint32_t>(h[6]) >> 2);
        const uint32_t rawBlocks = h[6] & 0x03;
        if (frameLength <= 7 || frameLength > bytes.size() - pos)
        {
            error = "ADTS frame_length 非法";
            return false;
        }
        if (bufferFullness != 0x7FF || rawBlocks != 0)
        {
            error = "ADTS buffer_fullness/raw_blocks 非法";
            return false;
        }
        info.payloads.emplace_back(bytes.begin() + static_cast<std::ptrdiff_t>(pos + 7),
                                   bytes.begin() + static_cast<std::ptrdiff_t>(pos + frameLength));
        ++info.frameCount;
        pos += frameLength;
    }
    if (pos != bytes.size())
    {
        error = "ADTS 帧未对齐";
        return false;
    }
    return true;
}

bool decodeWithFfmpeg(const std::string& path)
{
    const std::string command = "ffmpeg -v error -nostdin -i \"" + path
                              + "\" -f null - >/dev/null 2>&1";
    return std::system(command.c_str()) == 0;
}

} // namespace

// ------------------------------------------------------------------ demux

TEST_CASE(mp4_demux_h264_aac_metadata)
{
    Mp4Demuxer demuxer;
    std::string error;
    CHECK(demuxer.open(fixturePath("h264_aac.mp4"), &error));
    CHECK(error.empty());
    CHECK(demuxer.isOpen());
    CHECK(!demuxer.path().empty());
    CHECK_EQ(demuxer.fileSize(),
             static_cast<uint64_t>(fs::file_size(fixturePath("h264_aac.mp4"))));

    const std::vector<Mp4TrackInfo>& tracks = demuxer.tracks();
    CHECK_EQ(tracks.size(), size_t(2));
    if (tracks.size() != 2)
        return;

    const Mp4TrackInfo& video = tracks[0];
    CHECK_EQ(video.trackId, uint32_t(1));
    CHECK(video.kind == MediaKind::Video);
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_H264));
    CHECK_EQ(video.sampleEntry, uint32_t(0x61766331));
    CHECK(video.extractable);
    CHECK(video.extractError.empty());
    CHECK_EQ(video.width, uint32_t(160));
    CHECK_EQ(video.height, uint32_t(120));
    CHECK_EQ(video.sampleCount, uint64_t(36));
    CHECK_EQ(video.nalLengthSize, uint32_t(4));
    CHECK_EQ(video.parameterSets.size(), size_t(2));
    CHECK_EQ(video.timescale, uint32_t(12288));
    CHECK_EQ(video.duration, uint64_t(18432));
    CHECK_NEAR(video.durationSeconds(), 1.5, 1e-6);

    const Mp4TrackInfo& audio = tracks[1];
    CHECK_EQ(audio.trackId, uint32_t(2));
    CHECK(audio.kind == MediaKind::Audio);
    CHECK_EQ(audio.fourcc, uint32_t(FOURCC_AAC));
    CHECK_EQ(audio.sampleEntry, uint32_t(0x6D703461));
    CHECK(audio.extractable);
    CHECK_EQ(audio.sampleRate, uint32_t(48000));
    CHECK_EQ(audio.channels, uint32_t(2));
    CHECK_EQ(audio.sampleCount, uint64_t(72));
    CHECK_EQ(audio.aacObjectType, uint32_t(2));
    CHECK_EQ(audio.aacSampleRateIndex, uint32_t(3));
    CHECK_EQ(audio.aacChannelConfiguration, uint32_t(2));
    CHECK_EQ(audio.codecConfig.size(), size_t(5));
}

TEST_CASE(mp4_demux_packets_dts_order_timestamps_and_rewind)
{
    Mp4Demuxer demuxer;
    std::string error;
    CHECK(demuxer.open(fixturePath("h264_aac.mp4"), &error));

    Mp4Packet packet;
    uint64_t total = 0;
    uint64_t video = 0;
    uint64_t audio = 0;
    uint64_t videoKeys = 0;
    uint64_t videoBytes = 0;
    uint64_t audioBytes = 0;
    int64_t lastDts = -1;
    bool videoPtsAheadOfDts = false;
    int64_t trackLastDts[2] = {0, 0};
    uint32_t trackLastDuration[2] = {0, 0};
    uint64_t trackExpectedIndex[2] = {0, 0};
    bool trackSeen[2] = {false, false};

    for (;;)
    {
        const Mp4ReadStatus status = demuxer.readNextPacket(packet, &error);
        if (status == Mp4ReadStatus::Eof)
            break;
        CHECK(status == Mp4ReadStatus::Ok);
        if (status != Mp4ReadStatus::Ok)
            return;

        ++total;
        CHECK(packet.data != nullptr);
        CHECK(packet.size > 0);
        CHECK(packet.dts >= lastDts);
        lastDts = packet.dts;

        const int slot = packet.trackId == 1 ? 0 : 1;
        CHECK_EQ(packet.sampleIndex, trackExpectedIndex[slot]);
        if (trackSeen[slot])
        {
            CHECK_EQ(packet.dts, trackLastDts[slot]
                                     + static_cast<int64_t>(trackLastDuration[slot]));
        }
        trackSeen[slot] = true;
        trackLastDts[slot] = packet.dts;
        trackLastDuration[slot] = packet.duration;
        ++trackExpectedIndex[slot];

        if (packet.kind == MediaKind::Video)
        {
            ++video;
            videoBytes += packet.size;
            if (packet.keyframe)
                ++videoKeys;
            if (packet.pts > packet.dts)
                videoPtsAheadOfDts = true;
        }
        else
        {
            CHECK(packet.kind == MediaKind::Audio);
            ++audio;
            audioBytes += packet.size;
        }
    }

    CHECK(error.empty());
    CHECK_EQ(total, uint64_t(108));
    CHECK_EQ(video, uint64_t(36));
    CHECK_EQ(audio, uint64_t(72));
    CHECK_EQ(videoKeys, uint64_t(2));
    CHECK(videoPtsAheadOfDts);

    const Mp4Demuxer::Statistics stats = demuxer.statistics();
    CHECK_EQ(stats.packets, uint64_t(108));
    CHECK_EQ(stats.videoPackets, uint64_t(36));
    CHECK_EQ(stats.audioPackets, uint64_t(72));
    CHECK_EQ(stats.bytes, videoBytes + audioBytes);
    CHECK_EQ(stats.keyframes, uint64_t(74)); // 2 video + 72 audio（无 stss 视为全同步）

    // 再次读取仍是 EOF
    CHECK(demuxer.readNextPacket(packet, &error) == Mp4ReadStatus::Eof);
    CHECK(error.empty());

    // rewind 后重新输出全部 packet，统计也归零重算
    demuxer.rewind();
    CHECK_EQ(demuxer.statistics().packets, uint64_t(0));
    uint64_t reread = 0;
    while (demuxer.readNextPacket(packet, &error) == Mp4ReadStatus::Ok)
        ++reread;
    CHECK_EQ(reread, total);
    CHECK_EQ(demuxer.statistics().packets, total);
}

TEST_CASE(mp4_demux_hevc_metadata_and_packets)
{
    Mp4Demuxer demuxer;
    std::string error;
    CHECK(demuxer.open(fixturePath("hevc_aac.mp4"), &error));
    const std::vector<Mp4TrackInfo>& tracks = demuxer.tracks();
    CHECK_EQ(tracks.size(), size_t(2));
    if (tracks.size() < 2)
        return;

    const Mp4TrackInfo& video = tracks[0];
    CHECK_EQ(video.fourcc, uint32_t(FOURCC_H265));
    CHECK_EQ(video.sampleEntry, uint32_t(0x68766331)); // hvc1
    CHECK(video.extractable);
    CHECK_EQ(video.sampleCount, uint64_t(24));
    CHECK_EQ(video.nalLengthSize, uint32_t(4));
    CHECK_EQ(video.parameterSets.size(), size_t(3));
    if (video.parameterSets.size() == 3)
    {
        CHECK_EQ(static_cast<uint32_t>((video.parameterSets[0][0] >> 1) & 0x3F), uint32_t(32));
        CHECK_EQ(static_cast<uint32_t>((video.parameterSets[1][0] >> 1) & 0x3F), uint32_t(33));
        CHECK_EQ(static_cast<uint32_t>((video.parameterSets[2][0] >> 1) & 0x3F), uint32_t(34));
    }

    const Mp4TrackInfo& audio = tracks[1];
    CHECK_EQ(audio.fourcc, uint32_t(FOURCC_AAC));
    CHECK_EQ(audio.sampleRate, uint32_t(44100));
    CHECK_EQ(audio.channels, uint32_t(1));
    CHECK_EQ(audio.aacSampleRateIndex, uint32_t(4));
    CHECK_EQ(audio.aacChannelConfiguration, uint32_t(1));

    uint32_t videoSamples = 0;
    uint32_t audioSamples = 0;
    uint64_t videoKeys = 0;
    uint64_t audioKeys = 0;
    const std::vector<std::vector<uint8_t>> videoPayloads =
        readTrackSamples(demuxer, MediaKind::Video, 1, &videoSamples, &videoKeys);
    CHECK_EQ(videoSamples, 24u);
    CHECK_EQ(videoKeys, 1u);
    CHECK_EQ(videoPayloads.size(), size_t(24));
    const auto audioNals = readTrackSamples(demuxer, MediaKind::Audio, 2, &audioSamples, &audioKeys);
    CHECK_EQ(audioSamples, 45u);
    CHECK_EQ(audioNals.size(), size_t(45));
}

TEST_CASE(mp4_demux_rejects_bad_inputs)
{
    std::string error;
    {
        Mp4Demuxer demuxer;
        CHECK(!demuxer.open("/tmp/mediafilter2_mp4_does_not_exist_xyz.mp4", &error));
        CHECK(!error.empty());
        CHECK(!demuxer.isOpen());
    }
    {
        TempDir dir;
        const fs::path empty = dir.path / "empty.mp4";
        writeFile(empty, {});
        Mp4Demuxer demuxer;
        CHECK(!demuxer.open(empty.string(), &error));
        CHECK(!error.empty());
    }
    {
        TempDir dir;
        const fs::path garbage = dir.path / "garbage.mp4";
        writeFile(garbage, std::vector<uint8_t>(64, 0xAB));
        Mp4Demuxer demuxer;
        CHECK(!demuxer.open(garbage.string(), &error));
        CHECK(!error.empty());
    }
    {
        TempDir dir;
        const fs::path badBox = dir.path / "badbox.mp4";
        // size=4 < 8 的 box 头
        writeFile(badBox, {0x00, 0x00, 0x00, 0x04, 'f', 't', 'y', 'p',
                           0x00, 0x00, 0x00, 0x00, 'i', 's', 'o', 'm'});
        Mp4Demuxer demuxer;
        CHECK(!demuxer.open(badBox.string(), &error));
        CHECK(!error.empty());
    }
    {
        Mp4Demuxer demuxer;
        CHECK(!demuxer.open(fixturePath("fragmented.mp4"), &error));
        CHECK(error.find("分片") != std::string::npos);
    }
}

TEST_CASE(mp4_demux_truncated_and_corrupt_tables_are_rejected)
{
    const std::string fixture = fixturePath("h264_aac.mp4");
    const std::vector<uint8_t> original = readFile(fixture);
    CHECK(!original.empty());

    TempDir dir;
    const size_t truncations[] = {8, 32, original.size() / 2, original.size() - 16};
    for (size_t size : truncations)
    {
        if (size >= original.size())
            continue;
        const fs::path path = dir.path / ("trunc_" + std::to_string(size) + ".mp4");
        writeFile(path, std::vector<uint8_t>(original.begin(),
                                             original.begin() + static_cast<std::ptrdiff_t>(size)));
        Mp4Demuxer demuxer;
        std::string error;
        CHECK(!demuxer.open(path.string(), &error));
        CHECK(!error.empty());
    }

    // 把第一条 stsz 的 sample_count 改成 0xFFFFFFFF；解析必须失败而不是分配/越界。
    {
        std::vector<uint8_t> patched = original;
        const uint8_t marker[4] = {'s', 't', 's', 'z'};
        auto it = std::search(patched.begin(), patched.end(), std::begin(marker), std::end(marker));
        CHECK(it != patched.end());
        if (it != patched.end())
        {
            const size_t typePos = static_cast<size_t>(it - patched.begin());
            // stsz payload: version/flags(4) + sample_size(4) + sample_count(4)
            const size_t countPos = typePos + 4 + 8;
            CHECK(countPos + 4 <= patched.size());
            patched[countPos] = 0xFF;
            patched[countPos + 1] = 0xFF;
            patched[countPos + 2] = 0xFF;
            patched[countPos + 3] = 0xFF;
            const fs::path path = dir.path / "bad_stsz.mp4";
            writeFile(path, patched);
            Mp4Demuxer demuxer;
            std::string error;
            CHECK(!demuxer.open(path.string(), &error));
            CHECK(!error.empty());
        }
    }

    // 把第一个 stco 的 chunk offset 改成远超文件大小；open 必须发现数据范围越界。
    {
        std::vector<uint8_t> patched = original;
        const uint8_t marker[4] = {'s', 't', 'c', 'o'};
        auto it = std::search(patched.begin(), patched.end(), std::begin(marker), std::end(marker));
        CHECK(it != patched.end());
        if (it != patched.end())
        {
            const size_t typePos = static_cast<size_t>(it - patched.begin());
            // stco payload: version/flags(4) + entry_count(4) + first offset(4)
            const size_t offsetPos = typePos + 4 + 8;
            CHECK(offsetPos + 4 <= patched.size());
            patched[offsetPos] = 0x7F;
            patched[offsetPos + 1] = 0xFF;
            patched[offsetPos + 2] = 0xFF;
            patched[offsetPos + 3] = 0xFF;
            const fs::path path = dir.path / "bad_stco.mp4";
            writeFile(path, patched);
            Mp4Demuxer demuxer;
            std::string error;
            CHECK(!demuxer.open(path.string(), &error));
            CHECK(!error.empty());
        }
    }
}

// ------------------------------------------------------------------ splitter

TEST_CASE(mp4_split_unsupported_track_and_audio_only)
{
    const std::string input = fixturePath("unsupported_video.mp4");
    Mp4Demuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    CHECK_EQ(demuxer.tracks().size(), size_t(2));
    if (demuxer.tracks().size() != 2)
        return;
    CHECK(!demuxer.tracks()[0].extractable);
    CHECK(!demuxer.tracks()[0].extractError.empty());
    CHECK(demuxer.tracks()[1].extractable);

    TempDir dir;
    Mp4SplitOptions options;
    Mp4SplitResult result;
    CHECK(!Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(!error.empty());
    CHECK(result.tracks.size() >= 1);
    bool sawUnsupported = false;
    for (const Mp4SplitTrackResult& track : result.tracks)
    {
        if (track.trackId == 1 && !track.success && !track.error.empty())
            sawUnsupported = true;
    }
    CHECK(sawUnsupported);
    CHECK(!fs::exists(dir.path / "unsupported_video.track1.h264"));
    CHECK(!fs::exists(dir.path / "unsupported_video.track2.aac"));

    options.extractVideo = false;
    result = Mp4SplitResult{};
    error.clear();
    CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK_EQ(result.tracks.size(), size_t(1));
    if (result.tracks.size() == 1)
    {
        CHECK(result.tracks[0].success);
        CHECK_EQ(result.tracks[0].trackId, uint32_t(2));
        CHECK_EQ(result.tracks[0].fourcc, uint32_t(FOURCC_AAC));
        CHECK(fs::exists(result.tracks[0].outputPath));
        CHECK(!fs::exists(dir.path / "unsupported_video.track1.h264"));
    }

    // 一个轨道都不选必须失败
    options.extractAudio = false;
    error.clear();
    CHECK(!Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(!error.empty());
}

TEST_CASE(mp4_split_multi_audio_outputs_and_names)
{
    const std::string input = fixturePath("multi_audio.mp4");
    TempDir dir;
    Mp4SplitOptions options;
    Mp4SplitResult result;
    std::string error;
    CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK_EQ(result.tracks.size(), size_t(3));
    if (result.tracks.size() != 3)
        return;

    CHECK(fs::exists(dir.path / "multi_audio.track1.h264"));
    CHECK(fs::exists(dir.path / "multi_audio.track2.aac"));
    CHECK(fs::exists(dir.path / "multi_audio.track3.aac"));
    CHECK_EQ(result.tracks[0].trackId, uint32_t(1));
    CHECK_EQ(result.tracks[1].trackId, uint32_t(2));
    CHECK_EQ(result.tracks[2].trackId, uint32_t(3));
    CHECK_EQ(result.tracks[0].fourcc, uint32_t(FOURCC_H264));
    CHECK_EQ(result.tracks[1].fourcc, uint32_t(FOURCC_AAC));
    CHECK_EQ(result.tracks[2].fourcc, uint32_t(FOURCC_AAC));

    AdtsInfo first;
    AdtsInfo second;
    std::string adtsError;
    CHECK(parseAdts(readFile(result.tracks[1].outputPath), first, adtsError));
    CHECK(parseAdts(readFile(result.tracks[2].outputPath), second, adtsError));
    CHECK_EQ(first.frameCount, size_t(48));
    CHECK_EQ(first.frequencyIndex, uint32_t(3));
    CHECK_EQ(first.channelConfig, uint32_t(2));
    CHECK_EQ(second.frameCount, size_t(45));
    CHECK_EQ(second.frequencyIndex, uint32_t(4));
    CHECK_EQ(second.channelConfig, uint32_t(1));

    Mp4TrackInfo fake;
    fake.trackId = 7;
    fake.fourcc = FOURCC_H264;
    CHECK_EQ(mp4SplitOutputFileName("/some/dir/clip.name.mp4", fake),
             std::string("clip.name.track7.h264"));
    fake.fourcc = FOURCC_H265;
    CHECK_EQ(mp4SplitOutputFileName("noext", fake), std::string("noext.track7.h265"));
}

TEST_CASE(mp4_split_h264_aac_outputs_are_valid)
{
    const std::string input = fixturePath("h264_aac.mp4");
    TempDir dir;
    Mp4SplitOptions options;
    Mp4SplitResult result;
    std::string error;
    CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;

    const Mp4SplitTrackResult& videoResult = result.tracks[0];
    const Mp4SplitTrackResult& audioResult = result.tracks[1];
    CHECK(videoResult.success);
    CHECK(audioResult.success);
    CHECK_EQ(videoResult.sampleCount, uint64_t(36));
    CHECK_EQ(videoResult.writtenSamples, uint64_t(36));
    CHECK_EQ(videoResult.framesWritten, uint64_t(36));
    CHECK_EQ(videoResult.keyframes, uint64_t(2));
    CHECK_EQ(audioResult.sampleCount, uint64_t(72));
    CHECK_EQ(audioResult.writtenSamples, uint64_t(72));
    CHECK_EQ(audioResult.framesWritten, uint64_t(72));

    Mp4Demuxer demuxer;
    CHECK(demuxer.open(input, &error));
    if (demuxer.tracks().size() != 2)
        return;
    const Mp4TrackInfo videoTrack = demuxer.tracks()[0];
    const Mp4TrackInfo audioTrack = demuxer.tracks()[1];

    uint32_t videoSamples = 0;
    uint32_t audioSamples = 0;
    uint64_t videoKeys = 0;
    uint64_t audioKeys = 0;
    const auto sourceVideo = readTrackSamples(demuxer, MediaKind::Video, 1,
                                              &videoSamples, &videoKeys);
    const auto sourceAudio = readTrackSamples(demuxer, MediaKind::Audio, 2,
                                              &audioSamples, &audioKeys);
    CHECK_EQ(videoSamples, 36u);
    CHECK_EQ(audioSamples, 72u);

    // H.264：抽样出的 NAL 与源 sample 中除 SPS/PPS 外的 NAL 必须逐一相同。
    const std::vector<uint8_t> videoBytes = readFile(videoResult.outputPath);
    CHECK(!videoBytes.empty());
    const std::vector<NalView> outputNals = parseAnnexB(videoBytes, false);
    CHECK(!outputNals.empty());
    if (!outputNals.empty())
    {
        CHECK_EQ(outputNals[0].type, uint8_t(7));
        CHECK(outputNals.size() >= 2);
        if (outputNals.size() >= 2)
        {
            CHECK_EQ(outputNals[1].type, uint8_t(8));
            CHECK_EQ(outputNals[0].size, videoTrack.parameterSets[0].size());
            CHECK_EQ(outputNals[1].size, videoTrack.parameterSets[1].size());
            CHECK(std::memcmp(outputNals[0].data, videoTrack.parameterSets[0].data(),
                              outputNals[0].size) == 0);
            CHECK(std::memcmp(outputNals[1].data, videoTrack.parameterSets[1].data(),
                              outputNals[1].size) == 0);
        }
    }

    std::vector<std::vector<uint8_t>> expectedVideoNals;
    for (const auto& sample : sourceVideo)
    {
        const auto nals = splitLengthPrefixed(sample, videoTrack.nalLengthSize);
        CHECK(!nals.empty());
        for (const auto& nal : nals)
        {
            const uint8_t type = nal[0] & 0x1F;
            if (type != 7 && type != 8)
                expectedVideoNals.push_back(nal);
        }
    }
    std::vector<std::vector<uint8_t>> actualVideoNals;
    for (const NalView& nal : outputNals)
    {
        if (nal.type != 7 && nal.type != 8)
        {
            actualVideoNals.emplace_back(nal.data, nal.data + nal.size);
        }
    }
    CHECK_EQ(actualVideoNals.size(), expectedVideoNals.size());
    CHECK(actualVideoNals == expectedVideoNals);

    // ADTS：帧数、采样索引、声道、payload 都要对得上源 AAC sample。
    AdtsInfo adts;
    std::string adtsError;
    CHECK(parseAdts(readFile(audioResult.outputPath), adts, adtsError));
    CHECK(adtsError.empty());
    CHECK_EQ(adts.frameCount, sourceAudio.size());
    CHECK_EQ(adts.profile, uint32_t(1)); // AAC-LC
    CHECK_EQ(adts.frequencyIndex, audioTrack.aacSampleRateIndex);
    CHECK_EQ(adts.channelConfig, audioTrack.aacChannelConfiguration);
    CHECK_EQ(adts.payloads.size(), sourceAudio.size());
    CHECK(adts.payloads == sourceAudio);

    // 文件大小与 result 统计一致
    CHECK_EQ(result.tracks[0].bytesWritten,
             static_cast<uint64_t>(fs::file_size(videoResult.outputPath)));
    CHECK_EQ(result.tracks[1].bytesWritten,
             static_cast<uint64_t>(fs::file_size(audioResult.outputPath)));
}

TEST_CASE(mp4_split_hevc_outputs_are_valid)
{
    const std::string input = fixturePath("hevc_aac.mp4");
    TempDir dir;
    Mp4SplitOptions options;
    Mp4SplitResult result;
    std::string error;
    CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK_EQ(result.tracks.size(), size_t(2));
    if (result.tracks.size() != 2)
        return;
    CHECK(result.tracks[0].success);
    CHECK(result.tracks[0].sampleCount == 24);
    CHECK(result.tracks[0].keyframes == 1);

    Mp4Demuxer demuxer;
    CHECK(demuxer.open(input, &error));
    if (demuxer.tracks().size() != 2)
        return;
    const Mp4TrackInfo videoTrack = demuxer.tracks()[0];

    uint32_t videoSamples = 0;
    uint64_t videoKeys = 0;
    const auto sourceVideo = readTrackSamples(demuxer, MediaKind::Video, 1,
                                              &videoSamples, &videoKeys);
    const std::vector<uint8_t> bytes = readFile(result.tracks[0].outputPath);
    const std::vector<NalView> outputNals = parseAnnexB(bytes, true);
    CHECK(outputNals.size() >= 3);
    if (outputNals.size() < 3)
        return;
    CHECK_EQ(outputNals[0].type, uint8_t(32)); // VPS
    CHECK_EQ(outputNals[1].type, uint8_t(33)); // SPS
    CHECK_EQ(outputNals[2].type, uint8_t(34)); // PPS
    for (size_t i = 0; i < 3 && i < videoTrack.parameterSets.size(); ++i)
    {
        CHECK_EQ(outputNals[i].size, videoTrack.parameterSets[i].size());
        CHECK(std::memcmp(outputNals[i].data, videoTrack.parameterSets[i].data(),
                          outputNals[i].size) == 0);
    }

    std::vector<std::vector<uint8_t>> expected;
    for (const auto& sample : sourceVideo)
    {
        const auto nals = splitLengthPrefixed(sample, videoTrack.nalLengthSize);
        for (const auto& nal : nals)
        {
            const uint8_t type = (nal[0] >> 1) & 0x3F;
            if (type != 32 && type != 33 && type != 34)
                expected.push_back(nal);
        }
    }
    std::vector<std::vector<uint8_t>> actual;
    for (const NalView& nal : outputNals)
    {
        if (nal.type != 32 && nal.type != 33 && nal.type != 34)
            actual.emplace_back(nal.data, nal.data + nal.size);
    }
    CHECK(actual == expected);
}

TEST_CASE(mp4_split_no_overwrite_cleanup_and_overwrite)
{
    const std::string input = fixturePath("multi_audio.mp4");
    TempDir dir;
    Mp4Demuxer demuxer;
    std::string error;
    CHECK(demuxer.open(input, &error));
    if (demuxer.tracks().size() != 3)
        return;

    const fs::path videoPath = dir.path / mp4SplitOutputFileName(input, demuxer.tracks()[0]);
    const fs::path audioPath = dir.path / mp4SplitOutputFileName(input, demuxer.tracks()[1]);
    const fs::path audio2Path = dir.path / mp4SplitOutputFileName(input, demuxer.tracks()[2]);

    const std::vector<uint8_t> keep = {'k', 'e', 'e', 'p', '-', 'm', 'e'};
    writeFile(audioPath, keep);

    Mp4SplitOptions options;
    options.overwrite = false;
    Mp4SplitResult result;
    CHECK(!Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(!error.empty());
    CHECK(fs::exists(audioPath));
    CHECK(readFile(audioPath) == keep);
    CHECK(!fs::exists(videoPath));
    CHECK(!fs::exists(audio2Path));

    // 失败后不应留下已创建的 video 半成品；result 中能看到错误原因。
    bool hasError = false;
    for (const Mp4SplitTrackResult& track : result.tracks)
    {
        if (!track.error.empty())
            hasError = true;
    }
    CHECK(hasError);

    options.overwrite = true;
    result = Mp4SplitResult{};
    error.clear();
    CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
    CHECK(error.empty());
    CHECK(fs::exists(videoPath));
    CHECK(fs::exists(audioPath));
    CHECK(fs::exists(audio2Path));
    CHECK(readFile(audioPath) != keep);

    // 输出目录不存在时必须在创建任何文件前失败。
    Mp4SplitResult missingDirResult;
    error.clear();
    CHECK(!Mp4Splitter::split(input, (dir.path / "missing").string(), options,
                              missingDirResult, &error));
    CHECK(!error.empty());
    CHECK(!fs::exists(dir.path / "missing"));
}

TEST_CASE(mp4_split_ffmpeg_decode_validation_if_available)
{
    if (std::system("ffmpeg -version >/dev/null 2>&1") != 0)
    {
        std::printf("    skip: ffmpeg not found\n");
        return;
    }

    TempDir dir;
    const char* fixtures[] = {"h264_aac.mp4", "hevc_aac.mp4", "multi_audio.mp4"};
    for (const char* fixture : fixtures)
    {
        Mp4SplitOptions options;
        Mp4SplitResult result;
        std::string error;
        const std::string input = fixturePath(fixture);
        CHECK(Mp4Splitter::split(input, dir.path.string(), options, result, &error));
        CHECK(error.empty());
        for (const Mp4SplitTrackResult& track : result.tracks)
        {
            CHECK(track.success);
            CHECK(fs::exists(track.outputPath));
            if (!decodeWithFfmpeg(track.outputPath))
            {
                std::fprintf(stderr, "    ffmpeg decode failed: %s\n", track.outputPath.c_str());
                CHECK(false);
            }
        }
    }
}
