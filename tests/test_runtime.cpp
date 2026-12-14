/*
 * @file    test_runtime.cpp
 * @brief   P0：RuntimePolicy / Clock / QueuePolicy / EOS 测试。
 */
#include <chrono>
#include <memory>
#include <string>
#include <cstring>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

VideoData::SPtr makeVideoFrame(int width = 32, int height = 16)
{
    auto picture = std::make_shared<PictureRaw>();
    if (!picture->allocData(PICTURE_FORMAT(width, height, PIXFMT_E_I420)))
        return nullptr;
    return std::make_shared<VideoData>(picture);
}

size_t pullUntil(mediafilter_graph& graph, const std::string& port,
                 std::vector<VideoData::SPtr>& out, size_t expected, int timeoutMs = 5000)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeoutMs);
    while (out.size() < expected && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo(port, out, expected - out.size());
        if (out.size() < expected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return out.size();
}

const char* kSourceOutput = R"({
    "executor": { "profile": "serial" },
    "runtime": %s,
    "nodes": [
        { "id": "src", "type": "video.source",
          "params": { "width": 32, "height": 16, "fps": %d, "frames": %d } },
        { "id": "out", "type": "video.passthrough" }
    ],
    "edges": [ { "from": "src", "to": "out" } ]
})";

std::string sourceConfig(const std::string& runtime, int fps, int frames)
{
    char buffer[2048];
    std::snprintf(buffer, sizeof(buffer), kSourceOutput, runtime.c_str(), fps, frames);
    return buffer;
}

} // namespace

TEST_CASE(runtime_policy_config_applied)
{
    const std::string config = sourceConfig(
        R"({"mode":"throughput","batch":2,"queue":{"capacity":3,"policy":"drop-oldest"}})",
        30, 5);

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.runtime().mode == PipelineMode::Throughput);
    CHECK_EQ(graph.runtime().defaultBatch, size_t(2));
    CHECK_EQ(graph.runtime().queueCapacity, size_t(3));
    CHECK(graph.runtime().queuePolicy == QueuePolicy::DropOldest);

    auto source = graph.videoFilter("src");
    CHECK(source != nullptr);
    if (source)
    {
        CHECK_EQ(source->inputCapacity(), size_t(3));
        CHECK_EQ(source->outputCapacity(), size_t(3));
        CHECK(source->queuePolicy() == QueuePolicy::DropOldest);
    }
}

TEST_CASE(runtime_policy_invalid_rejected)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(!graph.loadFromJson(sourceConfig(R"({"rate":0})", 30, 1), &error));
    CHECK(!error.empty());

    error.clear();
    CHECK(!graph.loadFromJson(sourceConfig(R"({"batch":0})", 30, 1), &error));
    CHECK(!error.empty());

    error.clear();
    CHECK(!graph.loadFromJson(
        sourceConfig(R"({"queue":{"policy":"bogus"}})", 30, 1), &error));
    CHECK(!error.empty());
}

TEST_CASE(queue_policy_block_drop_oldest_drop_newest)
{
    auto frame1 = makeVideoFrame();
    auto frame2 = makeVideoFrame();
    CHECK(frame1 != nullptr);
    CHECK(frame2 != nullptr);

    mediafilter<VideoData> filter("queue", 1, 4);
    CHECK_EQ(filter.push(frame1), int(MF_SUCCESS));
    CHECK_EQ(filter.push(frame2), int(MF_ERR_BUSY));
    CHECK_EQ(filter.inputCount(), size_t(1));

    filter.setQueuePolicy(QueuePolicy::DropOldest);
    CHECK_EQ(filter.push(frame2), int(MF_SUCCESS));
    CHECK_EQ(filter.inputCount(), size_t(1));
    CHECK_EQ(filter.stats().droppedFrames, uint64_t(1));

    filter.setQueuePolicy(QueuePolicy::DropNewest);
    CHECK_EQ(filter.push(frame1), int(MF_SUCCESS));
    CHECK_EQ(filter.inputCount(), size_t(1));
    CHECK_EQ(filter.stats().droppedFrames, uint64_t(2));
}

