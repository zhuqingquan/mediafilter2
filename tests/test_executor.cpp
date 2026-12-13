/*
 * @file    test_executor.cpp
 * @brief   Graph Executor 线程所有权 / 源 worker / 产帧背压测试。
 */
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

class SlowFilter : public mediafilter<VideoData>
{
public:
    explicit SlowFilter(std::string id, int delayMs)
        : mediafilter<VideoData>(std::move(id), 8, 8), m_delayMs(delayMs)
    {
    }

protected:
    int onProcess(frame_ptr in, output_sink& out) override
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(m_delayMs));
        return out.emit(std::move(in));
    }

private:
    int m_delayMs;
};

bool createSlowFilter(const FilterCreateRequest& request, FilterInstance& out,
                      std::string* /*error*/)
{
    int64_t delayMs = 3;
    const json::JsonValue* value = request.params ? request.params->find("delayMs") : nullptr;
    if (value != nullptr && value->isInt())
        delayMs = value->asInt();

    out.kind = MediaKind::Video;
    out.video = std::make_shared<SlowFilter>(request.id, static_cast<int>(delayMs));
    return true;
}

} // namespace

TEST_CASE(graph_executor_parallel_branches)
{
    static const bool registered = []() {
        FilterRegistry::instance().addType("test.slow", MediaKind::Video, createSlowFilter);
        return true;
    }();
    (void)registered;

    auto makeConfig = [](const std::string& profile) {
        return std::string(R"({
            "name": "parallel_branches",
            "executor": { "profile": ")") + profile + R"(", "threads": 2 },
            "nodes": [
                { "id": "src", "type": "video.source",
                  "params": { "width": 64, "height": 64, "fps": 1000, "frames": 40 },
                  "outputCapacity": 8 },
                { "id": "a", "type": "test.slow", "params": { "delayMs": 3 } },
                { "id": "b", "type": "test.slow", "params": { "delayMs": 3 } }
            ],
            "edges": [
                { "from": "src", "to": "a" },
                { "from": "src", "to": "b" }
            ]
        })";
    };

    auto run = [&](const std::string& profile) {
        mediafilter_graph graph;
        std::string error;
        CHECK(graph.loadFromJson(makeConfig(profile), &error));
        const auto start = std::chrono::steady_clock::now();
        CHECK(graph.start());

        size_t a = 0;
        size_t b = 0;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
        while ((a < 40 || b < 40) && std::chrono::steady_clock::now() < deadline)
        {
            std::vector<VideoData::SPtr> frames;
            graph.pullVideo("a", frames, 8);
            a += frames.size();
            frames.clear();
            graph.pullVideo("b", frames, 8);
            b += frames.size();
            if (a < 40 || b < 40)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }

        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
        graph.stop();
        CHECK_EQ(a, size_t(40));
        CHECK_EQ(b, size_t(40));
        return elapsed;
    };

    const double serial = run("serial");
    const double perStage = run("per-stage");
    const double pool = run("pool");

    std::printf("    serial=%.3fs per-stage=%.3fs pool=%.3fs\n", serial, perStage, pool);
    CHECK(perStage < serial);
    CHECK(pool < serial);
}

namespace
{

std::string asyncGraph(const std::string& executor)
{
    return std::string(R"({
        "name": "executor_async",
        "executor": )") + executor + R"(,
        "nodes": [
            { "id": "src", "type": "video.async_source",
              "params": { "width": 32, "height": 16, "fps": 200, "frames": 5,
                          "poolSize": 4, "bufferCapacity": 2 } },
            { "id": "out", "type": "video.passthrough" }
        ],
        "edges": [ { "from": "src", "to": "out" } ]
    })";
}

const char* kAsyncGraph = R"({
    "name": "executor_async",
    "nodes": [
        { "id": "src", "type": "video.async_source",
          "params": { "width": 32, "height": 16, "fps": 200, "frames": 5,
                      "poolSize": 4, "bufferCapacity": 2 } },
        { "id": "out", "type": "video.passthrough" }
    ],
    "edges": [ { "from": "src", "to": "out" } ]
})";

size_t pullUntil(mediafilter_graph& graph, const std::string& port,
                 std::vector<VideoData::SPtr>& out, size_t expected)
{
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
    while (out.size() < expected && std::chrono::steady_clock::now() < deadline)
    {
        graph.pullVideo(port, out, expected - out.size());
        if (out.size() < expected)
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return out.size();
}

} // namespace

TEST_CASE(graph_executor_owns_threads)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(kAsyncGraph, &error));
    CHECK(graph.start());

    CHECK(graph.executor().isRunning());
    CHECK_EQ(graph.executor().threadCount(), size_t(2));       // 视频驱动 + source worker
    CHECK_EQ(graph.executor().sourceThreadCount(), size_t(1));

    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(pullUntil(graph, "out", outputs, 5), size_t(5));

    graph.stop();
    CHECK(!graph.executor().isRunning());
    CHECK_EQ(graph.executor().threadCount(), size_t(0));
    CHECK_EQ(graph.executor().sourceThreadCount(), size_t(0));
}

