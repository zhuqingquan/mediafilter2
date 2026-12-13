/*
 * @file    test_graph_config.cpp
 * @brief   Graph 的 JSON 建图与校验测试（不启动线程）。
 */
#include <cstdint>
#include <string>
#include <vector>

#include "test_harness.h"

#include "mediafilter2/mediafilter2.h"

using namespace zMedia;

namespace
{

const char* kAvGraph = R"({
    "name": "av_demo",
    "nodes": [
        { "id": "vin",  "type": "video.passthrough", "inputCapacity": 4, "outputCapacity": 4 },
        { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
        { "id": "vout", "type": "video.passthrough" },
        { "id": "ain",  "type": "audio.gain", "params": { "gain": 0.5 } },
        { "id": "aout", "type": "audio.passthrough" }
    ],
    "edges": [
        { "from": "vin",  "to": "flip" },
        { "from": "flip", "to": "vout" },
        { "from": "ain",  "to": "aout" }
    ]
})";

} // namespace

TEST_CASE(graph_build_from_json)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(graph.loadFromJson(kAvGraph, &error));
    CHECK(error.empty());
    CHECK(graph.isLoaded());
    CHECK_EQ(graph.name(), std::string("av_demo"));
    CHECK_EQ(graph.nodeCount(), size_t(5));
    CHECK_EQ(graph.edgeCount(), size_t(3));
    CHECK(!graph.isRunning());

    // 节点存在性 / 类型
    CHECK(graph.hasNode("vin"));
    CHECK(!graph.hasNode("nope"));
    CHECK(graph.nodeKind("flip") == MediaKind::Video);
    CHECK(graph.nodeKind("ain") == MediaKind::Audio);
    CHECK(graph.nodeKind("nope") == MediaKind::Unknown);

    // 端口：没有上游的节点是输入，没有下游的节点是输出
    const auto videoInputs = graph.inputPorts(MediaKind::Video);
    const auto videoOutputs = graph.outputPorts(MediaKind::Video);
    const auto audioInputs = graph.inputPorts(MediaKind::Audio);
    const auto audioOutputs = graph.outputPorts(MediaKind::Audio);

    CHECK_EQ(videoInputs.size(), size_t(1));
    CHECK_EQ(videoInputs[0], std::string("vin"));
    CHECK_EQ(videoOutputs.size(), size_t(1));
    CHECK_EQ(videoOutputs[0], std::string("vout"));
    CHECK_EQ(audioInputs.size(), size_t(1));
    CHECK_EQ(audioInputs[0], std::string("ain"));
    CHECK_EQ(audioOutputs.size(), size_t(1));
    CHECK_EQ(audioOutputs[0], std::string("aout"));

    // 节点对象按类型可取
    CHECK(graph.videoFilter("flip") != nullptr);
    CHECK(graph.videoFilter("ain") == nullptr);
    CHECK(graph.audioFilter("ain") != nullptr);
    CHECK(graph.audioFilter("flip") == nullptr);

    // 边
    const auto edges = graph.edges();
    CHECK_EQ(edges.size(), size_t(3));
    CHECK_EQ(edges[0].from, std::string("vin"));
    CHECK_EQ(edges[0].to, std::string("flip"));

    // 拓扑序：vin -> flip -> vout
    const std::string description = graph.describe();
    CHECK(description.find("vin -> flip -> vout") != std::string::npos);
    CHECK(description.find("[video]") != std::string::npos);
    CHECK(description.find("[audio]") != std::string::npos);
}

TEST_CASE(graph_rejects_invalid_config)
{
    mediafilter_graph graph;
    std::string error;
    CHECK(graph.loadFromJson(kAvGraph, &error));

    struct InvalidCase
    {
        const char* name;
        const char* json;
    };

    const InvalidCase cases[] = {
        {"根节点不是对象", "[1, 2, 3]"},
        {"缺少 nodes", R"({"edges": []})"},
        {"nodes 为空", R"({"nodes": []})"},
        {"节点缺少 id", R"({"nodes": [{"type": "video.passthrough"}]})"},
        {"节点 id 为空", R"({"nodes": [{"id": "", "type": "video.passthrough"}]})"},
        {"节点缺少 type", R"({"nodes": [{"id": "a"}]})"},
        {"未知节点类型", R"({"nodes": [{"id": "a", "type": "video.unknown"}]})"},
        {"params 不是对象", R"({"nodes": [{"id": "a", "type": "audio.gain", "params": 1}]})"},
        {"非法 axis", R"({"nodes": [{"id": "a", "type": "video.flip", "params": {"axis": "diagonal"}}]})"},
        {"负增益", R"({"nodes": [{"id": "a", "type": "audio.gain", "params": {"gain": -1}}]})"},
        {"容量为 0", R"({"nodes": [{"id": "a", "type": "video.passthrough", "inputCapacity": 0}]})"},
        {"边缺少节点", R"({"nodes": [{"id": "a", "type": "video.passthrough"}],
                            "edges": [{"from": "a", "to": "b"}]})"},
        {"边连接不同类型", R"({"nodes": [{"id": "a", "type": "video.passthrough"},
                                          {"id": "b", "type": "audio.passthrough"}],
                                "edges": [{"from": "a", "to": "b"}]})"},
        {"自环", R"({"nodes": [{"id": "a", "type": "video.passthrough"}],
                     "edges": [{"from": "a", "to": "a"}]})"},
    };

    for (const auto& testCase : cases)
    {
        error.clear();
        CHECK(!graph.loadFromJson(testCase.json, &error));
        CHECK(!error.empty());

        // 加载失败不应破坏已有图
        CHECK_EQ(graph.nodeCount(), size_t(5));
        CHECK_EQ(graph.edgeCount(), size_t(3));
    }
}

TEST_CASE(graph_rejects_cycle)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" },
            { "id": "c", "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "a", "to": "b" },
            { "from": "b", "to": "c" },
            { "from": "c", "to": "a" }
        ]
    })";

    CHECK(!graph.loadFromJson(config, &error));
    CHECK(error.find("环") != std::string::npos);
    CHECK(!graph.isLoaded());
    CHECK_EQ(graph.nodeCount(), size_t(0));
}

TEST_CASE(graph_duplicate_node_id)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "a", "type": "video.flip" }
        ]
    })";

    CHECK(!graph.loadFromJson(config, &error));
    CHECK(error.find("重复") != std::string::npos);
}

TEST_CASE(graph_duplicate_edge_is_deduplicated)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [
            { "id": "a", "type": "video.passthrough" },
            { "id": "b", "type": "video.passthrough" }
        ],
        "edges": [
            { "from": "a", "to": "b" },
            { "from": "a", "to": "b" }
        ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK_EQ(graph.edgeCount(), size_t(1));
}

TEST_CASE(graph_isolated_node_is_both_port)
{
    mediafilter_graph graph;
    std::string error;

    const char* config = R"({
        "nodes": [ { "id": "only", "type": "video.passthrough" } ]
    })";

    CHECK(graph.loadFromJson(config, &error));
    CHECK_EQ(graph.nodeCount(), size_t(1));
    CHECK_EQ(graph.edgeCount(), size_t(0));
    CHECK_EQ(graph.inputPorts(MediaKind::Video).size(), size_t(1));
    CHECK_EQ(graph.outputPorts(MediaKind::Video).size(), size_t(1));
}

TEST_CASE(graph_malformed_json)
{
    mediafilter_graph graph;
    std::string error;

    CHECK(!graph.loadFromJson("{ \"nodes\": [ }", &error));
    CHECK(error.find("JSON") != std::string::npos);
    CHECK(!graph.isLoaded());
}