TEST_CASE(runtime_throughput_ignores_source_fps)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(
        sourceConfig(R"({"mode":"throughput"})", 1, 20), &error));
    CHECK(graph.start());

    const auto start = std::chrono::steady_clock::now();
    std::vector<VideoData::SPtr> frames;
    CHECK_EQ(pullUntil(graph, "out", frames, 20), size_t(20));
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    // fps=1 的源如果按实时节拍需要 20s；throughput 应远小于 2s
    CHECK(elapsed < 2.0);
    CHECK(graph.waitForEos(2000));
    CHECK(graph.isEos());
    graph.stop();
}

TEST_CASE(runtime_playback_rate_is_faster_than_realtime)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(
        sourceConfig(R"({"mode":"playback","rate":4.0})", 20, 10), &error));
    CHECK(graph.start());

    const auto start = std::chrono::steady_clock::now();
    std::vector<VideoData::SPtr> frames;
    CHECK_EQ(pullUntil(graph, "out", frames, 10), size_t(10));
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();

    // 20fps 的 10 帧实时约 0.5s；4x 应明显更快（留出调度余量）
    CHECK(elapsed < 0.4);
    CHECK(graph.waitForEos(2000));
    graph.stop();
}

TEST_CASE(runtime_eos_after_source_frames)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(
        sourceConfig(R"({"mode":"throughput"})", 60, 8), &error));
    CHECK(graph.start());
    CHECK(graph.state() == PipelineState::Running);

    std::vector<VideoData::SPtr> frames;
    CHECK_EQ(pullUntil(graph, "out", frames, 8), size_t(8));
    CHECK(graph.waitForEos(2000));
    CHECK(graph.state() == PipelineState::Eos);
    CHECK(graph.isEos());
    graph.stop();
    CHECK(graph.state() == PipelineState::Stopped);

    CHECK(graph.start());
    CHECK(graph.state() == PipelineState::Running);
    graph.stop();
}

TEST_CASE(runtime_eos_per_stage_source)
{
    const char* config = R"({
        "executor": { "profile": "per-stage" },
        "runtime": { "mode": "throughput" },
        "nodes": [
            { "id": "src", "type": "video.async_source",
              "params": { "width": 32, "height": 16, "fps": 200, "frames": 5,
                          "poolSize": 4 } },
            { "id": "out", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "out" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<VideoData::SPtr> frames;
    CHECK_EQ(pullUntil(graph, "out", frames, 5), size_t(5));
    CHECK(graph.waitForEos(2000));
    CHECK(graph.state() == PipelineState::Eos);
    graph.stop();
}

TEST_CASE(runtime_spsc_backend_serial_pipeline)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 64, "policy": "block", "backend": "spsc" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.videoFilter("a")->queueBackend() == QueueBackend::Spsc);
    CHECK(graph.start());

    const int count = 1000;
    for (int i = 0; i < count; ++i)
    {
        auto frame = makeVideoFrame();
        int result = MF_ERR_BUSY;
        while (result == MF_ERR_BUSY)
        {
            result = graph.pushVideo("a", frame);
            if (result == MF_ERR_BUSY)
                std::this_thread::yield();
        }

        VideoData::SPtr output;
        while (!graph.pullVideo("c", output))
            std::this_thread::yield();
    }

    graph.stop();
}

TEST_CASE(runtime_spsc_backend_per_stage_pipeline)
{
    const char* config = R"({
        "executor": { "profile": "per-stage" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 64, "policy": "block", "backend": "spsc" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.videoFilter("b")->queueBackend() == QueueBackend::Spsc);
    CHECK(graph.start());

    const int count = 1000;
    for (int i = 0; i < count; ++i)
    {
        auto frame = makeVideoFrame();
        int result = MF_ERR_BUSY;
        while (result == MF_ERR_BUSY)
        {
            result = graph.pushVideo("a", frame);
            if (result == MF_ERR_BUSY)
                std::this_thread::yield();
        }

        VideoData::SPtr output;
        while (!graph.pullVideo("c", output))
            std::this_thread::yield();
    }

    graph.stop();
}

