/*
 * @file    mediafilter_graph.h
 * @brief   运行时音视频处理图。
 *
 * 设计
 * ---------------------------------------------------------------------------
 * - 图在运行时由 JSON 描述创建（loadFromJson / loadFromFile），节点类型由
 *   FilterRegistry 动态创建对应的 mediafilter 对象；
 * - Graph 内部以邻接表保存一个有向无环图（DAG）：节点 = mediafilter 对象，
 *   边 = 数据流向；
 * - Graph 把线程所有权交给 Executor：媒体驱动线程、采集源 worker 都由
 *   graph_executor 创建/回收；Graph 只提供驱动循环和源任务，不再直接持有
 *   std::thread；
 * - 源节点（isSource() == true，如屏幕采集/麦克风采集）没有上游，由 Executor
 *   驱动 produce()（内联驱动线程或独立 source worker），因此不需要外部 push
 *   也能驱动整条链路；
 * - 外部只与 Graph 的「输入端口」「输出端口」交互：
 *       pushVideo()/pushAudio()  送入帧
 *       pullVideo()/pullAudio()  取走处理结果
 *   输入端口 = 没有上游的节点，输出端口 = 没有下游的节点；
 * - 节点没有多线程问题：每条驱动线程串行驱动同类节点，节点内部队列自带锁，
 *   因此外部 push/pull 与驱动线程可以并发。
 *
 * JSON 结构
 * ---------------------------------------------------------------------------
 * {
 *   "name": "demo",
 *   "nodes": [
 *     { "id": "vin",  "type": "video.passthrough",
 *       "inputCapacity": 8, "outputCapacity": 8 },
 *     { "id": "flip", "type": "video.flip", "params": { "axis": "horizontal" } },
 *     { "id": "vout", "type": "video.passthrough" },
 *     { "id": "ain",  "type": "audio.gain", "params": { "gain": 0.5 } },
 *     { "id": "aout", "type": "audio.passthrough" }
 *   ],
 *   "edges": [
 *     { "from": "vin",  "to": "flip" },
 *     { "from": "flip", "to": "vout" },
 *     { "from": "ain",  "to": "aout" }
 *   ]
 * }
 *
 * 边语义：一个节点有多条输出边时，帧会广播到所有下游，每条分支拿到独立的
 * 深拷贝；多条输入边进入同一节点时，帧按到达顺序进入该节点的输入队列。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_MEDIAFILTER_GRAPH_H_
#define MEDIAFILTER2_GRAPH_MEDIAFILTER_GRAPH_H_

#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "mediafilter2/filter/mediafilter.h"
#include "mediafilter2/frame/audio_data.h"
#include "mediafilter2/frame/video_data.h"
#include "mediafilter2/graph/clock.h"
#include "mediafilter2/graph/executor.h"
#include "mediafilter2/graph/json.h"
#include "mediafilter2/graph/runtime_policy.h"
#include "mediafilter2/lockfree/latest_slot.h"
#include "mediafilter2/lockfree/spsc_ring.h"
#include "mediafilter2/graph/media_kind.h"

namespace zMedia
{

class mediafilter_graph
{
public:
    using VideoFilter = mediafilter<VideoData>;
    using AudioFilter = mediafilter<AudioData>;
    using VideoPtr    = VideoData::SPtr;
    using AudioPtr    = AudioData::SPtr;

    /// 一条边
    struct Edge
    {
        std::string from;
        std::string to;
    };

    /// 边级统计快照
    struct EdgeStatistics
    {
        std::string from;
        std::string to;
        MediaKind kind = MediaKind::Unknown;
        QueuePolicy policy = QueuePolicy::Block;
        size_t capacity = 0;
        uint64_t pushed = 0;
        uint64_t popped = 0;
        uint64_t dropped = 0;
        uint64_t backpressure = 0;
        uint64_t latencySumUs = 0;
        uint64_t latencyMaxUs = 0;
        double latencyP50Us = 0.0;
        double latencyP99Us = 0.0;
    };

    /// 节点运行统计快照
    struct NodeStatistics
    {
        std::string id;
        std::string type;
        MediaKind   kind = MediaKind::Unknown;
        uint64_t inputFrames     = 0;
        uint64_t rejectedFrames  = 0;
        uint64_t processedFrames = 0;
        uint64_t outputFrames    = 0;
        uint64_t failedFrames    = 0;
        uint64_t droppedFrames   = 0;
        uint64_t produceCalls    = 0;  ///< 源节点 produce() 调用次数
    };

    mediafilter_graph() = default;
    ~mediafilter_graph();

    mediafilter_graph(const mediafilter_graph&) = delete;
    mediafilter_graph& operator=(const mediafilter_graph&) = delete;

    // ======================= 构建 =======================

    /// 从 JSON 文本构建图；失败时图保持不变
    bool loadFromJson(const std::string& text, std::string* error = nullptr);

    /// 从 JSON 文件构建图
    bool loadFromFile(const std::string& path, std::string* error = nullptr);

    bool isLoaded() const { return m_loaded; }
    void clear();

    // ======================= 生命周期 =======================

    /// 启动 Executor（媒体驱动线程 + 需要独立 worker 的源）
    bool start();

    /// 停止并 join Executor 的所有线程；可重复调用
    void stop();

    bool isRunning() const { return m_running.load(std::memory_order_acquire); }

    /// 业务运行时策略（吞吐/实时/倍速、队列、batch、时钟）
    const RuntimePolicy& runtime() const { return m_runtime; }
    PipelineState state() const;
    bool isEos() const { return state() == PipelineState::Eos; }

    /// 等待 EOS/停止；超时返回 false
    bool waitForEos(int timeoutMs);

    /// Executor：线程所有权/统计/后续 profile 的统一入口
    graph_executor& executor() { return m_executor; }
    const graph_executor& executor() const { return m_executor; }

    // ======================= 图结构 =======================

    const std::string& name() const { return m_name; }
    size_t nodeCount() const { return m_nodes.size(); }
    size_t edgeCount() const;

    std::vector<std::string> nodeIds() const;
    std::vector<Edge> edges() const;

    /// 输入端口：没有上游的同类节点
    std::vector<std::string> inputPorts(MediaKind kind) const;

    /// 输出端口：没有下游的同类节点
    std::vector<std::string> outputPorts(MediaKind kind) const;

    /// 是否存在源节点（自产帧的节点）
    bool hasSources(MediaKind kind) const;

    bool hasNode(const std::string& nodeId) const;
    MediaKind nodeKind(const std::string& nodeId) const;

    /// 按 id 取节点对象（类型不匹配返回 nullptr），用于高级用法/调试
    std::shared_ptr<VideoFilter> videoFilter(const std::string& nodeId) const;
    std::shared_ptr<AudioFilter> audioFilter(const std::string& nodeId) const;

    /// 多行文本描述：节点、边、拓扑序
    std::string describe() const;

    // ======================= 数据接口 =======================

    int pushVideo(const std::string& nodeId, const VideoPtr& frame);
    int pushAudio(const std::string& nodeId, const AudioPtr& frame);

    bool pullVideo(const std::string& nodeId, VideoPtr& out);
    bool pullAudio(const std::string& nodeId, AudioPtr& out);

    size_t pullVideo(const std::string& nodeId, std::vector<VideoPtr>& out,
                     size_t maxCount = static_cast<size_t>(-1));
    size_t pullAudio(const std::string& nodeId, std::vector<AudioPtr>& out,
                     size_t maxCount = static_cast<size_t>(-1));

    // ======================= 状态 =======================

    std::vector<NodeStatistics> statistics() const;
    std::vector<EdgeStatistics> edgeStatistics() const;
    void resetStatistics();

    /// 所有节点都没有积压且没有在处理
    bool idle() const;

    /// 图内所有节点输入+输出队列中的帧数之和
    size_t backlog() const;

private:
    struct VideoItem
    {
        VideoPtr frame;
        int64_t enqueueUs = 0;
    };

    struct AudioItem
    {
        AudioPtr frame;
        int64_t enqueueUs = 0;
    };

    /// Graph-owned 边/外部端口的统一队列：FIFO SPSC 或 LatestSlot。
    template <typename Item>
    struct GraphEdgeQueue
    {
        std::unique_ptr<spsc_ring<Item>> ring;
        std::unique_ptr<latest_slot<Item>> latest;

        void init(QueuePolicy policy, size_t capacity)
        {
            if (policy == QueuePolicy::DropOldest)
                latest.reset(new latest_slot<Item>());
            else
                ring.reset(new spsc_ring<Item>(capacity));
        }

        bool hasSpace(size_t capacity) const
        {
            return !ring || ring->size() < capacity;
        }

        size_t size() const { return ring ? ring->size() : 0; }
        bool hasNew() const { return latest && latest->hasNew(); }
        size_t count() const { return size() + (hasNew() ? 1 : 0); }

        bool push(Item item, bool& dropped)
        {
            if (latest)
            {
                dropped = latest->publish(std::move(item));
                return true;
            }
            if (ring)
            {
                const bool ok = ring->try_push(std::move(item));
                dropped = !ok;
                return ok;
            }
            dropped = true;
            return false;
        }

        bool pop(Item& item)
        {
            if (latest)
                return latest->take(item);
            return ring && ring->try_pop(item);
        }
    };

    struct EdgeCounters;

    struct Node
    {
        std::string id;
        std::string type;
        MediaKind   kind = MediaKind::Unknown;
        bool        source = false;   ///< 是否为自产帧的源节点
        bool        dedicatedWorker = false; ///< 由 Executor 独立 worker 驱动
        size_t      batchSize = 8;           ///< 每次 process 的最大帧数
        int64_t     nextSourceUs = 0;        ///< 媒体时钟下的源 deadline

        std::shared_ptr<VideoFilter> video;
        std::shared_ptr<AudioFilter> audio;

        size_t inputCapacity  = 8;
        size_t outputCapacity = 8;

        bool hasQueuePolicy = false;
        QueuePolicy queuePolicy = QueuePolicy::Block;
        bool hasQueueCapacity = false;
        size_t queueCapacity = 0;

        std::vector<size_t> upstream;
        std::vector<size_t> downstream;
        size_t inDegree = 0;              ///< 上游边数；SPSC 只用于 <=1

        // Graph-owned EdgeQueue 路径
        std::vector<size_t> inEdges;
        std::vector<size_t> outEdges;
        size_t inputCursor = 0;
        GraphEdgeQueue<VideoItem> externalInput;
        GraphEdgeQueue<VideoItem> externalOutput;
        GraphEdgeQueue<AudioItem> externalInputAudio;
        GraphEdgeQueue<AudioItem> externalOutputAudio;
        std::shared_ptr<EdgeCounters> externalInputStats;
        std::shared_ptr<EdgeCounters> externalOutputStats;
        std::vector<VideoPtr> edgeScratch;  ///< Graph-owned 路径复用输出缓冲
        std::vector<AudioPtr> edgeScratchAudio;
    };

    struct EdgeCounters
    {
        static constexpr size_t kLatencyBuckets = 64;

        EdgeCounters()
        {
            for (auto& bucket : latencyBuckets)
                bucket.store(0, std::memory_order_relaxed);
        }

        std::atomic<uint64_t> pushed{0};
        std::atomic<uint64_t> popped{0};
        std::atomic<uint64_t> dropped{0};
        std::atomic<uint64_t> backpressure{0};
        std::atomic<uint64_t> latencySumUs{0};
        std::atomic<uint64_t> latencyMaxUs{0};
        std::array<std::atomic<uint64_t>, kLatencyBuckets> latencyBuckets;
    };

    struct RuntimeEdge
    {
        size_t from = 0;
        size_t to = 0;
        size_t capacity = 1;
        QueuePolicy policy = QueuePolicy::Block;
        std::shared_ptr<EdgeCounters> stats;
        GraphEdgeQueue<VideoItem> video;
        GraphEdgeQueue<AudioItem> audio;
    };

    static constexpr int    kSourcePollIntervalMs = 5;  ///< 有源节点时的轮询间隔

    bool build(const json::JsonValue& root, std::string* error);

    static int64_t edgeNowUs();
    static void recordEdgePop(EdgeCounters& counters, int64_t enqueueUs);

    void driverLoop(MediaKind kind);
    void edgeDriverLoop(MediaKind kind);
    bool edgeInlinePump();
    bool edgeOutputsHaveSpace(const Node& node) const;
    int produceEdgeSource(size_t index);
    bool edgePopInput(Node& node, VideoPtr& out);
    void edgePushOutput(Node& node, std::vector<VideoPtr>& frames);
    bool edgePopInputAudio(Node& node, AudioPtr& out);
    void edgePushOutputAudio(Node& node, std::vector<AudioPtr>& frames);
    size_t processNode(size_t index);
    bool transferNode(size_t index);

    bool stageReady(size_t index) const;
    bool stageStep(size_t index);
    bool inlinePump();
    bool sourceDue(size_t index) const;
    int produceSource(size_t index);
    void markSourceProduced(size_t index, int64_t produceStartUs);
    bool kindEnded(MediaKind kind) const;
    void updateEos();

    size_t inputCount(const Node& node) const;
    size_t outputCount(const Node& node) const;

    const Node* findNode(const std::string& nodeId) const;
    Node* findNode(const std::string& nodeId);

    void notify(MediaKind kind);

private:
    std::string m_name;
    bool        m_loaded = false;

    std::vector<Node> m_nodes;
    std::map<std::string, size_t> m_nodeIndex;
    std::vector<size_t> m_videoOrder;
    std::vector<size_t> m_audioOrder;
    std::vector<RuntimeEdge> m_edges;
    bool m_graphOwner = false;
    bool m_hasVideoSource = false;
    bool m_hasAudioSource = false;

    std::atomic<bool> m_running{false};
    std::atomic<bool> m_stop{false};

    RuntimePolicy m_runtime;
    media_clock m_clock;
    PipelineState m_state = PipelineState::Stopped;
    bool m_videoEnded = false;
    bool m_audioEnded = false;

    mutable std::mutex m_stateMutex;
    std::condition_variable m_stateCv;

    graph_executor m_executor;

    std::mutex m_lifecycleMutex;   ///< load/start/stop/clear 串行化
    std::mutex m_mutex;            ///< 保护 m_dirty + 条件变量
    std::condition_variable m_cv;
    bool m_dirty[2] = {false, false};
};

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_MEDIAFILTER_GRAPH_H_
