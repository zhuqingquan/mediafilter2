/*
 * @file    bench_mp4_demux.cpp
 * @brief   MP4/MOV/AVI demux/拆流 benchmark：本项目实现 vs ffmpeg（stream copy）。
 *
 *          输入可以是 MP4/MOV/AVI，但仅限 H.264/H.265/AAC 轨道（FFmpeg 参考命令
 *          也只覆盖这几种 stream-copy 输出）；两条路径都是“解容器 + 写裸流文件”：
 *            mediafilter2: MediaSplitter（in-process, mmap + buffered write）
 *            ffmpeg:       ffmpeg -c copy -f h264/hevc/adts（子进程）
 *
 *          计时范围：
 *            - 只测拆流本身（含打开输入、创建/写入输出文件）；
 *            - 不含 ffmpeg 解码校验、不含 fsync；
 *            - 每轮前预热一次（不计数），之后重复 iterations 轮；
 *            - 文件已在 page cache 中（warm cache），结果是 CPU/内存路径对比，
 *              不是冷盘 I/O 基准。
 *
 *          用法：
 *            ./build-rel/mediafilter2_mp4_demux_bench input.mp4 [iterations]
 *                [--ffmpeg|--no-ffmpeg] [--verify|--no-verify]
 *                [--work-dir DIR] [--keep]
 */
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <exception>
#include <filesystem>
#include <string>
#include <vector>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

struct ProcessResult
{
    int exitCode = -1;
    bool started = false;
    std::string output;
};

ProcessResult runProcess(const std::vector<std::string>& args)
{
    ProcessResult result;
#if defined(_WIN32)
    result.output = "当前平台不支持启动 ffmpeg 子进程";
    return result;
#else
    int pipeFds[2];
    if (::pipe(pipeFds) != 0)
    {
        result.output = std::string("pipe 失败：") + std::strerror(errno);
        return result;
    }

    const pid_t pid = ::fork();
    if (pid < 0)
    {
        const int saved = errno;
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);
        result.output = std::string("fork 失败：") + std::strerror(saved);
        return result;
    }
    if (pid == 0)
    {
        const int devnull = ::open("/dev/null", O_RDONLY);
        if (devnull >= 0)
        {
            ::dup2(devnull, STDIN_FILENO);
            ::close(devnull);
        }
        ::dup2(pipeFds[1], STDOUT_FILENO);
        ::dup2(pipeFds[1], STDERR_FILENO);
        ::close(pipeFds[0]);
        ::close(pipeFds[1]);

        std::vector<char*> argv;
        argv.reserve(args.size() + 1);
        for (const std::string& arg : args)
            argv.push_back(const_cast<char*>(arg.c_str()));
        argv.push_back(nullptr);
        ::execvp(argv[0], argv.data());
        _exit(127);
    }

    ::close(pipeFds[1]);
    result.started = true;
    char buffer[4096];
    for (;;)
    {
        const ssize_t chunk = ::read(pipeFds[0], buffer, sizeof(buffer));
        if (chunk < 0)
        {
            if (errno == EINTR)
                continue;
            break;
        }
        if (chunk == 0)
            break;
        constexpr size_t kMaxCaptured = 64 * 1024;
        if (result.output.size() < kMaxCaptured)
        {
            const size_t remaining = kMaxCaptured - result.output.size();
            result.output.append(buffer, std::min(static_cast<size_t>(chunk), remaining));
        }
    }
    ::close(pipeFds[0]);

    int status = 0;
    while (::waitpid(pid, &status, 0) < 0)
    {
        if (errno != EINTR)
            break;
    }
    if (WIFEXITED(status))
        result.exitCode = WEXITSTATUS(status);
    else if (WIFSIGNALED(status))
        result.exitCode = 128 + WTERMSIG(status);
    return result;
#endif
}

std::string trim(const std::string& text)
{
    const size_t begin = text.find_first_not_of(" \t\r\n");
    if (begin == std::string::npos)
        return std::string();
    const size_t end = text.find_last_not_of(" \t\r\n");
    return text.substr(begin, end - begin + 1);
}