TEST_CASE(runtime_spsc_multi_input_falls_back_to_mutex)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 16, "policy": "block", "backend": "spsc" } },
        "nodes": [
            { "id": "va", "type": "video.passthrough" },
            { "id": "vb", "type": "video.passthrough" },
            { "id": "mix", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "va", "to": "mix" }, { "from": "vb", "to": "mix" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    // mix 有 2 个上游，不能安全使用 SPSC，自动退回 mutex
    CHECK(graph.videoFilter("mix")->queueBackend() == QueueBackend::Mutex);
    CHECK(graph.videoFilter("va")->queueBackend() == QueueBackend::Spsc);
}

TEST_CASE(mediafilter_latest_backend_drop_oldest)
{
    mediafilter<VideoData> filter("latest", 4, 4);
    filter.setQueuePolicy(QueuePolicy::DropOldest);
    CHECK(filter.setQueueBackend(QueueBackend::Latest));

    for (int i = 1; i <= 5; ++i)
    {
        auto frame = makeVideoFrame();
        frame->getRawData()->setTimestamp(i);
        CHECK_EQ(filter.push(frame), int(MF_SUCCESS));
    }

    CHECK_EQ(filter.inputCount(), size_t(1));
    CHECK_EQ(filter.stats().droppedFrames, uint64_t(4));

    CHECK_EQ(filter.process(1), size_t(1));
    VideoData::SPtr output;
    CHECK(filter.pull(output));
    CHECK(output != nullptr);
    if (output)
        CHECK_EQ(output->getRawData()->timestamp(), int64_t(5));
    CHECK(filter.idle());
}

TEST_CASE(runtime_latest_backend_config)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "realtime",
                     "queue": { "capacity": 4, "backend": "latest" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.videoFilter("a")->queueBackend() == QueueBackend::Latest);
    CHECK(graph.videoFilter("b")->queueBackend() == QueueBackend::Latest);
    CHECK(graph.runtime().queuePolicy == QueuePolicy::DropOldest);
}

TEST_CASE(runtime_per_node_queue_overrides)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "realtime",
                     "queue": { "capacity": 8, "policy": "block", "backend": "mutex" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough",
              "queue": { "backend": "spsc", "capacity": 32 } },
            { "id": "b", "type": "video.passthrough",
              "queue": { "backend": "latest", "capacity": 2 } },
            { "id": "c", "type": "video.passthrough",
              "queue": { "backend": "mutex", "capacity": 6 } }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.videoFilter("a")->queueBackend() == QueueBackend::Spsc);
    CHECK_EQ(graph.videoFilter("a")->inputCapacity(), size_t(32));
    CHECK(graph.videoFilter("b")->queueBackend() == QueueBackend::Latest);
    CHECK(graph.videoFilter("b")->queuePolicy() == QueuePolicy::DropOldest);
    CHECK_EQ(graph.videoFilter("b")->inputCapacity(), size_t(2));
    CHECK(graph.videoFilter("c")->queueBackend() == QueueBackend::Mutex);
    CHECK_EQ(graph.videoFilter("c")->inputCapacity(), size_t(6));

    mediafilter_graph nodeBad;
    error.clear();
    const char* nodeBadConfig = R"({
        "runtime": { "queue": { "backend": "mutex", "policy": "block" } },
        "nodes": [ { "id": "a", "type": "video.passthrough",
                     "queue": { "backend": "latest", "policy": "block" } } ],
        "edges": []
    })";
    CHECK(!nodeBad.loadFromJson(nodeBadConfig, &error));
    CHECK(!error.empty());
}

