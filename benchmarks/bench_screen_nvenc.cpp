/*
 * @file    bench_screen_nvenc.cpp
 * @brief   显示器采集 + NVENC 基准测试。
 *
 *          用法：
 *              ./mediafilter2_screen_nvenc_bench [width height fps frames]
 *          默认 1280x720@60，共 600 帧（10 秒）。
 *
 *          输出：采集/编码帧率、码率、编码耗时、端到端延迟分位数、CPU 占用。
 */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <sys/resource.h>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;
using Clock = std::chrono::steady_clock;

namespace
{

double cpuSeconds()
{
    rusage usage{};
    getrusage(RUSAGE_SELF, &usage);
    return static_cast<double>(usage.ru_utime.tv_sec + usage.ru_stime.tv_sec)
           + static_cast<double>(usage.ru_utime.tv_usec + usage.ru_stime.tv_usec) / 1e6;
}

double percentile(const std::vector<double>& values, double p)
{
    if (values.empty())
        return 0.0;
    return values[std::min(values.size() - 1, static_cast<size_t>(p * values.size()))];
}

} // namespace

int main(int argc, char** argv)
{
#if !defined(MEDIAFILTER2_WITH_CUDA) || !defined(MEDIAFILTER2_WITH_X11)
    std::printf("此 benchmark 需要 CUDA 与 X11 支持\n");
    return 1;
#else
    int width = argc > 1 ? std::atoi(argv[1]) : 1280;
    int height = argc > 2 ? std::atoi(argv[2]) : 720;
    int fps = argc > 3 ? std::atoi(argv[3]) : 60;
    int frames = argc > 4 ? std::atoi(argv[4]) : 600;
    const char* backend = argc > 5 ? argv[5] : "auto";
    const char* profile = argc > 6 ? argv[6] : "serial";
    const char* queueOwner = argc > 7 ? argv[7] : "node";
    const char* queueBackend = argc > 8 ? argv[8] : "mutex";

    char config[2048];
    std::snprintf(config, sizeof(config), R"({
        "executor": { "profile": "%s" },
        "runtime": { "queue": { "owner": "%s", "backend": "%s" } },
        "nodes": [
            { "id": "screen", "type": "video.screen",
              "params": { "width": %d, "height": %d, "fps": %d, "frames": %d, "buffers": 4,
                          "backend": "%s" } },
            { "id": "enc", "type": "video.nvenc",
              "params": { "fps": %d, "bitrateKbps": 8000, "gop": 120 } }
        ],
        "edges": [ { "from": "screen", "to": "enc" } ]
    })", profile, queueOwner, queueBackend, width, height, fps, frames, backend, fps);

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromJson(config, &error))
    {
        std::printf("load failed: %s\n", error.c_str());
        return 1;
    }

    auto screen = std::dynamic_pointer_cast<ScreenCaptureFilter>(graph.videoFilter("screen"));
    auto encoder = std::dynamic_pointer_cast<NvencFilter>(graph.videoFilter("enc"));
    if (!screen || !encoder)
    {
        std::printf("missing screen/enc node\n");
        return 1;
    }

    const double cpuStart = cpuSeconds();
    const auto start = Clock::now();
    if (!graph.start() || !screen->ready())
    {
        std::printf("start failed: %s\n", screen->lastError().c_str());
        return 1;
    }

    std::printf("screen capture + NVENC: %dx%d@%d, %d frames, backend=%s profile=%s owner=%s queue=%s\n",
                screen->width(), screen->height(), screen->fps(), frames,
                screen->backendName(), profile, queueOwner, queueBackend);

    std::vector<double> latencies;
    latencies.reserve(static_cast<size_t>(frames));
    std::vector<VideoData::SPtr> pulled;
    pulled.reserve(static_cast<size_t>(frames));

    const auto deadline = start + std::chrono::seconds(std::max(20, frames / std::max(1, fps) + 10));
    while (static_cast<int>(pulled.size()) < frames && Clock::now() < deadline)
    {
        std::vector<VideoData::SPtr> batch;
        graph.pullVideo("enc", batch, 16);

        const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               Clock::now().time_since_epoch())
                               .count();
        for (const auto& frame : batch)
        {
            const auto codec = frame->getCodecData();
            if (!codec)
                continue;
            const std::string captureUs = frame->getMetaData("capture_us");
            if (!captureUs.empty())
                latencies.push_back(static_cast<double>(nowUs - std::stoll(captureUs)));
            pulled.push_back(frame);
        }

        if (static_cast<int>(pulled.size()) < frames)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    const double cpuUsed = cpuSeconds() - cpuStart;
    graph.stop();

    std::sort(latencies.begin(), latencies.end());

    const auto stats = encoder->stats();
    const double mbps = stats.bytes * 8.0 / std::max(0.001, elapsed) / 1e6;

    std::printf("frames=%zu elapsed=%.2fs fps=%.1f bitrate=%.2f Mbps (enc frames=%llu bytes=%llu)\n",
                pulled.size(), elapsed, pulled.size() / elapsed, mbps,
                static_cast<unsigned long long>(stats.frames),
                static_cast<unsigned long long>(stats.bytes));
    std::printf("captured=%llu dropped=%llu xerrors=%llu\n",
                static_cast<unsigned long long>(screen->capturedFrames()),
                static_cast<unsigned long long>(screen->droppedFrames()),
                static_cast<unsigned long long>(screen->xErrors()));
    std::printf("encode avg=%.2f ms/frame, CPU=%.1f%% (单核=100%%)\n",
                stats.totalEncodeMs / std::max<uint64_t>(1, stats.frames), cpuUsed / elapsed * 100.0);
    std::printf("latency(us): p50=%.0f p90=%.0f p99=%.0f max=%.0f\n",
                percentile(latencies, 0.50), percentile(latencies, 0.90),
                percentile(latencies, 0.99), latencies.empty() ? 0.0 : latencies.back());

    return pulled.empty() ? 2 : 0;
#endif
}
