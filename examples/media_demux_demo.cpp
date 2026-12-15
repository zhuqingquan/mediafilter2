/*
 * @file    media_demux_demo.cpp
 * @brief   MP4 / MOV / AVI demux / 拆流命令行示例（自动识别容器）。
 *
 *          用例：
 *              # 查看轨道信息
 *              ./mediafilter2_mp4_demux input.mp4 --list
 *
 *              # 拆成 input.track1.h264 / input.track2.aac 等裸流
 *              ./mediafilter2_demux input.mp4 out_dir
 *
 *              # 只拆音频、覆盖已有输出
 *              ./mediafilter2_demux input.mp4 out_dir --no-video --overwrite
 *
 *          说明：
 *            - 只使用本项目自己的容器 parser / writer，不链接 FFmpeg；
 *            - 支持 MP4/MOV/AVI；输出 H.264/H.265 Annex-B、AAC ADTS、MP3、
 *              MJPEG、MPEG-4 Visual、WAV(PCM)；
 *            - 输出文件写入失败时会清理本次创建的半成品。
 */
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

void printUsage(const char* program)
{
    std::printf(
        "用法：\n"
        "  %s <input.(mp4|mov|avi)> [output-dir] [options]\n"
        "  %s <input.(mp4|mov|avi)> --list\n"
        "\n"
        "选项：\n"
        "  --list / --info   只列出轨道，不写文件\n"
        "  --overwrite       覆盖已存在的输出文件\n"
        "  --no-video        不拆视频轨道\n"
        "  --no-audio        不拆音频轨道\n"
        "  -h / --help       显示帮助\n"
        "\n"
        "输出命名：<input-stem>.track<trackId>.<h264|h265|aac|mp3|mjpeg|m4v|wav>\n",
        program, program);
}

std::string kindLabel(MediaKind kind)
{
    return kind == MediaKind::Video ? "video" : "audio";
}

void printTrack(const DemuxTrackInfo& track)
{
    std::printf("  track %u: %s %s (entry %08x), %llu samples, %u ticks/s, %.3f s",
                track.trackId, kindLabel(track.kind).c_str(),
                mp4CodecName(track.fourcc), track.sampleEntry,
                static_cast<unsigned long long>(track.sampleCount), track.timescale,
                track.durationSeconds());
    if (track.kind == MediaKind::Video)
    {
        std::printf(", %ux%u", track.width, track.height);
    }
    else
    {
        std::printf(", %u Hz, %u ch", track.sampleRate, track.channels);
    }
    if (!track.extractable)
    {
        std::printf("  [不可拆流: %s]",
                    track.extractError.empty() ? "未知原因" : track.extractError.c_str());
    }
    std::printf("\n");
}

} // namespace

int main(int argc, char** argv)
{
    std::string inputPath;
    std::string outputDir = ".";
    bool haveOutputDir = false;
    bool listOnly = false;
    bool overwrite = false;
    bool extractVideo = true;
    bool extractAudio = true;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help")
        {
            printUsage(argv[0]);
            return 0;
        }
        if (arg == "--list" || arg == "--info")
        {
            listOnly = true;
            continue;
        }
        if (arg == "--overwrite")
        {
            overwrite = true;
            continue;
        }
        if (arg == "--no-video")
        {
            extractVideo = false;
            continue;
        }
        if (arg == "--no-audio")
        {
            extractAudio = false;
            continue;
        }
        if (!arg.empty() && arg[0] == '-')
        {
            std::fprintf(stderr, "未知选项：%s\n", arg.c_str());
            printUsage(argv[0]);
            return 2;
        }
        if (inputPath.empty())
            inputPath = arg;
        else if (!haveOutputDir)
        {
            outputDir = arg;
            haveOutputDir = true;
        }
        else
        {
            std::fprintf(stderr, "多余的参数：%s\n", arg.c_str());
            printUsage(argv[0]);
            return 2;
        }
    }

    if (inputPath.empty())
    {
        printUsage(argv[0]);
        return 2;
    }

    try
    {
        MediaDemuxer demuxer;
        std::string error;
        if (!demuxer.open(inputPath, &error))
        {
            std::fprintf(stderr, "打开失败：%s\n", error.c_str());
            return 1;
        }

        std::printf("input: %s (format: %s, %llu bytes)\n", inputPath.c_str(),
                    demuxFormatName(demuxer.format()),
                    static_cast<unsigned long long>(demuxer.fileSize()));
        for (const DemuxTrackInfo& track : demuxer.tracks())
            printTrack(track);

        if (listOnly)
            return 0;

        std::error_code ec;
        if (!std::filesystem::exists(outputDir, ec))
        {
            std::filesystem::create_directories(outputDir, ec);
            if (ec)
            {
                std::fprintf(stderr, "创建输出目录失败：%s（%s）\n", outputDir.c_str(),
                             ec.message().c_str());
                return 1;
            }
        }

        MediaSplitOptions options;
        options.overwrite = overwrite;
        options.extractVideo = extractVideo;
        options.extractAudio = extractAudio;
        MediaSplitResult result;
        error.clear();
        if (!MediaSplitter::split(inputPath, outputDir, options, result, &error))
        {
            std::fprintf(stderr, "拆流失败：%s\n", error.c_str());
            for (const MediaSplitTrackResult& track : result.tracks)
            {
                if (!track.success && !track.error.empty())
                {
                    std::fprintf(stderr, "  track %u: %s\n", track.trackId,
                                 track.error.c_str());
                }
            }
            return 1;
        }

        std::printf("\n");
        uint64_t totalBytes = 0;
        for (const MediaSplitTrackResult& track : result.tracks)
        {
            totalBytes += track.bytesWritten;
            std::printf("wrote %s (%llu samples, %llu frames, %llu keyframes, "
                        "%llu bytes)\n",
                        track.outputPath.c_str(),
                        static_cast<unsigned long long>(track.writtenSamples),
                        static_cast<unsigned long long>(track.framesWritten),
                        static_cast<unsigned long long>(track.keyframes),
                        static_cast<unsigned long long>(track.bytesWritten));
        }
        std::printf("total: %zu track(s), %llu bytes\n", result.tracks.size(),
                    static_cast<unsigned long long>(totalBytes));
        return 0;
    }
    catch (const std::exception& e)
    {
        std::fprintf(stderr, "异常：%s\n", e.what());
        return 1;
    }
    catch (...)
    {
        std::fprintf(stderr, "异常：未知错误\n");
        return 1;
    }
}