TEST_CASE(runtime_mpmc_multi_input)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 16, "policy": "block", "backend": "mpmc" } },
        "nodes": [
            { "id": "va", "type": "video.passthrough" },
            { "id": "vb", "type": "video.passthrough" },
            { "id": "mix", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "va", "to": "mix" }, { "from": "vb", "to": "mix" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.videoFilter("mix")->queueBackend() == QueueBackend::Mpmc);
    CHECK(graph.videoFilter("va")->queueBackend() == QueueBackend::Mpmc);
    CHECK(graph.start());

    for (int i = 0; i < 100; ++i)
    {
        auto frame = makeVideoFrame();
        while (graph.pushVideo("va", frame) == MF_ERR_BUSY)
            std::this_thread::yield();
        while (graph.pushVideo("vb", frame) == MF_ERR_BUSY)
            std::this_thread::yield();

        std::vector<VideoData::SPtr> outputs;
        for (int attempts = 0; attempts < 1000 && outputs.empty(); ++attempts)
        {
            graph.pullVideo("mix", outputs, 8);
            if (outputs.empty())
                std::this_thread::yield();
        }
    }
    graph.stop();
}

TEST_CASE(mediafilter_direct_process_and_produce)
{
    mediafilter<VideoData> filter("direct");
    auto frame = makeVideoFrame();
    std::vector<VideoData::SPtr> output;
    CHECK_EQ(filter.processFrame(frame, output), int(MF_SUCCESS));
    CHECK_EQ(output.size(), size_t(1));
    CHECK_EQ(filter.inputCount(), size_t(0));
    CHECK_EQ(filter.outputCount(), size_t(0));
    CHECK_EQ(filter.stats().processedFrames, uint64_t(1));
    CHECK_EQ(filter.stats().outputFrames, uint64_t(1));

    VideoSourceFilter source("source", 16, 16, 30, 3);
    std::vector<VideoData::SPtr> produced;
    CHECK_EQ(source.produceFrame(produced), int(MF_SUCCESS));
    CHECK_EQ(produced.size(), size_t(1));
    CHECK_EQ(source.outputCount(), size_t(0));
    CHECK_EQ(source.stats().produceCalls, uint64_t(1));
}

TEST_CASE(runtime_graph_owned_edge_pipeline)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 64, "policy": "block", "owner": "graph" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 },
            { "id": "b", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 },
            { "id": "c", "type": "video.passthrough", "inputCapacity": 64, "outputCapacity": 64 }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.runtime().queueOwner == QueueOwner::Graph);
    CHECK(graph.start());

    const int count = 5000;
    for (int i = 0; i < count; ++i)
    {
        auto frame = makeVideoFrame();
        int result = MF_ERR_BUSY;
        while (result == MF_ERR_BUSY)
        {
            result = graph.pushVideo("a", frame);
            if (result == MF_ERR_BUSY)
                std::this_thread::yield();
        }

        VideoData::SPtr output;
        while (!graph.pullVideo("c", output))
            std::this_thread::yield();
    }
    graph.stop();
    CHECK_EQ(graph.backlog(), size_t(0));
}

TEST_CASE(runtime_graph_owned_source_eos)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput", "queue": { "owner": "graph" } },
        "nodes": [
            { "id": "src", "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 1000, "frames": 10 } },
            { "id": "out", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "out" } ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (frames.size() < 10 && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("out", frames, 16);
        if (frames.size() < 10)
            std::this_thread::yield();
    }
    CHECK_EQ(frames.size(), size_t(10));
    CHECK(graph.waitForEos(2000));
    graph.stop();
}

TEST_CASE(runtime_graph_owned_fanout_clones_branches)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 16, "policy": "block", "owner": "graph" } },
        "nodes": [
            { "id": "src", "type": "video.source",
              "params": { "width": 64, "height": 32, "fps": 1000, "frames": 1 } },
            { "id": "flip", "type": "video.flip" },
            { "id": "plain", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "flip" }, { "from": "src", "to": "plain" } ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<VideoData::SPtr> flipped;
    std::vector<VideoData::SPtr> plain;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((flipped.empty() || plain.empty()) && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("flip", flipped, 4);
        graph.pullVideo("plain", plain, 4);
        if (flipped.empty() || plain.empty())
            std::this_thread::yield();
    }
    CHECK_EQ(flipped.size(), size_t(1));
    CHECK_EQ(plain.size(), size_t(1));
    if (!flipped.empty() && !plain.empty())
    {
        auto f = flipped[0]->getRawData();
        auto p = plain[0]->getRawData();
        CHECK(f != nullptr && p != nullptr);
        if (f && p)
            CHECK(std::memcmp(f->data(), p->data(), f->size()) != 0);
    }
    graph.stop();
}

