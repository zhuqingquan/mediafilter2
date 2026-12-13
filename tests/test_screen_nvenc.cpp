/*
 * @file    test_screen_nvenc.cpp
 * @brief   显示器采集 + NVENC 编码测试（需要 X11/CUDA/显示环境，否则跳过）。
 */
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"
#include "mediafilter2/buffer/gl_texture_surface.h"

using namespace zMedia;

namespace
{

#if defined(MEDIAFILTER2_WITH_CUDA)

std::vector<int> parseNalTypes(const uint8_t* data, size_t size)
{
    std::vector<int> types;
    for (size_t i = 0; i + 3 < size;)
    {
        if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 0 && data[i + 3] == 1)
        {
            if (i + 4 < size)
                types.push_back(data[i + 4] & 0x1F);
            i += 4;
        }
        else if (data[i] == 0 && data[i + 1] == 0 && data[i + 2] == 1)
        {
            if (i + 3 < size)
                types.push_back(data[i + 3] & 0x1F);
            i += 3;
        }
        else
        {
            ++i;
        }
    }
    return types;
}

bool containsNal(const std::vector<int>& types, int nalType)
{
    for (int type : types)
    {
        if (type == nalType)
            return true;
    }
    return false;
}

PictureRaw::SPtr makeHostNv12Frame(int width, int height, int index)
{
    auto picture = std::make_shared<PictureRaw>();
    const PICTURE_FORMAT format(width, height, PIXFMT_E_NV12);
    if (!picture->allocData(format))
        return nullptr;

    PictureRaw::PlaneInfo yPlane;
    PictureRaw::PlaneInfo uvPlane;
    if (!picture->planeInfo(0, yPlane) || !picture->planeInfo(1, uvPlane))
        return nullptr;

    for (int y = 0; y < height; ++y)
        for (int x = 0; x < width; ++x)
            yPlane.data[y * yPlane.stride + x] = static_cast<uint8_t>((x + y + index * 3) & 0xFF);

    for (int y = 0; y < uvPlane.height; ++y)
        for (int x = 0; x < uvPlane.width * 2; ++x)
            uvPlane.data[y * uvPlane.stride + x] = 128;

    picture->setTimestamp(index * 33333);
    return picture;
}

#endif // MEDIAFILTER2_WITH_CUDA

} // namespace

#if defined(MEDIAFILTER2_WITH_CUDA)

TEST_CASE(nvenc_filter_encodes_host_nv12)
{
    std::string error;
    if (!NvencEncoder::isAvailable(&error))
    {
        std::printf("    skip: NVENC unavailable (%s)\n", error.c_str());
        return;
    }

    NvencFilter filter("enc", 30, 800, 15, 320, 240);
    filter.startNode();

    std::vector<uint8_t> all;
    std::vector<int> firstNalTypes;

    for (int i = 0; i < 15; ++i)
    {
        auto picture = makeHostNv12Frame(320, 240, i);
        CHECK(picture != nullptr);
        auto frame = std::make_shared<VideoData>(picture);

        CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
        CHECK_EQ(filter.process(1), size_t(1));

        VideoData::SPtr output;
        CHECK(filter.pull(output));
        CHECK(output != nullptr);
        CHECK(output->hasCodecData());
        CHECK(!output->hasRawData());

        const auto codec = output->getCodecData();
        CHECK(codec != nullptr);
        if (!codec)
            continue;

        CHECK_EQ(codec->getFrameType(), uint32_t(FOURCC_H264));
        CHECK(codec->size() > 0);
        CHECK_EQ(codec->getPts(), int64_t(i) * 33333);

        const auto nalTypes = parseNalTypes(codec->data(), codec->size());
        CHECK(!nalTypes.empty());

        if (i == 0)
        {
            firstNalTypes = nalTypes;
            CHECK(containsNal(nalTypes, 7));  // SPS
            CHECK(containsNal(nalTypes, 8));  // PPS
            CHECK(containsNal(nalTypes, 5));  // IDR
            CHECK_EQ(codec->getSubtype(), uint32_t(Frame_IDR));
        }

        all.insert(all.end(), codec->data(), codec->data() + codec->size());
    }

    const auto stats = filter.stats();
    CHECK_EQ(stats.frames, uint64_t(15));
    CHECK(stats.bytes > 0);
    CHECK_EQ(stats.keyframes, uint64_t(1));  // 第一帧 + 第 0 帧（gop 内只有一帧 IDR）

    filter.stopNode();
    CHECK(!filter.encoderReady());
}