bool ffmpegAvailable(std::string& versionLine)
{
    const ProcessResult result = runProcess({"ffmpeg", "-version"});
    if (result.exitCode != 0)
        return false;
    const size_t newline = result.output.find('\n');
    versionLine = trim(result.output.substr(0, newline));
    return !versionLine.empty();
}

bool decodeContentHash(const std::string& file, bool video, std::string& hash,
                       std::string& error)
{
    const ProcessResult result = runProcess({
        "ffmpeg", "-hide_banner", "-v", "error", "-nostdin", "-i", file,
        "-map", video ? "0:v:0" : "0:a:0", "-f", "hash", "-hash", "sha256", "-",
    });
    if (result.exitCode != 0)
    {
        error = "ffmpeg 解码校验失败（exit " + std::to_string(result.exitCode) + "）："
                + trim(result.output);
        return false;
    }
    const size_t marker = result.output.find("SHA256=");
    if (marker == std::string::npos)
    {
        error = "ffmpeg 没有输出 SHA256";
        return false;
    }
    const size_t begin = marker + 7;
    size_t end = begin;
    while (end < result.output.size()
           && std::isxdigit(static_cast<unsigned char>(result.output[end])) != 0)
    {
        ++end;
    }
    if (end - begin != 64)
    {
        error = "ffmpeg 输出的 SHA256 长度异常";
        return false;
    }
    hash = result.output.substr(begin, 64);
    return true;
}

bool filesEqual(const std::filesystem::path& first, const std::filesystem::path& second)
{
    std::error_code ec;
    const auto size1 = std::filesystem::file_size(first, ec);
    if (ec)
        return false;
    const auto size2 = std::filesystem::file_size(second, ec);
    if (ec || size1 != size2)
        return false;

    FILE* a = std::fopen(first.string().c_str(), "rb");
    FILE* b = std::fopen(second.string().c_str(), "rb");
    if (a == nullptr || b == nullptr)
    {
        if (a != nullptr)
            std::fclose(a);
        if (b != nullptr)
            std::fclose(b);
        return false;
    }

    bool equal = true;
    std::vector<unsigned char> bufA(1 << 20);
    std::vector<unsigned char> bufB(1 << 20);
    for (;;)
    {
        const size_t readA = std::fread(bufA.data(), 1, bufA.size(), a);
        const size_t readB = std::fread(bufB.data(), 1, bufB.size(), b);
        if (readA != readB || std::memcmp(bufA.data(), bufB.data(), readA) != 0)
        {
            equal = false;
            break;
        }
        if (readA < bufA.size())
            break;
        if (std::ferror(a) != 0 || std::ferror(b) != 0)
        {
            equal = false;
            break;
        }
    }
    std::fclose(a);
    std::fclose(b);
    return equal;
}

struct Timing
{
    std::vector<double> samplesUs;
    double minUs = 0.0;
    double maxUs = 0.0;
    double meanUs = 0.0;
    double medianUs = 0.0;
};

void summarize(Timing& timing)
{
    if (timing.samplesUs.empty())
        return;
    std::sort(timing.samplesUs.begin(), timing.samplesUs.end());
    timing.minUs = timing.samplesUs.front();
    timing.maxUs = timing.samplesUs.back();
    double sum = 0.0;
    for (double value : timing.samplesUs)
        sum += value;
    timing.meanUs = sum / static_cast<double>(timing.samplesUs.size());
    const size_t middle = timing.samplesUs.size() / 2;
    timing.medianUs = timing.samplesUs.size() % 2 == 1
                          ? timing.samplesUs[middle]
                          : (timing.samplesUs[middle - 1] + timing.samplesUs[middle]) * 0.5;
}

double elapsedUs(const Clock::time_point& begin)
{
    return std::chrono::duration<double, std::micro>(Clock::now() - begin).count();
}