TEST_CASE(runtime_graph_owned_av_sources)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput", "queue": { "owner": "graph" } },
        "nodes": [
            { "id": "vsrc", "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 1000, "frames": 10 } },
            { "id": "vout", "type": "video.flip" },
            { "id": "asrc", "type": "audio.source",
              "params": { "samplerate": 48000, "channels": 2,
                          "samplesPerFrame": 480, "frames": 10 } },
            { "id": "aout", "type": "audio.gain", "params": { "gain": 1.0 } }
        ],
        "edges": [
            { "from": "vsrc", "to": "vout" },
            { "from": "asrc", "to": "aout" }
        ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<VideoData::SPtr> video;
    std::vector<AudioData::SPtr> audio;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while ((video.size() < 10 || audio.size() < 10)
           && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("vout", video, 16);
        graph.pullAudio("aout", audio, 16);
        if (video.size() < 10 || audio.size() < 10)
            std::this_thread::yield();
    }
    CHECK_EQ(video.size(), size_t(10));
    CHECK_EQ(audio.size(), size_t(10));
    CHECK(graph.waitForEos(2000));
    graph.stop();
}

TEST_CASE(runtime_graph_owned_edge_statistics)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "owner": "graph", "edgeStats": true } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "b", "to": "c" } ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    for (int i = 0; i < 100; ++i)
    {
        auto frame = makeVideoFrame();
        while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
            std::this_thread::yield();
        VideoData::SPtr output;
        while (!graph.pullVideo("c", output))
            std::this_thread::yield();
    }
    graph.stop();

    const auto edges = graph.edgeStatistics();
    CHECK_EQ(edges.size(), size_t(4));
    for (const auto& edge : edges)
    {
        CHECK_EQ(edge.pushed, uint64_t(100));
        CHECK_EQ(edge.popped, uint64_t(100));
        CHECK_EQ(edge.dropped, uint64_t(0));
        CHECK(edge.latencyMaxUs > 0);
    }
}

TEST_CASE(runtime_graph_owned_audio_source)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput", "queue": { "owner": "graph" } },
        "nodes": [
            { "id": "asrc", "type": "audio.source",
              "params": { "samplerate": 48000, "channels": 2,
                          "samplesPerFrame": 480, "frames": 10 } },
            { "id": "aout", "type": "audio.gain", "params": { "gain": 1.0 } }
        ],
        "edges": [ { "from": "asrc", "to": "aout" } ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<AudioData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (frames.size() < 10 && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullAudio("aout", frames, 16);
        if (frames.size() < 10)
            std::this_thread::yield();
    }
    CHECK_EQ(frames.size(), size_t(10));
    CHECK(graph.waitForEos(2000));
    graph.stop();
}

TEST_CASE(runtime_graph_owned_latest_branch)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "mode": "throughput",
                     "queue": { "capacity": 32, "policy": "block", "owner": "graph" } },
        "nodes": [
            { "id": "src", "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 1000, "frames": 10 } },
            { "id": "latest", "type": "video.passthrough",
              "queue": { "backend": "latest", "capacity": 2 } },
            { "id": "block", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "latest" }, { "from": "src", "to": "block" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());
    std::this_thread::sleep_for(std::chrono::milliseconds(200));

    std::vector<VideoData::SPtr> latest;
    graph.pullVideo("latest", latest, 16);
    CHECK_EQ(latest.size(), size_t(1));

    std::vector<VideoData::SPtr> blocked;
    graph.pullVideo("block", blocked, 32);
    CHECK_EQ(blocked.size(), size_t(10));
    graph.stop();
}

TEST_CASE(runtime_graph_owned_per_stage_source)
{
    const char* config = R"({
        "executor": { "profile": "per-stage" },
        "runtime": { "mode": "throughput", "queue": { "owner": "graph" } },
        "nodes": [
            { "id": "src", "type": "video.source",
              "params": { "width": 16, "height": 16, "fps": 1000, "frames": 10 } },
            { "id": "out", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "out" } ]
    })";
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    std::vector<VideoData::SPtr> frames;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (frames.size() < 10 && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo("out", frames, 16);
        if (frames.size() < 10)
            std::this_thread::yield();
    }
    CHECK_EQ(frames.size(), size_t(10));
    CHECK(graph.waitForEos(2000));
    graph.stop();
}

