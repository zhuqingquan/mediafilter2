/*
 * @file    screen_nvenc_display_demo.cpp
 * @brief   屏幕采集 -> 同时 NVENC 编码 + X11 窗口显示。
 *
 *          验证 Executor profile：采集源 worker、编码 stage、显示 stage 并行。
 */
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

const char* profileName(graph_executor::Profile profile)
{
    switch (profile)
    {
    case graph_executor::Profile::Serial: return "serial";
    case graph_executor::Profile::Inline: return "inline";
    case graph_executor::Profile::Pool: return "pool";
    case graph_executor::Profile::PerStage: return "per-stage";
    }
    return "unknown";
}

} // namespace

int main(int argc, char** argv)
{
    std::string configPath = "examples/configs/screen_nvenc_display.json";
    std::string outputPath = "/tmp/mediafilter2_screen_display.h264";
    int targetFrames = 300;

    if (argc > 1)
        configPath = argv[1];
    if (argc > 2)
        outputPath = argv[2];
    if (argc > 3)
        targetFrames = std::max(0, std::atoi(argv[3]));

    mediafilter_graph graph;
    std::string error;
    if (!graph.loadFromFile(configPath, &error))
    {
        std::printf("加载配置失败: %s\n", error.c_str());
        return 1;
    }

    if (!graph.start())
    {
        std::printf("Graph 启动失败\n");
        return 1;
    }

    auto screen = std::dynamic_pointer_cast<ScreenCaptureFilter>(graph.videoFilter("screen"));
    auto display = std::dynamic_pointer_cast<VideoDisplayFilter>(graph.videoFilter("display"));
    auto encoder = std::dynamic_pointer_cast<NvencFilter>(graph.videoFilter("enc"));
    if (!screen || !display || !encoder)
    {
        std::printf("配置需要 screen/display/enc 三个节点\n");
        graph.stop();
        return 1;
    }

    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::printf("backend=%s profile=%s executorThreads=%zu sourceWorkers=%zu\n",
                screen->backendName(), profileName(graph.executor().config().profile),
                graph.executor().threadCount(), graph.executor().sourceThreadCount());
    for (const std::string& warning : graph.executor().warnings())
        std::printf("executor warning: %s\n", warning.c_str());

    std::ofstream output(outputPath, std::ios::binary);
    if (!output)
    {
        std::printf("无法写 %s\n", outputPath.c_str());
        graph.stop();
        return 1;
    }

    const auto start = std::chrono::steady_clock::now();
    auto lastProgress = start;
    size_t written = 0;

    while (!display->windowClosed() && (targetFrames <= 0 || written < size_t(targetFrames)))
    {
        std::vector<VideoData::SPtr> batch;
        graph.pullVideo("enc", batch, 16);
        if (!batch.empty())
            lastProgress = std::chrono::steady_clock::now();

        for (const auto& frame : batch)
        {
            const auto codec = frame->getCodecData();
            if (!codec)
                continue;
            output.write(reinterpret_cast<const char*>(codec->data()),
                         static_cast<std::streamsize>(codec->size()));
            ++written;
        }

        if (std::chrono::steady_clock::now() - lastProgress > std::chrono::seconds(5))
            break;
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    output.close();

    std::printf("displayed=%llu encoded=%zu elapsed=%.2fs (%.1f fps)\n",
                static_cast<unsigned long long>(display->displayedFrames()), written, elapsed,
                written / std::max(0.001, elapsed));
    std::printf("output=%s\n", outputPath.c_str());

    graph.stop();
    return written > 0 ? 0 : 2;
}