void printUsage(const char* program)
{
    std::printf(
        "用法：%s <input.(mp4|mov|avi)> [iterations] [options]\n"
        "  --ffmpeg / --no-ffmpeg   是否运行 ffmpeg 对比（默认：检测到就运行）\n"
        "  --verify / --no-verify   是否用 ffmpeg 解码校验输出（默认：ffmpeg 可用时开启）\n"
        "  --work-dir DIR           临时目录的父目录（默认系统临时目录）\n"
        "  --keep                   保留输出文件\n"
        "  -h / --help              显示帮助\n",
        program);
}

struct BenchTrack
{
    const DemuxTrackInfo* info = nullptr;
    uint32_t kindOrdinal = 0;   ///< 该媒体类型内的序号，用于 ffmpeg -map
    std::string fileName;
    std::string ownPath;
    std::string ffmpegPath;
};

} // namespace

int main(int argc, char** argv)
{
    if (argc < 2)
    {
        printUsage(argv[0]);
        return 2;
    }

    std::string inputPath;
    int iterations = 7;
    bool haveIterations = false;
    int ffmpegMode = 0;  // 0=auto, 1=force on, -1=force off
    int verifyMode = 0;  // 0=auto, 1=force on, -1=force off
    bool keepOutputs = false;
    std::string workRoot;

    for (int i = 1; i < argc; ++i)
    {
        const std::string arg = argv[i];
        if (arg == "-h" || arg == "--help")
        {
            printUsage(argv[0]);
            return 0;
        }
        if (arg == "--ffmpeg")
        {
            ffmpegMode = 1;
            continue;
        }
        if (arg == "--no-ffmpeg")
        {
            ffmpegMode = -1;
            continue;
        }
        if (arg == "--verify")
        {
            verifyMode = 1;
            continue;
        }
        if (arg == "--no-verify")
        {
            verifyMode = -1;
            continue;
        }
        if (arg == "--keep")
        {
            keepOutputs = true;
            continue;
        }
        if (arg == "--work-dir")
        {
            if (i + 1 >= argc)
            {
                std::fprintf(stderr, "--work-dir 缺少路径\n");
                return 2;
            }
            workRoot = argv[++i];
            continue;
        }
        if (!arg.empty() && arg[0] == '-')
        {
            std::fprintf(stderr, "未知选项：%s\n", arg.c_str());
            printUsage(argv[0]);
            return 2;
        }
        if (inputPath.empty())
        {
            inputPath = arg;
        }
        else if (!haveIterations)
        {
            char* end = nullptr;
            const long value = std::strtol(arg.c_str(), &end, 10);
            if (end == arg.c_str() || *end != '\0' || value < 1 || value > 10000)
            {
                std::fprintf(stderr, "iterations 必须是 1..10000 的整数\n");
                return 2;
            }
            iterations = static_cast<int>(value);
            haveIterations = true;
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
        std::string error;
        MediaDemuxer demuxer;
        if (!demuxer.open(inputPath, &error))
        {
            std::fprintf(stderr, "打开失败：%s\n", error.c_str());
            return 1;
        }

        std::string ffmpegVersion;
        const bool ffmpegFound = ffmpegAvailable(ffmpegVersion);
        bool useFfmpeg = false;
        if (ffmpegMode > 0)
        {
            if (!ffmpegFound)
            {
                std::fprintf(stderr, "找不到 ffmpeg，无法执行对比\n");
                return 1;
            }
            useFfmpeg = true;
        }
        else if (ffmpegMode == 0)
        {
            useFfmpeg = ffmpegFound;
        }

        bool doVerify = false;
        if (verifyMode > 0)
        {
            if (!useFfmpeg)
            {
                std::fprintf(stderr, "--verify 需要启用 ffmpeg 对比\n");
                return 1;
            }
            doVerify = true;
        }
        else if (verifyMode == 0)
        {
            doVerify = useFfmpeg;
        }

        uint32_t videoOrdinal = 0;
        uint32_t audioOrdinal = 0;
        std::vector<BenchTrack> selected;
        for (const DemuxTrackInfo& track : demuxer.tracks())
        {
            if (track.kind != MediaKind::Video && track.kind != MediaKind::Audio)
                continue;
            BenchTrack bench;
            bench.info = &track;
            if (track.kind == MediaKind::Video)
                bench.kindOrdinal = videoOrdinal++;
            else
                bench.kindOrdinal = audioOrdinal++;
            if (!track.extractable)
            {
                std::fprintf(stderr, "track %u 不支持拆流：%s\n", track.trackId,
                             track.extractError.c_str());
                return 1;
            }
            if (track.fourcc != FOURCC_H264 && track.fourcc != FOURCC_H265
                && track.fourcc != FOURCC_AAC)
            {
                std::fprintf(stderr, "benchmark 当前只支持 H.264/H.265/AAC 轨道；"
                                     "track %u 是 %s\n",
                             track.trackId, demuxCodecName(track.fourcc));
                return 1;
            }
            bench.fileName = demuxSplitOutputFileName(inputPath, track);
            selected.push_back(bench);
        }
        if (selected.empty())
        {
            std::fprintf(stderr, "没有可对比的音视频轨道\n");
            return 1;
        }

        const auto stamp = std::chrono::duration_cast<std::chrono::milliseconds>(
                               std::chrono::system_clock::now().time_since_epoch())
                               .count();
        long pid = 0;
#if !defined(_WIN32)
        pid = static_cast<long>(::getpid());
#endif
        std::filesystem::path root = workRoot.empty()
                                         ? std::filesystem::temp_directory_path()
                                         : std::filesystem::path(workRoot);
        const std::filesystem::path runDir =
            root / ("mediafilter2_mp4_bench_" + std::to_string(pid) + "_"
                    + std::to_string(stamp));
        std::error_code ec;
        std::filesystem::create_directories(runDir / "own", ec);
        if (ec)
        {
            std::fprintf(stderr, "创建临时目录失败：%s\n", ec.message().c_str());
            return 1;
        }
        if (useFfmpeg)
        {
            std::filesystem::create_directories(runDir / "ffmpeg", ec);
            if (ec)
            {
                std::fprintf(stderr, "创建临时目录失败：%s\n", ec.message().c_str());
                return 1;
            }
        }
        for (BenchTrack& track : selected)
        {
            track.ownPath = (runDir / "own" / track.fileName).string();
            track.ffmpegPath = (runDir / "ffmpeg" / track.fileName).string();
        }

        std::vector<std::string> ffmpegArgs = {
            "ffmpeg", "-hide_banner", "-loglevel", "error", "-nostdin", "-y",
            "-i", inputPath,
        };
        if (useFfmpeg)
        {
            for (const BenchTrack& track : selected)
            {
                const std::string mapSpec = track.info->kind == MediaKind::Video
                                                ? "0:v:" + std::to_string(track.kindOrdinal)
                                                : "0:a:" + std::to_string(track.kindOrdinal);
                ffmpegArgs.push_back("-map");
                ffmpegArgs.push_back(mapSpec);
                if (track.info->fourcc == FOURCC_H264)
                {
                    ffmpegArgs.insert(ffmpegArgs.end(),
                                      {"-c:v", "copy", "-bsf:v", "h264_mp4toannexb",
                                       "-f", "h264", track.ffmpegPath});
                }
                else if (track.info->fourcc == FOURCC_H265)
                {
                    ffmpegArgs.insert(ffmpegArgs.end(),
                                      {"-c:v", "copy", "-bsf:v", "hevc_mp4toannexb",
                                       "-f", "hevc", track.ffmpegPath});
                }
                else if (track.info->fourcc == FOURCC_AAC)
                {
                    ffmpegArgs.insert(ffmpegArgs.end(),
                                      {"-c:a", "copy", "-f", "adts", track.ffmpegPath});
                }
                else
                {
                    std::fprintf(stderr, "benchmark 暂不支持的编码：%s\n",
                                 mp4CodecName(track.info->fourcc));
                    return 1;
                }
            }
        }

        uint64_t totalSamples = 0;
        for (const BenchTrack& track : selected)
            totalSamples += track.info->sampleCount;

        std::printf("input: %s (format: %s, %llu bytes, %zu track(s), %llu samples)\n",
                    inputPath.c_str(), demuxFormatName(demuxer.format()),
                    static_cast<unsigned long long>(demuxer.fileSize()),
                    selected.size(), static_cast<unsigned long long>(totalSamples));
        std::printf("iterations: %d measured after 1 warmup each; page cache warm, no fsync\n",
                    iterations);
        if (useFfmpeg)
            std::printf("ffmpeg: %s\n", ffmpegVersion.c_str());
        else
            std::printf("ffmpeg: not used%s\n",
                        ffmpegFound ? "" : " (not found in PATH)");

        MediaSplitOptions options;
        options.overwrite = true;
        options.extractVideo = true;
        options.extractAudio = true;

        auto runOwn = [&](MediaSplitResult& result, double& microseconds) -> bool {
            const auto begin = Clock::now();
            std::string splitError;
            const bool ok = MediaSplitter::split(inputPath, (runDir / "own").string(),
                                               options, result, &splitError);
            microseconds = elapsedUs(begin);
            if (!ok)
            {
                std::fprintf(stderr, "mediafilter2 拆流失败：%s\n", splitError.c_str());
                return false;
            }
            return true;
        };

        MediaSplitResult lastResult;
        double warmupUs = 0.0;
        if (!runOwn(lastResult, warmupUs))
            return 1;
        if (useFfmpeg)
        {
            const ProcessResult warm = runProcess(ffmpegArgs);
            if (warm.exitCode != 0)
            {
                std::fprintf(stderr, "ffmpeg 预热失败（exit %d）：%s\n", warm.exitCode,
                             trim(warm.output).c_str());
                return 1;
            }
        }

        Timing ownTiming;
        for (int i = 0; i < iterations; ++i)
        {
            double us = 0.0;
            if (!runOwn(lastResult, us))
                return 1;
            ownTiming.samplesUs.push_back(us);
        }
        summarize(ownTiming);

        Timing ffTiming;
        if (useFfmpeg)
        {
            for (int i = 0; i < iterations; ++i)
            {
                const auto begin = Clock::now();
                const ProcessResult process = runProcess(ffmpegArgs);
                ffTiming.samplesUs.push_back(elapsedUs(begin));
                if (process.exitCode != 0)
                {
                    std::fprintf(stderr, "ffmpeg 拆流失败（exit %d）：%s\n", process.exitCode,
                                 trim(process.output).c_str());
                    return 1;
                }
            }
            summarize(ffTiming);
        }

        uint64_t ownOutBytes = 0;
        for (const MediaSplitTrackResult& track : lastResult.tracks)
            ownOutBytes += track.bytesWritten;
        uint64_t ffOutBytes = 0;
        if (useFfmpeg)
        {
            for (const BenchTrack& track : selected)
            {
                const auto size = std::filesystem::file_size(track.ffmpegPath, ec);
                if (ec)
                {
                    std::fprintf(stderr, "找不到 ffmpeg 输出 %s\n",
                                 track.ffmpegPath.c_str());
                    return 1;
                }
                ffOutBytes += size;
            }
        }

        const double inputMB = static_cast<double>(demuxer.fileSize()) / (1024.0 * 1024.0);
        auto printResult = [&](const char* label, const Timing& timing, uint64_t outBytes) {
            const double seconds = timing.medianUs / 1e6;
            std::printf(
                "[%s] median %.3f ms (min %.3f, mean %.3f, max %.3f) | "
                "%.1f MiB/s | %.2f Msamples/s | output %.3f MiB\n",
                label, timing.medianUs / 1000.0, timing.minUs / 1000.0,
                timing.meanUs / 1000.0, timing.maxUs / 1000.0,
                seconds > 0 ? inputMB / seconds : 0.0,
                seconds > 0 ? static_cast<double>(totalSamples) / seconds / 1e6 : 0.0,
                static_cast<double>(outBytes) / (1024.0 * 1024.0));
        };

        printResult("mediafilter2", ownTiming, ownOutBytes);
        if (useFfmpeg)
        {
            printResult("ffmpeg", ffTiming, ffOutBytes);
            if (ownTiming.medianUs > 0.0)
            {
                std::printf("[compare] mediafilter2 / ffmpeg median speedup: %.2fx\n",
                            ffTiming.medianUs / ownTiming.medianUs);
            }
            std::printf("[compare] output size: mediafilter2 %llu B vs ffmpeg %llu B\n",
                        static_cast<unsigned long long>(ownOutBytes),
                        static_cast<unsigned long long>(ffOutBytes));
        }

        bool verifyOk = true;
        if (doVerify)
        {
            std::printf("\nverify (decode with ffmpeg, outside measured time):\n");
            for (size_t i = 0; i < selected.size(); ++i)
            {
                const BenchTrack& track = selected[i];
                if (track.info->kind == MediaKind::Video)
                {
                    std::string ownHash;
                    std::string ffHash;
                    std::string verifyError;
                    const bool ownOk = decodeContentHash(track.ownPath, true, ownHash, verifyError);
                    if (!ownOk)
                    {
                        std::fprintf(stderr, "  track %u: %s\n", track.info->trackId,
                                     verifyError.c_str());
                        verifyOk = false;
                        continue;
                    }
                    const bool ffOk = decodeContentHash(track.ffmpegPath, true, ffHash, verifyError);
                    if (!ffOk)
                    {
                        std::fprintf(stderr, "  track %u: %s\n", track.info->trackId,
                                     verifyError.c_str());
                        verifyOk = false;
                        continue;
                    }
                    if (ownHash == ffHash)
                    {
                        std::printf("  track %u video: PASS (decoded frames sha256 %s...)\n",
                                    track.info->trackId, ownHash.substr(0, 16).c_str());
                    }
                    else
                    {
                        std::printf("  track %u video: FAIL (decoded frame hash differs)\n",
                                    track.info->trackId);
                        verifyOk = false;
                    }
                }
                else
                {
                    if (filesEqual(track.ownPath, track.ffmpegPath))
                    {
                        std::printf("  track %u audio: PASS (ADTS bytes identical)\n",
                                    track.info->trackId);
                    }
                    else
                    {
                        std::string ownHash;
                        std::string ffHash;
                        std::string verifyError;
                        const bool ownOk =
                            decodeContentHash(track.ownPath, false, ownHash, verifyError);
                        const bool ffOk = ownOk
                                              ? decodeContentHash(track.ffmpegPath, false,
                                                                  ffHash, verifyError)
                                              : false;
                        if (ownOk && ffOk && ownHash == ffHash)
                        {
                            std::printf("  track %u audio: PASS (decoded audio hash %s...; "
                                        "ADTS bytes differ)\n",
                                        track.info->trackId, ownHash.substr(0, 16).c_str());
                        }
                        else
                        {
                            std::printf("  track %u audio: FAIL (%s)\n",
                                        track.info->trackId,
                                        verifyError.empty() ? "content differs"
                                                            : verifyError.c_str());
                            verifyOk = false;
                        }
                    }
                }
            }
        }
        else if (useFfmpeg)
        {
            std::printf("\nverify: skipped\n");
        }

        if (keepOutputs)
        {
            std::printf("\noutputs kept at: %s\n", runDir.string().c_str());
        }
        else
        {
            std::filesystem::remove_all(runDir, ec);
            if (ec)
                std::printf("\nwarning: failed to remove %s: %s\n", runDir.string().c_str(),
                            ec.message().c_str());
        }

        return verifyOk ? 0 : 1;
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