TEST_CASE(graph_executor_profiles)
{
    struct Case
    {
        const char* profile;
        size_t threads;
        size_t sourceThreads;
    };
    const Case cases[] = {
        { "inline", 1, 0 },
        { "pool", 4, 1 },       // 1 source + 1 scheduler + 2 pool workers
        { "per-stage", 2, 0 },  // src + out
    };

    for (const Case& item : cases)
    {
        mediafilter_graph graph;
        std::string error;
        const std::string executor = std::string("{\"profile\": \"") + item.profile
                                     + "\", \"threads\": 2}";
        CHECK(graph.loadFromJson(asyncGraph(executor), &error));
        CHECK(graph.start());

        CHECK_EQ(graph.executor().threadCount(), item.threads);
        CHECK_EQ(graph.executor().sourceThreadCount(), item.sourceThreads);

        std::vector<VideoData::SPtr> outputs;
        CHECK_EQ(pullUntil(graph, "out", outputs, 5), size_t(5));

        graph.stop();
        CHECK_EQ(graph.executor().threadCount(), size_t(0));
    }
}

TEST_CASE(graph_executor_thread_affinity_config)
{
    mediafilter_graph graph;
    std::string error;
    const std::string config = asyncGraph(
        R"({"profile": "serial", "videoCpu": 0, "sourceCpu": 0, "sourcePriority": 10})");
    CHECK(graph.loadFromJson(config, &error));
    CHECK_EQ(graph.executor().config().video.cpu, 0);
    CHECK_EQ(graph.executor().config().source.cpu, 0);
    CHECK_EQ(graph.executor().config().source.priority, 10);

    CHECK(graph.start());
    std::vector<VideoData::SPtr> outputs;
    CHECK_EQ(pullUntil(graph, "out", outputs, 5), size_t(5));
    graph.stop();
}

TEST_CASE(graph_executor_profiles_external_push)
{
    for (const char* profile : {"inline", "pool"})
    {
        mediafilter_graph graph;
        std::string error;
        const std::string config = std::string(R"({
            "executor": { "profile": ")") + profile + R"(" },
            "nodes": [
                { "id": "vin", "type": "video.passthrough" },
                { "id": "vout", "type": "video.passthrough" }
            ],
            "edges": [ { "from": "vin", "to": "vout" } ]
        })";
        CHECK(graph.loadFromJson(config, &error));
        CHECK(graph.start());

        auto picture = std::make_shared<PictureRaw>();
        CHECK(picture->allocData(PICTURE_FORMAT(32, 16, PIXFMT_E_I420)));
        auto frame = std::make_shared<VideoData>(picture);
        CHECK_EQ(graph.pushVideo("vin", frame), int(MF_SUCCESS));

        VideoData::SPtr output;
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (!output && std::chrono::steady_clock::now() < deadline)
        {
            graph.pullVideo("vout", output);
            if (!output)
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
        CHECK(output != nullptr);
        graph.stop();
    }
}

TEST_CASE(graph_executor_invalid_profile_rejected)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(!graph.loadFromJson(asyncGraph(R"({"profile": "bogus"})"), &error));
    CHECK(!error.empty());
}

TEST_CASE(async_source_has_no_internal_producer)
{
    AsyncVideoSourceFilter source("async_no_thread", 32, 16, 200, 5, 4, 2);
    source.startNode();
    CHECK(source.captureRunning());

    // 节点内部没有采集线程：不调用 produce() 就不应产生任何帧
    std::this_thread::sleep_for(std::chrono::milliseconds(30));
    CHECK_EQ(source.publishedFrames(), uint64_t(0));

    CHECK_EQ(source.produce(), MF_SUCCESS);
    CHECK_EQ(source.publishedFrames(), uint64_t(1));
    source.stopNode();
    CHECK(!source.captureRunning());
}

TEST_CASE(graph_executor_restart_resets_source)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(kAsyncGraph, &error));

    for (int round = 0; round < 2; ++round)
    {
        CHECK(graph.start());
        CHECK_EQ(graph.executor().threadCount(), size_t(2));

        std::vector<VideoData::SPtr> outputs;
        CHECK_EQ(pullUntil(graph, "out", outputs, 5), size_t(5));

        graph.stop();
        CHECK_EQ(graph.executor().threadCount(), size_t(0));
        CHECK(!graph.isRunning());
    }
}

TEST_CASE(mediafilter_produce_respects_output_capacity)
{
    AsyncVideoSourceFilter source("async_backpressure", 32, 16, 200, 5, 4, 2, 1, 1);
    source.startNode();

    CHECK_EQ(source.produce(), MF_SUCCESS);
    // 输出软上限为 1：未 pull 前第二次 produce 必须返回 BUSY
    CHECK_EQ(source.produce(), MF_ERR_BUSY);

    VideoData::SPtr frame;
    CHECK(source.pull(frame));
    CHECK(frame != nullptr);
    CHECK_EQ(source.produce(), MF_SUCCESS);
    source.stopNode();
}