TEST_CASE(runtime_graph_owned_fanout)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "queue": { "capacity": 32, "owner": "graph" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" }, { "from": "a", "to": "c" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    for (int i = 0; i < 1000; ++i)
    {
        auto frame = makeVideoFrame();
        while (graph.pushVideo("a", frame) == MF_ERR_BUSY)
            std::this_thread::yield();

        VideoData::SPtr b;
        VideoData::SPtr c;
        while (!graph.pullVideo("b", b))
            std::this_thread::yield();
        while (!graph.pullVideo("c", c))
            std::this_thread::yield();
    }
    graph.stop();
}

TEST_CASE(runtime_graph_owned_multi_input)
{
    const char* config = R"({
        "executor": { "profile": "serial" },
        "runtime": { "queue": { "capacity": 32, "owner": "graph" } },
        "nodes": [
            { "id": "va", "type": "video.passthrough" },
            { "id": "vb", "type": "video.passthrough" },
            { "id": "mix", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "va", "to": "mix" }, { "from": "vb", "to": "mix" } ]
    })";

    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(config, &error));
    CHECK(graph.start());

    for (int i = 0; i < 1000; ++i)
    {
        auto frame = makeVideoFrame();
        const char* port = (i % 2 == 0) ? "va" : "vb";
        while (graph.pushVideo(port, frame) == MF_ERR_BUSY)
            std::this_thread::yield();

        VideoData::SPtr output;
        while (!graph.pullVideo("mix", output))
            std::this_thread::yield();
    }
    graph.stop();
}

TEST_CASE(runtime_auto_queue_backend)
{
    mediafilter_graph chain;
    std::string error;
    const char* chainConfig = R"({
        "executor": { "profile": "serial" },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" } ]
    })";
    CHECK(chain.loadFromJson(chainConfig, &error));
    CHECK(chain.videoFilter("a")->queueBackend() == QueueBackend::Spsc);

    mediafilter_graph fanin;
    const char* faninConfig = R"({
        "executor": { "profile": "per-stage" },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "mix", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "mix" }, { "from": "b", "to": "mix" } ]
    })";
    CHECK(fanin.loadFromJson(faninConfig, &error));
    CHECK(fanin.videoFilter("mix")->queueBackend() == QueueBackend::Mutex);

    mediafilter_graph fanin4;
    const char* fanin4Config = R"({
        "executor": { "profile": "per-stage" },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" },
            { "id": "d", "type": "video.passthrough" },
            { "id": "mix", "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "a", "to": "mix" }, { "from": "b", "to": "mix" },
            { "from": "c", "to": "mix" }, { "from": "d", "to": "mix" }
        ]
    })";
    CHECK(fanin4.loadFromJson(fanin4Config, &error));
    CHECK(fanin4.videoFilter("mix")->queueBackend() == QueueBackend::Mpmc);

    mediafilter_graph latest;
    const char* latestConfig = R"({
        "executor": { "profile": "serial" },
        "runtime": { "queue": { "policy": "drop-oldest" } },
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "a", "to": "b" } ]
    })";
    CHECK(latest.loadFromJson(latestConfig, &error));
    CHECK(latest.videoFilter("a")->queueBackend() == QueueBackend::Latest);
}

TEST_CASE(media_clock_rate)
{
    media_clock clock;
    clock.start();
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int64_t realtime = clock.nowUs();
    CHECK(realtime >= 10000);
    CHECK(realtime < 200000);

    clock.setRate(2.0);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const int64_t accelerated = clock.nowUs();
    CHECK(accelerated > realtime + 20000);
}
