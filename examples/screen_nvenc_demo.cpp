/*
 * @file    screen_nvenc_demo.cpp
 * @brief   显示器采集 + NVENC 硬件编码 demo。
 *
 *          数据路径：
 *              X11 XShm 抓屏(BGRX) -> CUDA H2D -> NVENC ARGB 输入
 *              -> H.264 Annex-B -> 写文件
 *
 *          用法：
 *              ./mediafilter2_screen_nvenc_demo [out.h264] [width height fps frames]
 *              ./mediafilter2_screen_nvenc_demo examples/configs/screen_nvenc.json [out.h264]
 *
 *          width/height 为 0 表示全屏；默认 /tmp/mediafilter2_screen.h264。
 *          结束后可直接用 ffprobe/ffmpeg 校验输出。
 */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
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

bool endsWith(const std::string& text, const std::string& suffix)
{
    return text.size() >= suffix.size()
           && text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

double percentile(const std::vector<double>& values, double p)
{
    if (values.empty())
        return 0.0;
    const size_t index = std::min(values.size() - 1, static_cast<size_t>(p * values.size()));
    return values[index];
}

} // namespace

int main(int argc, char** argv)
{
#if !defined(MEDIAFILTER2_WITH_CUDA) || !defined(MEDIAFILTER2_WITH_X11)
    std::printf("此 demo 需要 CUDA 与 X11 支持（重新构建并确保检测到 CUDA/X11）\n");
    return 1;
#else
    std::string outputPath = "/tmp/mediafilter2_screen.h264";
    std::string configPath;
    int width = 0;
    int height = 0;
    int fps = 60;
    int frames = 300;

    if (argc > 1 && endsWith(argv[1], ".json"))
    {
        configPath = argv[1];
        if (argc > 2)
            outputPath = argv[2];
        if (argc <= 3)
            frames = 0;  // 配置模式下默认采到 source 结束/空闲
    }
    else
    {
        if (argc > 1)
            outputPath = argv[1];
        if (argc > 2)
            width = std::atoi(argv[2]);
        if (argc > 3)
            height = std::atoi(argv[3]);
        if (argc > 4)
            fps = std::atoi(argv[4]);
        if (argc > 5)
            frames = std::atoi(argv[5]);
    }

    std::string json;
    if (!configPath.empty())
    {
        json = configPath;
    }
    else
    {
        char buffer[1024];
        std::snprintf(buffer, sizeof(buffer), R"({
            "name": "screen_nvenc_demo",
            "nodes": [
                { "id": "screen", "type": "video.screen",
                  "params": { "width": %d, "height": %d, "fps": %d, "frames": %d,
                              "buffers": 4 } },
                { "id": "enc", "type": "video.nvenc",
                  "params": { "fps": %d, "bitrateKbps": 8000, "gop": 120 } }
            ],
            "edges": [ { "from": "screen", "to": "enc" } ]
        })", width, height, fps, frames, fps);
        json = buffer;
    }

    mediafilter_graph graph;
    std::string error;
    const bool loaded = configPath.empty() ? graph.loadFromJson(json, &error)
                                           : graph.loadFromFile(json, &error);
    if (!loaded)
    {
        std::printf("加载 Graph 配置失败: %s\n", error.c_str());
        return 1;
    }

    std::printf("%s\n", graph.describe().c_str());

    auto screen = std::dynamic_pointer_cast<ScreenCaptureFilter>(graph.videoFilter("screen"));
    if (!screen)
    {
        std::printf("Graph 中没有 screen 节点\n");
        return 1;
    }

    const double cpuStart = cpuSeconds();
    const auto start = Clock::now();
    if (!graph.start())
    {
        std::printf("启动 Graph 失败\n");
        return 1;
    }

    if (!screen->ready())
    {
        std::printf("屏幕采集初始化失败: %s\n", screen->lastError().c_str());
        graph.stop();
        return 1;
    }

    if (frames > 0)
        std::printf("采集 %dx%d @ %d fps，backend=%s，目标 %d 帧\n", screen->width(),
                    screen->height(), screen->fps(), screen->backendName(), frames);
    else
        std::printf("采集 %dx%d @ %d fps，backend=%s（采到 source 结束/空闲）\n",
                    screen->width(), screen->height(), screen->fps(), screen->backendName());
    if (!screen->fallbackReason().empty())
        std::printf("后端回退原因: %s\n", screen->fallbackReason().c_str());
    std::printf("\n");

    std::ofstream output(outputPath, std::ios::binary);
    if (!output)
    {
        std::printf("无法写入 %s\n", outputPath.c_str());
        graph.stop();
        return 1;
    }

    std::vector<double> latencies;
    latencies.reserve(static_cast<size_t>(frames));
    std::vector<VideoData::SPtr> pulled;
    pulled.reserve(static_cast<size_t>(frames));

    const auto deadline = start + std::chrono::seconds(
                                      frames > 0 ? std::max(10, frames / std::max(1, fps) + 5)
                                                 : 15);
    auto lastProgress = start;
    auto lastFrameTime = start;
    while ((frames <= 0 || static_cast<int>(pulled.size()) < frames) && Clock::now() < deadline)
    {
        std::vector<VideoData::SPtr> batch;
        graph.pullVideo("enc", batch, 16);

        const auto now = Clock::now();
        const auto nowUs = std::chrono::duration_cast<std::chrono::microseconds>(
                               now.time_since_epoch())
                               .count();
        if (!batch.empty())
            lastFrameTime = now;

        for (const auto& frame : batch)
        {
            const auto codec = frame->getCodecData();
            if (!codec)
                continue;

            output.write(reinterpret_cast<const char*>(codec->data()),
                         static_cast<std::streamsize>(codec->size()));

            const std::string captureUs = frame->getMetaData("capture_us");
            if (!captureUs.empty())
            {
                const long long captured = std::stoll(captureUs);
                latencies.push_back(static_cast<double>(nowUs - captured));
            }
            pulled.push_back(frame);
        }

        if (frames <= 0 || static_cast<int>(pulled.size()) < frames)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));

        if (frames <= 0)
        {
            if (!pulled.empty())
            {
                if (!batch.empty())
                    lastProgress = Clock::now();
                else if (Clock::now() - lastProgress > std::chrono::seconds(1))
                    break;
            }
        }
    }

    output.close();

    const double elapsed = std::max(
        0.001, std::chrono::duration<double>(lastFrameTime - start).count());
    const double cpuUsed = cpuSeconds() - cpuStart;

    graph.stop();

    std::sort(latencies.begin(), latencies.end());

    std::printf("输出: %zu 帧, %.2f s (%.1f fps), %.1f%% CPU (单核=100%%)\n",
                pulled.size(), elapsed, pulled.size() / elapsed, cpuUsed / elapsed * 100.0);
    std::printf("采集: captured=%llu dropped=%llu xerrors=%llu\n",
                static_cast<unsigned long long>(screen->capturedFrames()),
                static_cast<unsigned long long>(screen->droppedFrames()),
                static_cast<unsigned long long>(screen->xErrors()));

    auto encoder = std::dynamic_pointer_cast<NvencFilter>(graph.videoFilter("enc"));
    if (encoder)
    {
        const auto stats = encoder->stats();
        std::printf("编码: %llu 帧, %.2f Mbps, %.2f ms/帧, 关键帧 %llu\n",
                    static_cast<unsigned long long>(stats.frames),
                    stats.bytes * 8.0 / std::max(0.001, elapsed) / 1e6,
                    stats.totalEncodeMs / std::max<uint64_t>(1, stats.frames),
                    static_cast<unsigned long long>(stats.keyframes));
        if (!encoder->lastError().empty())
            std::printf("编码错误: %s\n", encoder->lastError().c_str());
    }

    if (!latencies.empty())
    {
        std::printf("端到端延迟(采集->码流可取): p50=%.2f ms p90=%.2f ms p99=%.2f ms max=%.2f ms\n",
                    percentile(latencies, 0.50) / 1000.0, percentile(latencies, 0.90) / 1000.0,
                    percentile(latencies, 0.99) / 1000.0, latencies.back() / 1000.0);
    }

    std::printf("\n文件: %s\n校验: ffprobe -show_streams %s\n", outputPath.c_str(),
                outputPath.c_str());
    return pulled.empty() ? 2 : 0;
#endif
}