#endif // MEDIAFILTER2_WITH_CUDA

#if defined(MEDIAFILTER2_WITH_CUDA) && defined(MEDIAFILTER2_WITH_X11)

TEST_CASE(video_display_shows_host_frame)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    VideoDisplayFilter display("display", "mediafilter2 test preview", 4, 1, "", 32, 24);
    display.startNode();
    if (!display.ready())
    {
        std::printf("    skip: display unavailable (%s)\n", display.lastError().c_str());
        display.stopNode();
        return;
    }

    auto picture = std::make_shared<PictureRaw>();
    CHECK(picture->allocData(PICTURE_FORMAT(64, 32, PIXFMT_E_BGRX)));
    if (picture->data() != nullptr)
        std::memset(picture->data(), 0x40, picture->size());
    auto frame = std::make_shared<VideoData>(picture);

    CHECK_EQ(display.push(frame), int(MF_SUCCESS));
    CHECK_EQ(display.process(1), size_t(1));
    CHECK_EQ(display.displayedFrames(), uint64_t(1));
    CHECK(!display.windowClosed());

    display.stopNode();
    CHECK(!display.ready());
}

TEST_CASE(screen_capture_produces_device_frames)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    // 测试会保留所有帧，ring 需要 >= 帧数，否则 buffer 不释放会触发丢帧
    ScreenCaptureFilter source("screen", 320, 240, 0, 0, 30, 5, 8);
    source.startNode();

    if (!source.ready())
    {
        std::printf("    skip: screen capture unavailable (%s)\n", source.lastError().c_str());
        source.stopNode();
        return;
    }

    CHECK_EQ(source.width(), 320);
    CHECK_EQ(source.height(), 240);

    // 节点内部没有采集线程：不调用 produce() 就应保持 0 帧
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK_EQ(source.capturedFrames(), uint64_t(0));

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (frames.size() < 5 && std::chrono::steady_clock::now() < deadline)
    {
        if (source.produce() == MF_SUCCESS)
        {
            VideoData::SPtr output;
            while (source.pull(output))
                frames.push_back(output);
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    CHECK_EQ(frames.size(), size_t(5));
    for (const auto& frame : frames)
    {
        const auto raw = frame->getRawData();
        CHECK(raw != nullptr);
        CHECK_EQ(raw->format().w, 320);
        CHECK_EQ(raw->format().h, 240);
        CHECK(raw->hasMediaBuffer());

        const BufferPtr& buffer = raw->mediaBuffer();
        CHECK(buffer != nullptr);
        CHECK(buffer->isDevice());
        CHECK(buffer->surface() != nullptr);
    }

    source.stopNode();
    CHECK(!source.ready());
}

TEST_CASE(screen_backend_xshm_explicit)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    ScreenCaptureFilter source("screen", 320, 240, 0, 0, 30, 3, 4, 1, 4, "xshm");
    source.startNode();
    if (!source.ready())
    {
        std::printf("    skip: xshm unavailable (%s)\n", source.lastError().c_str());
        source.stopNode();
        return;
    }

    CHECK_EQ(std::string(source.backendName()), std::string("xshm"));

    int frames = 0;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (frames < 3 && std::chrono::steady_clock::now() < deadline)
    {
        if (source.produce() == MF_SUCCESS)
        {
            VideoData::SPtr output;
            while (source.pull(output))
                ++frames;
        }
        else
        {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
    CHECK_EQ(frames, 3);
    source.stopNode();
}

TEST_CASE(screen_backend_auto_selection)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    ScreenCaptureFilter source("screen", 320, 240, 0, 0, 30, 3, 4, 1, 4, "auto");
    source.startNode();
    if (!source.ready())
    {
        std::printf("    skip: no usable backend (%s)\n", source.lastError().c_str());
        source.stopNode();
        return;
    }

    const std::string backend = source.backendName();
    CHECK(backend == "xcomposite" || backend == "xshm");
    if (backend == "xshm")
        CHECK(!source.fallbackReason().empty());

    source.stopNode();
}

TEST_CASE(screen_backend_xcomposite_explicit)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    ScreenCaptureFilter source("screen", 320, 240, 0, 0, 30, 3, 4, 1, 4, "xcomposite");
    source.startNode();
    if (!source.ready())
    {
        std::printf("    skip: xcomposite unavailable (%s)\n", source.lastError().c_str());
        source.stopNode();
        return;
    }

    CHECK_EQ(std::string(source.backendName()), std::string("xcomposite"));
    CHECK(source.fallbackReason().empty());
    source.stopNode();
}

TEST_CASE(screen_backend_invalid_rejected)
{
    const char* config = R"({
        "nodes": [
            { "id": "screen", "type": "video.screen",
              "params": { "width": 320, "height": 240, "backend": "bogus" } }
        ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(!graph.loadFromJson(config, &error));
    CHECK(error.find("backend") != std::string::npos);
}

TEST_CASE(screen_capture_to_nvenc_end_to_end)
{
    if (std::getenv("DISPLAY") == nullptr)
    {
        std::printf("    skip: DISPLAY not set\n");
        return;
    }

    std::string error;
    if (!NvencEncoder::isAvailable(&error))
    {
        std::printf("    skip: NVENC unavailable (%s)\n", error.c_str());
        return;
    }

    const char* config = R"({
        "name": "screen_to_nvenc",
        "nodes": [
            { "id": "screen", "type": "video.screen",
              "params": { "width": 320, "height": 240, "fps": 30, "frames": 10,
                          "buffers": 3 } },
            { "id": "enc", "type": "video.nvenc",
              "params": { "fps": 30, "bitrateKbps": 800, "gop": 30 } }
        ],
        "edges": [ { "from": "screen", "to": "enc" } ]
    })";

    mediafilter_graph graph;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());
    CHECK_EQ(graph.executor().sourceThreadCount(), size_t(1));
    CHECK_EQ(graph.executor().threadCount(), size_t(2));  // 视频驱动 + screen worker

    auto screen = std::dynamic_pointer_cast<ScreenCaptureFilter>(graph.videoFilter("screen"));
    CHECK(screen != nullptr);
    if (screen && screen->ready())
        std::printf("    backend: %s\n", screen->backendName());
    if (screen && !screen->ready())
    {
        std::printf("    skip: screen capture unavailable (%s)\n", screen->lastError().c_str());
        graph.stop();
        return;
    }

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (frames.size() < 10 && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("enc", frames, 4);
        if (frames.size() < 10)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }

    CHECK_EQ(frames.size(), size_t(10));
    for (const auto& frame : frames)
    {
        CHECK(frame->hasCodecData());
        CHECK(frame->getCodecData() != nullptr);
        if (frame->getCodecData())
            CHECK(frame->getCodecData()->size() > 0);
    }

    // xcomposite 路径必须走 GL texture -> CUDA array 的零拷贝编码
    if (screen && std::string(screen->backendName()) == "xcomposite")
    {
        auto encoder = std::dynamic_pointer_cast<NvencFilter>(graph.videoFilter("enc"));
        CHECK(encoder != nullptr);
        if (encoder)
            CHECK(encoder->cudaArrayFrames() > 0);
    }

    // 第一帧应为 IDR，并带 SPS/PPS
    if (!frames.empty() && frames.front()->getCodecData())
    {
        const auto codec = frames.front()->getCodecData();
        const auto nalTypes = parseNalTypes(codec->data(), codec->size());
        CHECK(containsNal(nalTypes, 7));
        CHECK(containsNal(nalTypes, 5));
    }

    graph.stop();
    CHECK_EQ(graph.executor().threadCount(), size_t(0));
}

#endif // MEDIAFILTER2_WITH_CUDA && MEDIAFILTER2_WITH_X11
