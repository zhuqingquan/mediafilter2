/*
 * @file    mediafilter_graph.cpp
 * @brief   运行时 Graph 的实现：JSON 建图、拓扑排序、Executor 驱动、数据搬运。
 */
#include "mediafilter2/graph/mediafilter_graph.h"

#include <algorithm>
#include <chrono>
#include <deque>
#include <sstream>
#include <utility>

#include "mediafilter2/frame/frame_clone.h"
#include "mediafilter2/graph/filter_registry.h"

namespace zMedia
{
namespace
{

bool readCapacity(const json::JsonValue& nodeValue, const char* key,
                  const std::string& nodeId, size_t& out, std::string* error)
{
    out = 8;
    const json::JsonValue* value = nodeValue.find(key);
    if (value == nullptr)
        return true;

    if (!value->isInt() || value->asInt() <= 0)
    {
        if (error != nullptr)
            *error = "节点 " + nodeId + " 的 " + key + " 必须是正整数";
        return false;
    }

    out = static_cast<size_t>(value->asInt());
    return true;
}

} // namespace

mediafilter_graph::~mediafilter_graph()
{
    stop();
}

// ============================================================================
// 构建
// ============================================================================

bool mediafilter_graph::loadFromJson(const std::string& text, std::string* error)
{
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);

    if (m_running.load(std::memory_order_acquire))
    {
        if (error != nullptr)
            *error = "Graph 正在运行，不能重新加载配置";
        return false;
    }

    json::JsonValue root;
    std::string parseError;
    if (!json::parse(text, root, &parseError))
    {
        if (error != nullptr)
            *error = parseError;
        return false;
    }

    return build(root, error);
}

bool mediafilter_graph::loadFromFile(const std::string& path, std::string* error)
{
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);

    if (m_running.load(std::memory_order_acquire))
    {
        if (error != nullptr)
            *error = "Graph 正在运行，不能重新加载配置";
        return false;
    }

    json::JsonValue root;
    std::string parseError;
    if (!json::parseFile(path, root, &parseError))
    {
        if (error != nullptr)
            *error = parseError;
        return false;
    }

    return build(root, error);
}

bool mediafilter_graph::build(const json::JsonValue& root, std::string* error)
{
    auto fail = [error](const std::string& message) {
        if (error != nullptr)
            *error = message;
        return false;
    };

    if (!root.isObject())
        return fail("Graph 配置的根节点必须是 JSON 对象");

    std::string graphName;
    if (const json::JsonValue* nameValue = root.find("name"))
    {
        if (!nameValue->isString())
            return fail("name 必须是字符串");
        graphName = nameValue->asString();
    }

    const json::JsonValue* nodesValue = root.find("nodes");
    if (nodesValue == nullptr || !nodesValue->isArray() || nodesValue->asArray().empty())
        return fail("nodes 必须是非空数组");

    std::vector<Node> nodes;
    std::map<std::string, size_t> nodeIndex;
    nodes.reserve(nodesValue->size());

    for (const json::JsonValue& nodeValue : nodesValue->asArray())
    {
        if (!nodeValue.isObject())
            return fail("nodes 中的每一项必须是对象");

        const json::JsonValue* idValue = nodeValue.find("id");
        if (idValue == nullptr || !idValue->isString() || idValue->asString().empty())
            return fail("node 缺少非空字符串字段 id");

        const std::string id = idValue->asString();
        if (nodeIndex.find(id) != nodeIndex.end())
            return fail("节点 id 重复: " + id);

        const json::JsonValue* typeValue = nodeValue.find("type");
        if (typeValue == nullptr || !typeValue->isString() || typeValue->asString().empty())
            return fail("节点 " + id + " 缺少非空字符串字段 type");

        const std::string type = typeValue->asString();

        const json::JsonValue* paramsValue = nodeValue.find("params");
        if (paramsValue != nullptr && !paramsValue->isObject())
            return fail("节点 " + id + " 的 params 必须是对象");

        size_t inputCapacity = 8;
        size_t outputCapacity = 8;
        if (!readCapacity(nodeValue, "inputCapacity", id, inputCapacity, error))
            return false;
        if (!readCapacity(nodeValue, "outputCapacity", id, outputCapacity, error))
            return false;

        bool hasQueueBackend = false;
        QueueBackend nodeQueueBackend = QueueBackend::Mutex;
        bool hasQueuePolicy = false;
        QueuePolicy nodeQueuePolicy = QueuePolicy::Block;
        bool hasQueueCapacity = false;
        size_t nodeQueueCapacity = 0;

        if (const json::JsonValue* queueValue = nodeValue.find("queue"))
        {
            if (!queueValue->isObject())
                return fail("节点 " + id + " 的 queue 必须是对象");

            if (const json::JsonValue* backendValue = queueValue->find("backend"))
            {
                if (!backendValue->isString())
                    return fail("节点 " + id + " 的 queue.backend 必须是字符串");
                const std::string backend = backendValue->asString();
                if (backend == "mutex")
                    nodeQueueBackend = QueueBackend::Mutex;
                else if (backend == "spsc")
                    nodeQueueBackend = QueueBackend::Spsc;
                else if (backend == "latest")
                    nodeQueueBackend = QueueBackend::Latest;
                else if (backend == "mpmc")
                    nodeQueueBackend = QueueBackend::Mpmc;
                else
                    return fail("节点 " + id + " 的 queue.backend 必须是 mutex/spsc/latest/mpmc");
                hasQueueBackend = true;
            }

            if (const json::JsonValue* policyValue = queueValue->find("policy"))
            {
                if (!policyValue->isString())
                    return fail("节点 " + id + " 的 queue.policy 必须是字符串");
                const std::string policy = policyValue->asString();
                if (policy == "block")
                    nodeQueuePolicy = QueuePolicy::Block;
                else if (policy == "drop-oldest")
                    nodeQueuePolicy = QueuePolicy::DropOldest;
                else if (policy == "drop-newest")
                    nodeQueuePolicy = QueuePolicy::DropNewest;
                else
                    return fail("节点 " + id + " 的 queue.policy 必须是 block/drop-oldest/drop-newest");
                hasQueuePolicy = true;
            }

            if (const json::JsonValue* capacityValue = queueValue->find("capacity"))
            {
                if (!capacityValue->isInt() || capacityValue->asInt() <= 0)
                    return fail("节点 " + id + " 的 queue.capacity 必须是正整数");
                nodeQueueCapacity = static_cast<size_t>(capacityValue->asInt());
                hasQueueCapacity = true;
            }
        }

        FilterCreateRequest request;
        request.id = id;
        request.params = paramsValue;
        request.inputCapacity = inputCapacity;
        request.outputCapacity = outputCapacity;

        FilterInstance instance;
        std::string createError;
        if (!FilterRegistry::instance().create(type, request, instance, &createError))
            return fail(createError.empty() ? ("节点 " + id + " 创建失败") : createError);

        Node node;
        node.id = id;
        node.type = type;
        node.kind = instance.kind;
        node.video = std::move(instance.video);
        node.audio = std::move(instance.audio);
        node.inputCapacity = inputCapacity;
        node.outputCapacity = outputCapacity;
        node.hasQueueBackend = hasQueueBackend;
        node.queueBackend = nodeQueueBackend;
        node.hasQueuePolicy = hasQueuePolicy;
        node.queuePolicy = nodeQueuePolicy;
        node.hasQueueCapacity = hasQueueCapacity;
        node.queueCapacity = nodeQueueCapacity;
        node.source = node.video ? node.video->isSource() : node.audio->isSource();
        node.dedicatedWorker =
            node.source && (node.video ? node.video->needsDedicatedWorker()
                                       : node.audio->needsDedicatedWorker());

        nodeIndex.emplace(id, nodes.size());
        nodes.push_back(std::move(node));
    }

    // ---- 边 ----
    if (const json::JsonValue* edgesValue = root.find("edges"))
    {
        if (!edgesValue->isArray())
            return fail("edges 必须是数组");

        for (const json::JsonValue& edgeValue : edgesValue->asArray())
        {
            if (!edgeValue.isObject())
                return fail("edges 中的每一项必须是对象");

            const json::JsonValue* fromValue = edgeValue.find("from");
            const json::JsonValue* toValue = edgeValue.find("to");
            if (fromValue == nullptr || !fromValue->isString() || fromValue->asString().empty())
                return fail("edge 缺少非空字符串字段 from");
            if (toValue == nullptr || !toValue->isString() || toValue->asString().empty())
                return fail("edge 缺少非空字符串字段 to");

            const std::string from = fromValue->asString();
            const std::string to = toValue->asString();

            auto fromIter = nodeIndex.find(from);
            if (fromIter == nodeIndex.end())
                return fail("edge 的 from 节点不存在: " + from);

            auto toIter = nodeIndex.find(to);
            if (toIter == nodeIndex.end())
                return fail("edge 的 to 节点不存在: " + to);

            Node& fromNode = nodes[fromIter->second];
            Node& toNode = nodes[toIter->second];

            if (fromNode.kind != toNode.kind)
                return fail("edge " + from + " -> " + to + " 连接了不同类型的节点（video/audio 不能混接）");

            if (toNode.source)
                return fail("edge " + from + " -> " + to + " 指向了源节点，源节点不能有上游");

            const size_t fromIndex = fromIter->second;
            const size_t toIndex = toIter->second;

            // 重复边只保留一条
            if (std::find(fromNode.downstream.begin(), fromNode.downstream.end(), toIndex)
                != fromNode.downstream.end())
            {
                continue;
            }

            fromNode.downstream.push_back(toIndex);
            ++nodes[toIndex].inDegree;
            toNode.upstream.push_back(fromIndex);
        }
    }

    // ---- 拓扑排序 + 环检测 ----
    const size_t nodeCount = nodes.size();
    std::vector<int> indegree(nodeCount, 0);
    for (const Node& node : nodes)
    {
        for (size_t down : node.downstream)
            ++indegree[down];
    }

    std::deque<size_t> ready;
    for (size_t i = 0; i < nodeCount; ++i)
    {
        if (indegree[i] == 0)
            ready.push_back(i);
    }

    std::vector<size_t> order;
    order.reserve(nodeCount);
    while (!ready.empty())
    {
        const size_t index = ready.front();
        ready.pop_front();
        order.push_back(index);

        for (size_t down : nodes[index].downstream)
        {
            if (--indegree[down] == 0)
                ready.push_back(down);
        }
    }

    if (order.size() != nodeCount)
    {
        for (size_t i = 0; i < nodeCount; ++i)
        {
            if (indegree[i] > 0)
                return fail("图中存在环（涉及节点 " + nodes[i].id + "），Graph 只支持有向无环图");
        }
        return fail("图中存在环，Graph 只支持有向无环图");
    }

    std::vector<size_t> videoOrder;
    std::vector<size_t> audioOrder;
    bool hasVideoSource = false;
    bool hasAudioSource = false;
    for (size_t index : order)
    {
        if (nodes[index].kind == MediaKind::Video)
            videoOrder.push_back(index);
        else if (nodes[index].kind == MediaKind::Audio)
            audioOrder.push_back(index);

        if (nodes[index].source)
        {
            if (nodes[index].kind == MediaKind::Video)
                hasVideoSource = true;
            else if (nodes[index].kind == MediaKind::Audio)
                hasAudioSource = true;
        }
    }

    graph_executor::Config executorConfig;
    if (const json::JsonValue* executorValue = root.find("executor"))
    {
        if (!executorValue->isObject())
            return fail("executor 必须是对象");

        if (const json::JsonValue* profileValue = executorValue->find("profile"))
        {
            if (!profileValue->isString())
                return fail("executor.profile 必须是字符串");
            const std::string profile = profileValue->asString();
            if (profile == "serial")
                executorConfig.profile = graph_executor::Profile::Serial;
            else if (profile == "inline")
                executorConfig.profile = graph_executor::Profile::Inline;
            else if (profile == "pool")
                executorConfig.profile = graph_executor::Profile::Pool;
            else if (profile == "per-stage" || profile == "per_stage")
                executorConfig.profile = graph_executor::Profile::PerStage;
            else
                return fail("executor.profile 必须是 serial/inline/pool/per-stage");
        }

        auto readInt = [&](const char* key, int& value) -> bool {
            const json::JsonValue* item = executorValue->find(key);
            if (item == nullptr)
                return true;
            if (!item->isInt())
            {
                fail(std::string("executor.") + key + " 必须是整数");
                return false;
            }
            value = static_cast<int>(item->asInt());
            return true;
        };

        int threads = 0;
        int videoCpu = -1;
        int audioCpu = -1;
        int sourceCpu = -1;
        int poolCpuStart = -1;
        int priority = 50;
        int videoPriority = -1;
        int audioPriority = -1;
        int sourcePriority = -1;
        int poolPriority = -1;
        if (!readInt("threads", threads)
            || !readInt("videoCpu", videoCpu)
            || !readInt("audioCpu", audioCpu)
            || !readInt("sourceCpu", sourceCpu)
            || !readInt("poolCpuStart", poolCpuStart)
            || !readInt("priority", priority)
            || !readInt("videoPriority", videoPriority)
            || !readInt("audioPriority", audioPriority)
            || !readInt("sourcePriority", sourcePriority)
            || !readInt("poolPriority", poolPriority))
        {
            return false;
        }
        if (threads < 0 || videoCpu < -1 || audioCpu < -1 || sourceCpu < -1
            || poolCpuStart < -1 || videoPriority < -1 || audioPriority < -1
            || sourcePriority < -1 || poolPriority < -1)
        {
            return fail("executor 的 threads/cpu/priority 参数非法");
        }
        if (priority < 0 || priority > 99)
            return fail("executor.priority 必须在 0..99");

        executorConfig.poolThreads = static_cast<size_t>(threads);
        executorConfig.video.cpu = videoCpu;
        executorConfig.audio.cpu = audioCpu;
        executorConfig.source.cpu = sourceCpu;
        executorConfig.pool.cpu = poolCpuStart;
        executorConfig.video.priority = priority;
        executorConfig.audio.priority = priority;
        executorConfig.source.priority = priority;
        executorConfig.pool.priority = priority;
        if (videoPriority >= 0) executorConfig.video.priority = videoPriority;
        if (audioPriority >= 0) executorConfig.audio.priority = audioPriority;
        if (sourcePriority >= 0) executorConfig.source.priority = sourcePriority;
        if (poolPriority >= 0) executorConfig.pool.priority = poolPriority;

        auto readBool = [&](const char* key, bool& value) -> bool {
            const json::JsonValue* item = executorValue->find(key);
            if (item == nullptr)
                return true;
            if (!item->isBool())
            {
                fail(std::string("executor.") + key + " 必须是布尔值");
                return false;
            }
            value = item->asBool();
            return true;
        };

        bool realtime = false;
        bool videoRealtime = false;
        bool audioRealtime = false;
        bool sourceRealtime = false;
        bool poolRealtime = false;
        if (!readBool("realtime", realtime) || !readBool("videoRealtime", videoRealtime)
            || !readBool("audioRealtime", audioRealtime)
            || !readBool("sourceRealtime", sourceRealtime)
            || !readBool("poolRealtime", poolRealtime))
        {
            return false;
        }
        executorConfig.video.realtime = realtime || videoRealtime;
        executorConfig.audio.realtime = realtime || audioRealtime;
        executorConfig.source.realtime = realtime || sourceRealtime;
        executorConfig.pool.realtime = realtime || poolRealtime;
        if (executorConfig.video.priority <= 0) executorConfig.video.priority = 50;
        if (executorConfig.audio.priority <= 0) executorConfig.audio.priority = 50;
        if (executorConfig.source.priority <= 0) executorConfig.source.priority = 50;
        if (executorConfig.pool.priority <= 0) executorConfig.pool.priority = 50;
    }

    RuntimePolicy runtime;
    if (const json::JsonValue* runtimeValue = root.find("runtime"))
    {
        if (!runtimeValue->isObject())
            return fail("runtime 必须是对象");

        if (const json::JsonValue* modeValue = runtimeValue->find("mode"))
        {
            if (!modeValue->isString())
                return fail("runtime.mode 必须是字符串");
            const std::string mode = modeValue->asString();
            if (mode == "throughput")
                runtime.mode = PipelineMode::Throughput;
            else if (mode == "realtime")
                runtime.mode = PipelineMode::Realtime;
            else if (mode == "playback")
                runtime.mode = PipelineMode::Playback;
            else
                return fail("runtime.mode 必须是 throughput/realtime/playback");
        }

        if (const json::JsonValue* clockValue = runtimeValue->find("clock"))
        {
            if (!clockValue->isString())
                return fail("runtime.clock 必须是字符串");
            const std::string clock = clockValue->asString();
            if (clock == "realtime")
                runtime.clock = PipelineClockKind::Realtime;
            else if (clock == "media")
                runtime.clock = PipelineClockKind::Media;
            else
                return fail("runtime.clock 必须是 realtime/media");
        }

        if (const json::JsonValue* rateValue = runtimeValue->find("rate"))
        {
            if (!rateValue->isNumber())
                return fail("runtime.rate 必须是数字");
            runtime.rate = rateValue->asDouble();
        }

        auto readInt = [&](const char* key, int64_t& value) -> bool {
            const json::JsonValue* item = runtimeValue->find(key);
            if (item == nullptr)
                return true;
            if (!item->isInt())
            {
                fail(std::string("runtime.") + key + " 必须是整数");
                return false;
            }
            value = item->asInt();
            return true;
        };

        int64_t latency = 0;
        int64_t batch = 8;
        if (!readInt("latencyBudgetMs", latency) || !readInt("batch", batch))
            return false;
        if (latency < 0 || batch < 1 || batch > 1024)
            return fail("runtime.latencyBudgetMs/batch 非法");

        runtime.latencyBudgetMs = latency;
        runtime.defaultBatch = static_cast<size_t>(batch);

        if (const json::JsonValue* queueValue = runtimeValue->find("queue"))
        {
            if (!queueValue->isObject())
                return fail("runtime.queue 必须是对象");

            if (const json::JsonValue* capacityValue = queueValue->find("capacity"))
            {
                if (!capacityValue->isInt() || capacityValue->asInt() < 0)
                    return fail("runtime.queue.capacity 必须是非负整数");
                runtime.queueCapacity = static_cast<size_t>(capacityValue->asInt());
            }

            if (const json::JsonValue* policyValue = queueValue->find("policy"))
            {
                if (!policyValue->isString())
                    return fail("runtime.queue.policy 必须是字符串");
                const std::string policy = policyValue->asString();
                if (policy == "block")
                    runtime.queuePolicy = QueuePolicy::Block;
                else if (policy == "drop-oldest")
                    runtime.queuePolicy = QueuePolicy::DropOldest;
                else if (policy == "drop-newest")
                    runtime.queuePolicy = QueuePolicy::DropNewest;
                else
                    return fail("runtime.queue.policy 必须是 block/drop-oldest/drop-newest");
            }

            if (const json::JsonValue* backendValue = queueValue->find("backend"))
            {
                if (!backendValue->isString())
                    return fail("runtime.queue.backend 必须是字符串");
                const std::string backend = backendValue->asString();
                if (backend == "auto")
                    runtime.queueBackend = QueueBackend::Auto;
                else if (backend == "mutex")
                    runtime.queueBackend = QueueBackend::Mutex;
                else if (backend == "spsc")
                    runtime.queueBackend = QueueBackend::Spsc;
                else if (backend == "latest")
                    runtime.queueBackend = QueueBackend::Latest;
                else if (backend == "mpmc")
                    runtime.queueBackend = QueueBackend::Mpmc;
                else
                    return fail("runtime.queue.backend 必须是 mutex/spsc/latest/mpmc");
            }

            if (const json::JsonValue* ownerValue = queueValue->find("owner"))
            {
                if (!ownerValue->isString())
                    return fail("runtime.queue.owner 必须是字符串");
                const std::string owner = ownerValue->asString();
                if (owner == "node")
                    runtime.queueOwner = QueueOwner::Node;
                else if (owner == "graph")
                    runtime.queueOwner = QueueOwner::Graph;
                else
                    return fail("runtime.queue.owner 必须是 node/graph");
            }

            if (const json::JsonValue* shareValue = queueValue->find("shareFanout"))
            {
                if (!shareValue->isBool())
                    return fail("runtime.queue.shareFanout 必须是布尔值");
                runtime.shareFanout = shareValue->asBool();
            }

            if (const json::JsonValue* edgeStatsValue = queueValue->find("edgeStats"))
            {
                if (!edgeStatsValue->isBool())
                    return fail("runtime.queue.edgeStats 必须是布尔值");
                runtime.edgeStats = edgeStatsValue->asBool();
            }
        }
    }

    std::string runtimeError;
    if (!runtime.valid(&runtimeError))
        return fail(runtimeError);

    if ((runtime.queueBackend == QueueBackend::Spsc
         || runtime.queueBackend == QueueBackend::Latest)
        && executorConfig.profile != graph_executor::Profile::Serial
        && executorConfig.profile != graph_executor::Profile::Inline
        && executorConfig.profile != graph_executor::Profile::PerStage)
    {
        return fail("runtime.queue.backend=spsc/latest 不支持 pool profile");
    }
    if (runtime.queueBackend == QueueBackend::Spsc
        && runtime.queuePolicy == QueuePolicy::DropOldest)
    {
        return fail("runtime.queue.backend=spsc 不支持 drop-oldest；请用 mutex 或 latest 语义");
    }
    if (runtime.queueOwner == QueueOwner::Graph)
    {
        if (executorConfig.profile != graph_executor::Profile::Serial
            && executorConfig.profile != graph_executor::Profile::Inline
            && executorConfig.profile != graph_executor::Profile::PerStage)
        {
            return fail("runtime.queue.owner=graph 目前只支持 serial/inline/per-stage");
        }


    }

    if (runtime.queueBackend == QueueBackend::Latest)
        runtime.queuePolicy = QueuePolicy::DropOldest;
    if (runtime.queueBackend == QueueBackend::Mpmc
        && runtime.queuePolicy == QueuePolicy::DropOldest)
    {
        return fail("runtime.queue.backend=mpmc 不支持 drop-oldest；请用 latest");
    }

    for (Node& node : nodes)
    {
        node.batchSize = runtime.defaultBatch > 0 ? runtime.defaultBatch : 8;

        size_t inputCapacity = node.inputCapacity;
        size_t outputCapacity = node.outputCapacity;
        if (runtime.queueCapacity > 0)
        {
            inputCapacity = runtime.queueCapacity;
            outputCapacity = runtime.queueCapacity;
        }
        if (node.hasQueueCapacity)
        {
            inputCapacity = node.queueCapacity;
            outputCapacity = node.queueCapacity;
        }
        node.inputCapacity = inputCapacity;
        node.outputCapacity = outputCapacity;

        QueuePolicy policy = node.hasQueuePolicy ? node.queuePolicy : runtime.queuePolicy;
        QueueBackend backend = node.hasQueueBackend ? node.queueBackend : runtime.queueBackend;

        if (backend == QueueBackend::Auto)
        {
            if (executorConfig.profile != graph_executor::Profile::Pool
                && node.inDegree <= 1)
            {
                backend = policy == QueuePolicy::DropOldest ? QueueBackend::Latest
                                                            : QueueBackend::Spsc;
            }
            else if (node.inDegree >= 4)
            {
                // 4P1C 基准下 MPMC 略优于 mutex；node 输入只有一个消费者。
                backend = QueueBackend::Mpmc;
            }
            else
            {
                backend = QueueBackend::Mutex;
            }
        }

        if (backend == QueueBackend::Latest)
        {
            if (node.hasQueuePolicy && policy != QueuePolicy::DropOldest)
                return fail("节点 " + node.id + " 的 queue.backend=latest 需要 drop-oldest");
            policy = QueuePolicy::DropOldest;
        }
        if (backend == QueueBackend::Spsc && policy == QueuePolicy::DropOldest)
            return fail("节点 " + node.id + " 的 queue.backend=spsc 不支持 drop-oldest");
        if (backend == QueueBackend::Mpmc && policy == QueuePolicy::DropOldest)
            return fail("节点 " + node.id + " 的 queue.backend=mpmc 不支持 drop-oldest");

        if ((backend == QueueBackend::Spsc || backend == QueueBackend::Latest)
            && executorConfig.profile == graph_executor::Profile::Pool)
        {
            return fail("节点 " + node.id + " 的 queue.backend=spsc/latest 不支持 pool profile");
        }
        if ((backend == QueueBackend::Spsc || backend == QueueBackend::Latest)
            && node.inDegree > 1)
        {
            backend = QueueBackend::Mutex;  // 多上游无法保证单生产者
        }

        if (node.video)
        {
            node.video->setInputCapacity(node.inputCapacity);
            node.video->setOutputCapacity(node.outputCapacity);
            node.video->setQueuePolicy(policy);
            (void)node.video->setQueueBackend(backend);
        }
        else if (node.audio)
        {
            node.audio->setInputCapacity(node.inputCapacity);
            node.audio->setOutputCapacity(node.outputCapacity);
            node.audio->setQueuePolicy(policy);
            (void)node.audio->setQueueBackend(backend);
        }
    }

    std::vector<RuntimeEdge> runtimeEdges;
    if (runtime.queueOwner == QueueOwner::Graph)
    {
        for (size_t from = 0; from < nodes.size(); ++from)
        {
            for (size_t to : nodes[from].downstream)
            {
                RuntimeEdge edge;
                edge.from = from;
                edge.to = to;
                edge.capacity = nodes[to].inputCapacity;
                edge.stats = std::make_shared<EdgeCounters>();
                edge.policy = nodes[to].video ? nodes[to].video->queuePolicy()
                                              : (nodes[to].audio
                                                     ? nodes[to].audio->queuePolicy()
                                                     : QueuePolicy::Block);
                if (nodes[to].kind == MediaKind::Video)
                {
                    if (edge.policy == QueuePolicy::DropOldest)
                        edge.latest.reset(new latest_slot<VideoItem>());
                    else if (runtime.edgeStats)
                        edge.video.reset(new spsc_ring<VideoItem>(edge.capacity));
                    else
                        edge.videoPlain.reset(new spsc_ring<VideoPtr>(edge.capacity));
                }
                else
                {
                    if (edge.policy == QueuePolicy::DropOldest)
                        edge.audioLatest.reset(new latest_slot<AudioItem>());
                    else if (runtime.edgeStats)
                        edge.audio.reset(new spsc_ring<AudioItem>(edge.capacity));
                    else
                        edge.audioPlain.reset(new spsc_ring<AudioPtr>(edge.capacity));
                }
                const size_t edgeIndex = runtimeEdges.size();
                runtimeEdges.push_back(std::move(edge));
                nodes[from].outEdges.push_back(edgeIndex);
                nodes[to].inEdges.push_back(edgeIndex);
            }
        }

        for (size_t index = 0; index < nodes.size(); ++index)
        {
            Node& node = nodes[index];
            const QueuePolicy policy = node.video ? node.video->queuePolicy()
                                                  : (node.audio ? node.audio->queuePolicy()
                                                                : QueuePolicy::Block);
            if (node.inDegree == 0 && !node.source)
                node.externalInputStats = std::make_shared<EdgeCounters>();
            if (node.downstream.empty())
                node.externalOutputStats = std::make_shared<EdgeCounters>();
            if (node.kind == MediaKind::Video)
            {
                if (node.inDegree == 0 && !node.source)
                {
                    if (policy == QueuePolicy::DropOldest)
                        node.externalInputLatest.reset(new latest_slot<VideoItem>());
                    else if (runtime.edgeStats)
                        node.externalInput.reset(new spsc_ring<VideoItem>(node.inputCapacity));
                    else
                        node.externalInputPlain.reset(new spsc_ring<VideoPtr>(node.inputCapacity));
                }
                if (node.downstream.empty())
                {
                    if (policy == QueuePolicy::DropOldest)
                        node.externalOutputLatest.reset(new latest_slot<VideoItem>());
                    else if (runtime.edgeStats)
                        node.externalOutput.reset(new spsc_ring<VideoItem>(node.outputCapacity));
                    else
                        node.externalOutputPlain.reset(new spsc_ring<VideoPtr>(node.outputCapacity));
                }
            }
            else
            {
                if (node.inDegree == 0 && !node.source)
                {
                    if (policy == QueuePolicy::DropOldest)
                        node.externalInputAudioLatest.reset(new latest_slot<AudioItem>());
                    else if (runtime.edgeStats)
                        node.externalInputAudio.reset(new spsc_ring<AudioItem>(node.inputCapacity));
                    else
                        node.externalInputAudioPlain.reset(
                            new spsc_ring<AudioPtr>(node.inputCapacity));
                }
                if (node.downstream.empty())
                {
                    if (policy == QueuePolicy::DropOldest)
                        node.externalOutputAudioLatest.reset(new latest_slot<AudioItem>());
                    else if (runtime.edgeStats)
                        node.externalOutputAudio.reset(new spsc_ring<AudioItem>(node.outputCapacity));
                    else
                        node.externalOutputAudioPlain.reset(
                            new spsc_ring<AudioPtr>(node.outputCapacity));
                }
            }
        }
    }

    m_runtime = runtime;
    m_graphOwner = runtime.queueOwner == QueueOwner::Graph;
    m_edges = std::move(runtimeEdges);
    m_executor.setConfig(executorConfig);
    m_name = std::move(graphName);
    m_nodes = std::move(nodes);
    m_nodeIndex = std::move(nodeIndex);
    m_videoOrder = std::move(videoOrder);
    m_audioOrder = std::move(audioOrder);
    m_hasVideoSource = hasVideoSource;
    m_hasAudioSource = hasAudioSource;
    m_loaded = true;
    return true;
}

void mediafilter_graph::clear()
{
    stop();

    std::lock_guard<std::mutex> lock(m_lifecycleMutex);
    m_name.clear();
    m_nodes.clear();
    m_nodeIndex.clear();
    m_videoOrder.clear();
    m_audioOrder.clear();
    m_edges.clear();
    m_graphOwner = false;
    m_loaded = false;
}

// ============================================================================
// 生命周期
// ============================================================================

bool mediafilter_graph::start()
{
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);

    if (!m_loaded || m_nodes.empty())
        return false;
    if (m_running.load(std::memory_order_acquire))
        return false;

    {
        // 谓词变量必须和条件变量使用同一把锁修改，避免丢失唤醒
        std::lock_guard<std::mutex> stateLock(m_mutex);
        m_stop.store(false, std::memory_order_release);
        m_dirty[0] = false;
        m_dirty[1] = false;
    }

    m_running.store(true, std::memory_order_release);
    m_clock.setRate(m_runtime.mode == PipelineMode::Playback ? m_runtime.rate : 1.0);
    m_clock.start();

    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_state = PipelineState::Running;
        m_videoEnded = false;
        m_audioEnded = false;
    }
    m_stateCv.notify_all();

    // 先让节点准备资源；需要 worker 的源不会在这里创建线程
    for (Node& node : m_nodes)
    {
        if (node.video)
            node.video->startNode();
        else if (node.audio)
            node.audio->startNode();
    }

    for (Node& node : m_nodes)
    {
        if (node.source)
            node.nextSourceUs = 0;
    }

    graph_executor::Task videoLoop;
    graph_executor::Task audioLoop;
    if (!m_videoOrder.empty())
        videoLoop = [this]() { driverLoop(MediaKind::Video); };
    if (!m_audioOrder.empty())
        audioLoop = [this]() { driverLoop(MediaKind::Audio); };

    std::vector<graph_executor::SourceTask> sourceTasks;
    for (size_t index = 0; index < m_nodes.size(); ++index)
    {
        Node& node = m_nodes[index];
        if (!node.source)
            continue;

        graph_executor::SourceTask task;
        task.nodeId = node.id;
        task.dedicated = node.dedicatedWorker;
        task.produce = [this, index]() -> int {
            if (m_graphOwner)
                return produceEdgeSource(index);
            return produceSource(index);
        };
        task.stop = [this, index]() {
            Node& current = m_nodes[index];
            if (current.video)
                current.video->stopNode();
            else if (current.audio)
                current.audio->stopNode();
        };
        const MediaKind kind = node.kind;
        task.notify = [this, kind]() { notify(kind); };
        sourceTasks.push_back(std::move(task));
    }

    graph_executor::StageSet stages;
    stages.nodeCount = m_nodes.size();
    stages.isSource.resize(m_nodes.size(), 0);
    stages.sourceFps.resize(m_nodes.size(), 0);
    for (size_t index = 0; index < m_nodes.size(); ++index)
    {
        Node& node = m_nodes[index];
        stages.isSource[index] = node.source ? 1 : 0;
        if (node.source)
            stages.sourceFps[index] =
                node.video ? node.video->sourceFps() : node.audio->sourceFps();
    }
    stages.ready = [this](size_t index) { return stageReady(index); };
    stages.step = [this](size_t index) { return stageStep(index); };
    stages.transfer = [this](size_t index) { return transferNode(index); };
    stages.stopNode = [this](size_t index) {
        Node& node = m_nodes[index];
        if (node.video)
            node.video->stopNode();
        else if (node.audio)
            node.audio->stopNode();
    };
    stages.inlinePump = [this]() { return inlinePump(); };

    std::string executorError;
    if (!m_executor.start(std::move(videoLoop), std::move(audioLoop), std::move(sourceTasks),
                          std::move(stages), &executorError))
    {
        {
            std::lock_guard<std::mutex> stateLock(m_mutex);
            m_stop.store(true, std::memory_order_release);
        }
        m_cv.notify_all();
        for (Node& node : m_nodes)
        {
            if (node.video)
                node.video->stopNode();
            else if (node.audio)
                node.audio->stopNode();
        }
        m_running.store(false, std::memory_order_release);
        {
            std::lock_guard<std::mutex> stateLock(m_stateMutex);
            m_state = PipelineState::Stopped;
        }
        m_stateCv.notify_all();
        return false;
    }

    return true;
}

void mediafilter_graph::stop()
{
    std::lock_guard<std::mutex> lock(m_lifecycleMutex);

    {
        // m_stop 是条件变量的谓词之一，必须在 m_mutex 保护下修改，
        // 否则驱动线程可能刚好在「判断谓词」与「进入等待」之间错过唤醒
        std::lock_guard<std::mutex> stateLock(m_mutex);
        m_stop.store(true, std::memory_order_release);
    }
    m_cv.notify_all();

    // 停媒体驱动 -> 停 source worker（worker 退出时在正确线程停节点）
    m_executor.stop();

    // 兜底停止节点（worker 已停过的节点应幂等）
    for (Node& node : m_nodes)
    {
        if (node.video)
            node.video->stopNode();
        else if (node.audio)
            node.audio->stopNode();
    }

    m_running.store(false, std::memory_order_release);
    m_clock.reset();
    {
        std::lock_guard<std::mutex> stateLock(m_stateMutex);
        m_state = PipelineState::Stopped;
    }
    m_stateCv.notify_all();
}

PipelineState mediafilter_graph::state() const
{
    std::lock_guard<std::mutex> lock(m_stateMutex);
    return m_state;
}

bool mediafilter_graph::waitForEos(int timeoutMs)
{
    std::unique_lock<std::mutex> lock(m_stateMutex);
    return m_stateCv.wait_for(lock, std::chrono::milliseconds(std::max(0, timeoutMs)),
                              [this]() {
                                  return m_state == PipelineState::Eos
                                         || m_state == PipelineState::Stopped;
                              });
}

bool mediafilter_graph::kindEnded(MediaKind kind) const
{
    const std::vector<size_t>& order =
        kind == MediaKind::Video ? m_videoOrder : m_audioOrder;

    if (m_graphOwner)
    {
        bool hasSource = false;
        for (size_t index : order)
        {
            const Node& node = m_nodes[index];
            if (node.source)
            {
                hasSource = true;
                const bool ended = node.video ? node.video->sourceEnded()
                                              : (node.audio && node.audio->sourceEnded());
                if (!ended)
                    return false;
            }
        }
        if (!hasSource)
            return false;
        for (const RuntimeEdge& edge : m_edges)
        {
            if (edge.latest && edge.latest->hasNew())
                return false;
            if (edge.video && edge.video->size() > 0)
                return false;
            if (edge.videoPlain && edge.videoPlain->size() > 0)
                return false;
            if (edge.audioLatest && edge.audioLatest->hasNew())
                return false;
            if (edge.audio && edge.audio->size() > 0)
                return false;
            if (edge.audioPlain && edge.audioPlain->size() > 0)
                return false;
        }
        for (const Node& node : m_nodes)
        {
            if (node.externalInput && node.externalInput->size() > 0)
                return false;
            if (node.externalInputLatest && node.externalInputLatest->hasNew())
                return false;
            if (node.externalOutput && node.externalOutput->size() > 0)
                return false;
            if (node.externalOutputLatest && node.externalOutputLatest->hasNew())
                return false;
            if (node.externalInputAudio && node.externalInputAudio->size() > 0)
                return false;
            if (node.externalInputAudioLatest && node.externalInputAudioLatest->hasNew())
                return false;
            if (node.externalInputAudioPlain && node.externalInputAudioPlain->size() > 0)
                return false;
            if (node.externalInputPlain && node.externalInputPlain->size() > 0)
                return false;
            if (node.externalOutputPlain && node.externalOutputPlain->size() > 0)
                return false;
            if (node.externalOutputAudio && node.externalOutputAudio->size() > 0)
                return false;
            if (node.externalOutputAudioPlain && node.externalOutputAudioPlain->size() > 0)
                return false;
            if (node.externalOutputAudioLatest && node.externalOutputAudioLatest->hasNew())
                return false;
        }
        return true;
    }

    bool hasSource = false;

    for (size_t index : order)
    {
        const Node& node = m_nodes[index];
        if (node.source)
        {
            hasSource = true;
            if (!(node.video ? node.video->sourceEnded() : node.audio->sourceEnded()))
                return false;
        }

        if (node.video)
        {
            if (node.video->inputCount() > 0 || node.video->outputCount() > 0
                || node.video->isProcessing())
            {
                return false;
            }
        }
        else if (node.audio)
        {
            if (node.audio->inputCount() > 0 || node.audio->outputCount() > 0
                || node.audio->isProcessing())
            {
                return false;
            }
        }
    }

    return hasSource;
}

void mediafilter_graph::updateEos()
{
    std::lock_guard<std::mutex> lock(m_stateMutex);

    if (m_videoEnded && m_audioEnded)
        return;

    if (!m_videoEnded && kindEnded(MediaKind::Video))
        m_videoEnded = true;
    if (!m_audioEnded && kindEnded(MediaKind::Audio))
        m_audioEnded = true;

    const bool videoDone = !m_hasVideoSource || m_videoEnded;
    const bool audioDone = !m_hasAudioSource || m_audioEnded;
    if (!videoDone || !audioDone || (!m_hasVideoSource && !m_hasAudioSource))
        return;

    if (m_state == PipelineState::Running)
    {
        m_state = PipelineState::Eos;
        m_stateCv.notify_all();
    }
}

// ============================================================================
// 驱动
// ============================================================================

int64_t mediafilter_graph::edgeNowUs()
{
    return std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void mediafilter_graph::recordEdgePop(EdgeCounters& counters, int64_t enqueueUs)
{
    const int64_t now = edgeNowUs();
    const uint64_t latency = now > enqueueUs ? static_cast<uint64_t>(now - enqueueUs) : 0;
    counters.popped.fetch_add(1, std::memory_order_relaxed);
    counters.latencySumUs.fetch_add(latency, std::memory_order_relaxed);

    uint64_t observed = counters.latencyMaxUs.load(std::memory_order_relaxed);
    while (observed < latency
           && !counters.latencyMaxUs.compare_exchange_weak(observed, latency,
                                                           std::memory_order_relaxed))
    {
    }

    size_t bucket = 0;
    uint64_t value = latency;
    while (value > 1 && bucket + 1 < EdgeCounters::kLatencyBuckets)
    {
        value >>= 1;
        ++bucket;
    }
    counters.latencyBuckets[bucket].fetch_add(1, std::memory_order_relaxed);
}

bool mediafilter_graph::edgeOutputsHaveSpace(const Node& node) const
{
    for (size_t edgeIndex : node.outEdges)
    {
        const RuntimeEdge& edge = m_edges[edgeIndex];
        if (edge.policy != QueuePolicy::Block)
            continue;
        if (node.kind == MediaKind::Video)
        {
            const size_t depth = edge.video ? edge.video->size()
                                            : (edge.videoPlain ? edge.videoPlain->size() : edge.capacity);
            if (depth >= edge.capacity)
            {
                if (m_runtime.edgeStats && edge.stats)
                    const_cast<RuntimeEdge&>(edge).stats->backpressure.fetch_add(
                        1, std::memory_order_relaxed);
                return false;
            }
        }
        else
        {
            const size_t depth = edge.audio ? edge.audio->size()
                                            : (edge.audioPlain ? edge.audioPlain->size() : edge.capacity);
            if (depth >= edge.capacity)
            {
                if (m_runtime.edgeStats && edge.stats)
                    const_cast<RuntimeEdge&>(edge).stats->backpressure.fetch_add(
                        1, std::memory_order_relaxed);
                return false;
            }
        }
    }
    if (node.downstream.empty())
    {
        const QueuePolicy policy = node.video ? node.video->queuePolicy()
                                              : (node.audio ? node.audio->queuePolicy()
                                                            : QueuePolicy::Block);
        if (policy == QueuePolicy::Block)
        {
            if (node.kind == MediaKind::Video
                && ((node.externalOutput && node.externalOutput->size() >= node.outputCapacity)
                    || (node.externalOutputPlain
                        && node.externalOutputPlain->size() >= node.outputCapacity)))
            {
                if (m_runtime.edgeStats && node.externalOutputStats)
                    node.externalOutputStats->backpressure.fetch_add(
                        1, std::memory_order_relaxed);
                return false;
            }
            if (node.kind == MediaKind::Audio
                && ((node.externalOutputAudio
                     && node.externalOutputAudio->size() >= node.outputCapacity)
                    || (node.externalOutputAudioPlain
                        && node.externalOutputAudioPlain->size() >= node.outputCapacity)))
            {
                if (m_runtime.edgeStats && node.externalOutputStats)
                    node.externalOutputStats->backpressure.fetch_add(
                        1, std::memory_order_relaxed);
                return false;
            }
        }
    }
    return true;
}

bool mediafilter_graph::edgePopInput(Node& node, VideoPtr& out)
{
    if (!node.inEdges.empty())
    {
        const size_t count = node.inEdges.size();
        for (size_t n = 0; n < count; ++n)
        {
            const size_t edgeIndex = node.inEdges[(node.inputCursor + n) % count];
            RuntimeEdge& edge = m_edges[edgeIndex];
            if (edge.latest || edge.video)
            {
                VideoItem item;
                const bool got = edge.latest ? edge.latest->take(item)
                                             : edge.video->try_pop(item);
                if (got)
                {
                    if (m_runtime.edgeStats && edge.stats)
                        recordEdgePop(*edge.stats, item.enqueueUs);
                    out = std::move(item.frame);
                    node.inputCursor = (node.inputCursor + n + 1) % count;
                    return true;
                }
            }
            else if (edge.videoPlain && edge.videoPlain->try_pop(out))
            {
                node.inputCursor = (node.inputCursor + n + 1) % count;
                return true;
            }
        }
        return false;
    }

    if (node.externalInputLatest || node.externalInput)
    {
        VideoItem item;
        const bool got = node.externalInputLatest
                             ? node.externalInputLatest->take(item)
                             : node.externalInput->try_pop(item);
        if (got)
        {
            if (m_runtime.edgeStats && node.externalInputStats)
                recordEdgePop(*node.externalInputStats, item.enqueueUs);
            out = std::move(item.frame);
        }
        return got;
    }
    return node.externalInputPlain && node.externalInputPlain->try_pop(out);
}

void mediafilter_graph::edgePushOutput(Node& node, std::vector<VideoPtr>& frames)
{
    const size_t outCount = node.outEdges.size();
    const bool external = node.downstream.empty();
    const size_t destinations = outCount + (external ? 1 : 0);

    for (VideoPtr& frame : frames)
    {
        if (!frame)
            continue;
        for (size_t i = 0; i < destinations; ++i)
        {
            VideoPtr payload;
            if (i + 1 == destinations)
                payload = std::move(frame);
            else if (m_runtime.shareFanout)
                payload = frame;
            else
                payload = cloneVideoFrame(frame);
            if (!payload)
                continue;

            if (i < outCount)
            {
                RuntimeEdge& edge = m_edges[node.outEdges[i]];
                bool pushed = false;
                bool dropped = false;
                if (edge.latest || edge.video)
                {
                    VideoItem item;
                    item.frame = std::move(payload);
                    item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
                    if (edge.latest)
                    {
                        dropped = edge.latest->publish(std::move(item));
                        pushed = true;
                    }
                    else
                    {
                        pushed = edge.video->try_push(std::move(item));
                        dropped = !pushed;
                    }
                }
                else if (edge.videoPlain)
                {
                    pushed = edge.videoPlain->try_push(std::move(payload));
                    dropped = !pushed;
                }
                if (m_runtime.edgeStats && edge.stats)
                {
                    if (pushed)
                        edge.stats->pushed.fetch_add(1, std::memory_order_relaxed);
                    if (dropped)
                        edge.stats->dropped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            else
            {
                bool pushed = false;
                bool dropped = false;
                if (node.externalOutputLatest || node.externalOutput)
                {
                    VideoItem item;
                    item.frame = std::move(payload);
                    item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
                    if (node.externalOutputLatest)
                    {
                        dropped = node.externalOutputLatest->publish(std::move(item));
                        pushed = true;
                    }
                    else
                    {
                        pushed = node.externalOutput->try_push(std::move(item));
                        dropped = !pushed;
                    }
                }
                else if (node.externalOutputPlain)
                {
                    pushed = node.externalOutputPlain->try_push(std::move(payload));
                    dropped = !pushed;
                }
                if (m_runtime.edgeStats && node.externalOutputStats)
                {
                    if (pushed)
                        node.externalOutputStats->pushed.fetch_add(
                            1, std::memory_order_relaxed);
                    if (dropped)
                        node.externalOutputStats->dropped.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
    }
}

bool mediafilter_graph::edgePopInputAudio(Node& node, AudioPtr& out)
{
    if (!node.inEdges.empty())
    {
        const size_t count = node.inEdges.size();
        for (size_t n = 0; n < count; ++n)
        {
            const size_t edgeIndex = node.inEdges[(node.inputCursor + n) % count];
            RuntimeEdge& edge = m_edges[edgeIndex];
            if (edge.audioLatest || edge.audio)
            {
                AudioItem item;
                const bool got = edge.audioLatest ? edge.audioLatest->take(item)
                                                  : edge.audio->try_pop(item);
                if (got)
                {
                    if (m_runtime.edgeStats && edge.stats)
                        recordEdgePop(*edge.stats, item.enqueueUs);
                    out = std::move(item.frame);
                    node.inputCursor = (node.inputCursor + n + 1) % count;
                    return true;
                }
            }
            else if (edge.audioPlain && edge.audioPlain->try_pop(out))
            {
                node.inputCursor = (node.inputCursor + n + 1) % count;
                return true;
            }
        }
        return false;
    }
    if (node.externalInputAudioLatest || node.externalInputAudio)
    {
        AudioItem item;
        const bool got = node.externalInputAudioLatest
                             ? node.externalInputAudioLatest->take(item)
                             : node.externalInputAudio->try_pop(item);
        if (got)
        {
            if (m_runtime.edgeStats && node.externalInputStats)
                recordEdgePop(*node.externalInputStats, item.enqueueUs);
            out = std::move(item.frame);
        }
        return got;
    }
    return node.externalInputAudioPlain
           && node.externalInputAudioPlain->try_pop(out);
}

void mediafilter_graph::edgePushOutputAudio(Node& node, std::vector<AudioPtr>& frames)
{
    const size_t outCount = node.outEdges.size();
    const bool external = node.downstream.empty();
    const size_t destinations = outCount + (external ? 1 : 0);

    for (AudioPtr& frame : frames)
    {
        if (!frame)
            continue;
        for (size_t i = 0; i < destinations; ++i)
        {
            AudioPtr payload;
            if (i + 1 == destinations)
                payload = std::move(frame);
            else if (m_runtime.shareFanout)
                payload = frame;
            else
                payload = cloneAudioFrame(frame);
            if (!payload)
                continue;

            if (i < outCount)
            {
                RuntimeEdge& edge = m_edges[node.outEdges[i]];
                bool pushed = false;
                bool dropped = false;
                if (edge.audioLatest || edge.audio)
                {
                    AudioItem item;
                    item.frame = std::move(payload);
                    item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
                    if (edge.audioLatest)
                    {
                        dropped = edge.audioLatest->publish(std::move(item));
                        pushed = true;
                    }
                    else
                    {
                        pushed = edge.audio->try_push(std::move(item));
                        dropped = !pushed;
                    }
                }
                else if (edge.audioPlain)
                {
                    pushed = edge.audioPlain->try_push(std::move(payload));
                    dropped = !pushed;
                }
                if (m_runtime.edgeStats && edge.stats)
                {
                    if (pushed)
                        edge.stats->pushed.fetch_add(1, std::memory_order_relaxed);
                    if (dropped)
                        edge.stats->dropped.fetch_add(1, std::memory_order_relaxed);
                }
            }
            else
            {
                bool pushed = false;
                bool dropped = false;
                if (node.externalOutputAudioLatest || node.externalOutputAudio)
                {
                    AudioItem item;
                    item.frame = std::move(payload);
                    item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
                    if (node.externalOutputAudioLatest)
                    {
                        dropped = node.externalOutputAudioLatest->publish(std::move(item));
                        pushed = true;
                    }
                    else
                    {
                        pushed = node.externalOutputAudio->try_push(std::move(item));
                        dropped = !pushed;
                    }
                }
                else if (node.externalOutputAudioPlain)
                {
                    pushed = node.externalOutputAudioPlain->try_push(std::move(payload));
                    dropped = !pushed;
                }
                if (m_runtime.edgeStats && node.externalOutputStats)
                {
                    if (pushed)
                        node.externalOutputStats->pushed.fetch_add(
                            1, std::memory_order_relaxed);
                    if (dropped)
                        node.externalOutputStats->dropped.fetch_add(
                            1, std::memory_order_relaxed);
                }
            }
        }
    }
}

int mediafilter_graph::produceEdgeSource(size_t index)
{
    if (index >= m_nodes.size())
        return MF_ERR_INVALID_ARG;

    Node& node = m_nodes[index];
    if (!node.source || (!node.video && !node.audio))
        return MF_ERR_UNSUPPORTED;
    if (!edgeOutputsHaveSpace(node))
        return MF_ERR_BUSY;
    if (!sourceDue(index))
        return MF_ERR_EMPTY;

    const int64_t produceStartUs = m_clock.nowUs();
    int result = MF_ERR_UNSUPPORTED;

    if (node.video)
    {
        node.edgeScratch.clear();
        result = node.video->produceFrame(node.edgeScratch);
        markSourceProduced(index, produceStartUs);
        if (result == MF_SUCCESS && !node.edgeScratch.empty())
        {
            edgePushOutput(node, node.edgeScratch);
            m_executor.wake();
        }
        if (node.video->sourceEnded())
            updateEos();
    }
    else
    {
        node.edgeScratchAudio.clear();
        result = node.audio->produceFrame(node.edgeScratchAudio);
        markSourceProduced(index, produceStartUs);
        if (result == MF_SUCCESS && !node.edgeScratchAudio.empty())
        {
            edgePushOutputAudio(node, node.edgeScratchAudio);
            m_executor.wake();
        }
        if (node.audio->sourceEnded())
            updateEos();
    }

    return result;
}

void mediafilter_graph::edgeDriverLoop(MediaKind kind)
{
    const std::vector<size_t>& order =
        kind == MediaKind::Video ? m_videoOrder : m_audioOrder;
    const int kindIndex = kind == MediaKind::Video ? 0 : 1;

    while (!m_stop.load(std::memory_order_acquire))
    {
        bool progressed = false;
        for (size_t index : order)
        {
            Node& node = m_nodes[index];
            if (kind == MediaKind::Video && !node.video)
                continue;
            if (kind == MediaKind::Audio && !node.audio)
                continue;
            if (node.source)
            {
                if (node.dedicatedWorker)
                    continue;
                if (produceEdgeSource(index) == MF_SUCCESS)
                    progressed = true;
                continue;
            }
            if (!edgeOutputsHaveSpace(node))
                continue;

            const size_t batch = node.batchSize > 0 ? node.batchSize : 1;
            for (size_t n = 0; n < batch; ++n)
            {
                if (!edgeOutputsHaveSpace(node))
                    break;

                if (kind == MediaKind::Video)
                {
                    VideoPtr input;
                    if (!edgePopInput(node, input))
                        break;
                    node.edgeScratch.clear();
                    const int result =
                        node.video->processFrame(std::move(input), node.edgeScratch);
                    if (result != MF_SUCCESS)
                        break;
                    edgePushOutput(node, node.edgeScratch);
                    progressed = true;
                }
                else
                {
                    AudioPtr input;
                    if (!edgePopInputAudio(node, input))
                        break;
                    node.edgeScratchAudio.clear();
                    const int result =
                        node.audio->processFrame(std::move(input), node.edgeScratchAudio);
                    if (result != MF_SUCCESS)
                        break;
                    edgePushOutputAudio(node, node.edgeScratchAudio);
                    progressed = true;
                }
            }
        }

        if (progressed)
        {
            m_executor.wake();
            continue;
        }

        std::unique_lock<std::mutex> lock(m_mutex);
        if (m_dirty[kindIndex])
        {
            m_dirty[kindIndex] = false;
            continue;
        }
        m_cv.wait_for(lock, std::chrono::milliseconds(kSourcePollIntervalMs),
                      [this, kindIndex]() {
                          return m_stop.load(std::memory_order_acquire)
                                 || m_dirty[kindIndex];
                      });
        m_dirty[kindIndex] = false;
        if (m_stop.load(std::memory_order_acquire))
            break;
    }
}

bool mediafilter_graph::edgeInlinePump()
{
    bool progressed = false;
    auto pumpOrder = [this, &progressed](const std::vector<size_t>& order,
                                         MediaKind kind) {
        for (size_t index : order)
        {
            Node& node = m_nodes[index];
            if (kind == MediaKind::Video && !node.video)
                continue;
            if (kind == MediaKind::Audio && !node.audio)
                continue;
            if (node.source)
            {
                if (node.dedicatedWorker)
                    continue;
                if (produceEdgeSource(index) == MF_SUCCESS)
                    progressed = true;
                continue;
            }
            if (!edgeOutputsHaveSpace(node))
                continue;

            const size_t batch = node.batchSize > 0 ? node.batchSize : 1;
            for (size_t n = 0; n < batch; ++n)
            {
                if (!edgeOutputsHaveSpace(node))
                    break;

                if (kind == MediaKind::Video)
                {
                    VideoPtr input;
                    if (!edgePopInput(node, input))
                        break;
                    node.edgeScratch.clear();
                    const int result =
                        node.video->processFrame(std::move(input), node.edgeScratch);
                    if (result != MF_SUCCESS)
                        break;
                    edgePushOutput(node, node.edgeScratch);
                    progressed = true;
                }
                else
                {
                    AudioPtr input;
                    if (!edgePopInputAudio(node, input))
                        break;
                    node.edgeScratchAudio.clear();
                    const int result =
                        node.audio->processFrame(std::move(input), node.edgeScratchAudio);
                    if (result != MF_SUCCESS)
                        break;
                    edgePushOutputAudio(node, node.edgeScratchAudio);
                    progressed = true;
                }
            }
        }
    };

    pumpOrder(m_videoOrder, MediaKind::Video);
    pumpOrder(m_audioOrder, MediaKind::Audio);
    return progressed;
}

void mediafilter_graph::driverLoop(MediaKind kind)
{
    if (m_graphOwner)
    {
        edgeDriverLoop(kind);
        return;
    }

    const int kindIndex = (kind == MediaKind::Video) ? 0 : 1;
    const std::vector<size_t>& order = (kind == MediaKind::Video) ? m_videoOrder : m_audioOrder;
    const bool hasSource = (kind == MediaKind::Video) ? m_hasVideoSource : m_hasAudioSource;

    for (;;)
    {
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_stop.load(std::memory_order_acquire))
                break;
        }

        // 按拓扑序：先让节点产帧/处理，再把产出交给下游
        bool progressed = false;
        for (size_t index : order)
        {
            Node& node = m_nodes[index];

            if (node.source)
            {
                // 需要独立 worker 的源由 Executor 驱动，媒体线程只负责搬运
                if (node.dedicatedWorker)
                    continue;

                // Block 策略下输出满时暂停产帧；Drop 策略允许 produce 内部丢帧
                if (outputCount(node) >= node.outputCapacity
                    && (node.video ? node.video->queuePolicy() : node.audio->queuePolicy())
                           == QueuePolicy::Block)
                {
                    continue;
                }

                if (produceSource(index) == MF_SUCCESS)
                    progressed = true;
            }
            else if (processNode(index) > 0)
            {
                progressed = true;
            }
        }

        for (size_t index : order)
        {
            if (transferNode(index))
                progressed = true;
        }

        updateEos();

        if (progressed)
            continue;

        // 没有可处理的数据：等待外部 push/pull 唤醒；有源节点时按固定间隔轮询
        std::unique_lock<std::mutex> lock(m_mutex);
        const auto ready = [this, kindIndex]() {
            return m_stop.load(std::memory_order_acquire) || m_dirty[kindIndex];
        };

        if (hasSource)
            m_cv.wait_for(lock, std::chrono::milliseconds(kSourcePollIntervalMs), ready);
        else
            m_cv.wait(lock, ready);

        m_dirty[kindIndex] = false;

        if (m_stop.load(std::memory_order_acquire))
            break;
    }
}

size_t mediafilter_graph::processNode(size_t index)
{
    Node& node = m_nodes[index];
    const size_t batch = node.batchSize > 0 ? node.batchSize : 8;
    if (node.video)
        return node.video->process(batch);
    if (node.audio)
        return node.audio->process(batch);
    return 0;
}

bool mediafilter_graph::transferNode(size_t index)
{
    Node& node = m_nodes[index];
    if (node.downstream.empty())
        return false;

    bool moved = false;
    for (;;)
    {
        if (outputCount(node) == 0)
            break;

        // 只有全部下游都有空位时才搬运，保证不会丢帧
        bool hasRoom = true;
        for (size_t target : node.downstream)
        {
            const Node& down = m_nodes[target];
            const QueuePolicy policy = down.video ? down.video->queuePolicy()
                                                  : down.audio->queuePolicy();
            if (inputCount(down) >= down.inputCapacity && policy == QueuePolicy::Block)
            {
                hasRoom = false;
                break;
            }
        }
        if (!hasRoom)
            break;

        if (node.video)
        {
            VideoPtr frame;
            if (!node.video->pull(frame))
                break;

            const size_t last = node.downstream.size() - 1;
            for (size_t k = 0; k <= last; ++k)
            {
                // 扇出时除最后一条分支外都做深拷贝，避免多个分支共享同一帧
                VideoPtr payload = (k == last) ? std::move(frame) : cloneVideoFrame(frame);
                if (!payload)
                    break;
                m_nodes[node.downstream[k]].video->push(payload);
            }
        }
        else if (node.audio)
        {
            AudioPtr frame;
            if (!node.audio->pull(frame))
                break;

            const size_t last = node.downstream.size() - 1;
            for (size_t k = 0; k <= last; ++k)
            {
                AudioPtr payload = (k == last) ? std::move(frame) : cloneAudioFrame(frame);
                if (!payload)
                    break;
                m_nodes[node.downstream[k]].audio->push(payload);
            }
        }

        moved = true;
    }

    if (moved)
        m_executor.wake();
    return moved;
}

bool mediafilter_graph::stageReady(size_t index) const
{
    if (index >= m_nodes.size())
        return false;

    const Node& node = m_nodes[index];
    if (m_graphOwner)
    {
        if (node.source)
            return sourceDue(index) && edgeOutputsHaveSpace(node);
        return edgeOutputsHaveSpace(node) && inputCount(node) > 0;
    }
    if (node.source)
    {
        // 即使输出队列已满，也要允许 stageStep 先尝试把已有输出搬给下游
        if (outputCount(node) > 0)
            return true;
        return sourceDue(index) && outputCount(node) < node.outputCapacity;
    }

    // 即使输出满、输入为空，也要允许 stageStep 先尝试把已有输出搬给下游；
    // 否则 per-stage 在背压时会永远不调用 transferNode()。
    if (outputCount(node) > 0)
        return true;
    return inputCount(node) > 0 && outputCount(node) < node.outputCapacity;
}

bool mediafilter_graph::stageStep(size_t index)
{
    if (index >= m_nodes.size())
        return false;

    Node& node = m_nodes[index];

    if (m_graphOwner)
    {
        if (node.source)
            return produceEdgeSource(index) == MF_SUCCESS;
        if (!edgeOutputsHaveSpace(node))
            return false;

        if (node.video)
        {
            VideoPtr input;
            if (!edgePopInput(node, input))
                return false;

            node.edgeScratch.clear();
            const int result =
                node.video->processFrame(std::move(input), node.edgeScratch);
            if (result == MF_SUCCESS)
            {
                edgePushOutput(node, node.edgeScratch);
                m_executor.wake();
            }
            return result == MF_SUCCESS;
        }

        if (node.audio)
        {
            AudioPtr input;
            if (!edgePopInputAudio(node, input))
                return false;

            node.edgeScratchAudio.clear();
            const int result =
                node.audio->processFrame(std::move(input), node.edgeScratchAudio);
            if (result == MF_SUCCESS)
            {
                edgePushOutputAudio(node, node.edgeScratchAudio);
                m_executor.wake();
            }
            return result == MF_SUCCESS;
        }
        return false;
    }

    if (node.source)
    {
        bool moved = transferNode(index);
        const int produced = produceSource(index);
        if (produced == MF_SUCCESS)
        {
            moved = true;
            if (transferNode(index))
                moved = true;
        }
        return moved;
    }

    const size_t processed = processNode(index);
    const bool moved = transferNode(index);
    return processed > 0 || moved;
}

bool mediafilter_graph::inlinePump()
{
    if (m_graphOwner)
        return edgeInlinePump();

    bool progressed = false;
    auto pumpOrder = [this, &progressed](const std::vector<size_t>& order) {
        for (size_t index : order)
        {
            Node& node = m_nodes[index];
            if (node.source)
            {
                if (transferNode(index))
                    progressed = true;

                const int produced = produceSource(index);
                if (produced == MF_SUCCESS)
                {
                    progressed = true;
                    if (transferNode(index))
                        progressed = true;
                }
            }
            else
            {
                if (processNode(index) > 0)
                    progressed = true;
                if (transferNode(index))
                    progressed = true;
            }
        }
    };

    pumpOrder(m_videoOrder);
    pumpOrder(m_audioOrder);
    return progressed;
}

bool mediafilter_graph::sourceDue(size_t index) const
{
    if (index >= m_nodes.size())
        return false;
    if (m_runtime.mode == PipelineMode::Throughput)
        return true;

    const Node& node = m_nodes[index];
    return m_clock.nowUs() >= node.nextSourceUs;
}

int mediafilter_graph::produceSource(size_t index)
{
    if (index >= m_nodes.size())
        return MF_ERR_INVALID_ARG;

    Node& node = m_nodes[index];
    if (!node.source)
        return MF_ERR_UNSUPPORTED;
    if (!sourceDue(index))
        return MF_ERR_EMPTY;

    const int64_t produceStartUs = m_clock.nowUs();
    const int produced = node.video ? node.video->produce() : node.audio->produce();
    markSourceProduced(index, produceStartUs);

    // 源自然结束后仍会被定期调用；在队列排空后由这里推进 EOS。
    if (node.video ? node.video->sourceEnded() : node.audio->sourceEnded())
        updateEos();

    return produced;
}

void mediafilter_graph::markSourceProduced(size_t index, int64_t produceStartUs)
{
    if (index >= m_nodes.size())
        return;

    Node& node = m_nodes[index];
    const int fps = node.video ? node.video->sourceFps() : node.audio->sourceFps();
    const int safeFps = std::max(1, fps);
    const int64_t intervalUs = 1000000 / safeFps;

    if (m_runtime.mode == PipelineMode::Throughput)
    {
        node.nextSourceUs = produceStartUs;
        return;
    }

    // 媒体时钟下固定媒体帧间隔；clock.rate 决定 wall 时间上的倍速。
    node.nextSourceUs = produceStartUs + intervalUs;

    if (m_runtime.latencyBudgetMs > 0)
    {
        const int64_t now = m_clock.nowUs();
        const int64_t budgetUs = m_runtime.latencyBudgetMs * 1000;
        if (now > node.nextSourceUs + budgetUs)
            node.nextSourceUs = now;
    }
}

size_t mediafilter_graph::inputCount(const Node& node) const
{
    if (m_graphOwner)
    {
        size_t count = node.externalInput ? node.externalInput->size() : 0;
        if (node.externalInputLatest && node.externalInputLatest->hasNew())
            ++count;
        if (node.externalInputAudio)
            count += node.externalInputAudio->size();
        if (node.externalInputAudioLatest && node.externalInputAudioLatest->hasNew())
            ++count;
        for (size_t edgeIndex : node.inEdges)
        {
            const RuntimeEdge& edge = m_edges[edgeIndex];
            if (edge.latest)
                count += edge.latest->hasNew() ? 1 : 0;
            else if (edge.video)
                count += edge.video->size();
            else if (edge.videoPlain)
                count += edge.videoPlain->size();
            else if (edge.audioLatest)
                count += edge.audioLatest->hasNew() ? 1 : 0;
            else if (edge.audio)
                count += edge.audio->size();
            else if (edge.audioPlain)
                count += edge.audioPlain->size();
        }
        return count;
    }
    if (node.video)
        return node.video->inputCount();
    if (node.audio)
        return node.audio->inputCount();
    return 0;
}

size_t mediafilter_graph::outputCount(const Node& node) const
{
    if (m_graphOwner)
    {
        size_t count = node.externalOutput ? node.externalOutput->size() : 0;
        if (node.externalOutputLatest && node.externalOutputLatest->hasNew())
            ++count;
        if (node.externalOutputAudio)
            count += node.externalOutputAudio->size();
        if (node.externalOutputAudioLatest && node.externalOutputAudioLatest->hasNew())
            ++count;
        for (size_t edgeIndex : node.outEdges)
        {
            const RuntimeEdge& edge = m_edges[edgeIndex];
            if (edge.latest)
                count += edge.latest->hasNew() ? 1 : 0;
            else if (edge.video)
                count += edge.video->size();
            else if (edge.videoPlain)
                count += edge.videoPlain->size();
            else if (edge.audioLatest)
                count += edge.audioLatest->hasNew() ? 1 : 0;
            else if (edge.audio)
                count += edge.audio->size();
            else if (edge.audioPlain)
                count += edge.audioPlain->size();
        }
        return count;
    }
    if (node.video)
        return node.video->outputCount();
    if (node.audio)
        return node.audio->outputCount();
    return 0;
}

void mediafilter_graph::notify(MediaKind kind)
{
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        m_dirty[kind == MediaKind::Video ? 0 : 1] = true;
    }
    m_cv.notify_all();
    m_executor.wake();
}

// ============================================================================
// 图结构
// ============================================================================

size_t mediafilter_graph::edgeCount() const
{
    size_t count = 0;
    for (const Node& node : m_nodes)
        count += node.downstream.size();
    return count;
}

std::vector<std::string> mediafilter_graph::nodeIds() const
{
    std::vector<std::string> result;
    result.reserve(m_nodes.size());
    for (const Node& node : m_nodes)
        result.push_back(node.id);
    return result;
}

std::vector<mediafilter_graph::Edge> mediafilter_graph::edges() const
{
    std::vector<Edge> result;
    for (const Node& node : m_nodes)
    {
        for (size_t down : node.downstream)
            result.push_back(Edge{node.id, m_nodes[down].id});
    }
    return result;
}

std::vector<std::string> mediafilter_graph::inputPorts(MediaKind kind) const
{
    std::vector<std::string> result;
    for (const Node& node : m_nodes)
    {
        if (node.kind == kind && node.upstream.empty() && !node.source)
            result.push_back(node.id);
    }
    return result;
}

std::vector<std::string> mediafilter_graph::outputPorts(MediaKind kind) const
{
    std::vector<std::string> result;
    for (const Node& node : m_nodes)
    {
        if (node.kind == kind && node.downstream.empty())
            result.push_back(node.id);
    }
    return result;
}

bool mediafilter_graph::hasSources(MediaKind kind) const
{
    for (const Node& node : m_nodes)
    {
        if (node.kind == kind && node.source)
            return true;
    }
    return false;
}

bool mediafilter_graph::hasNode(const std::string& nodeId) const
{
    return m_nodeIndex.find(nodeId) != m_nodeIndex.end();
}

MediaKind mediafilter_graph::nodeKind(const std::string& nodeId) const
{
    const Node* node = findNode(nodeId);
    return node == nullptr ? MediaKind::Unknown : node->kind;
}

std::shared_ptr<mediafilter_graph::VideoFilter>
mediafilter_graph::videoFilter(const std::string& nodeId) const
{
    const Node* node = findNode(nodeId);
    return (node != nullptr && node->kind == MediaKind::Video) ? node->video : nullptr;
}

std::shared_ptr<mediafilter_graph::AudioFilter>
mediafilter_graph::audioFilter(const std::string& nodeId) const
{
    const Node* node = findNode(nodeId);
    return (node != nullptr && node->kind == MediaKind::Audio) ? node->audio : nullptr;
}

std::string mediafilter_graph::describe() const
{
    std::ostringstream out;
    out << "graph '" << (m_name.empty() ? std::string("<unnamed>") : m_name) << "': "
        << m_nodes.size() << " node(s), " << edgeCount() << " edge(s)\n";

    for (const Node& node : m_nodes)
    {
        out << "  [" << mediaKindName(node.kind) << "] " << node.id
            << " (" << node.type << ")";
        if (node.source)
            out << " [source]";
        if (!node.source && node.upstream.empty())
            out << " [input]";
        if (node.downstream.empty())
            out << " [output]";
        out << "\n";
    }

    for (const Edge& edge : edges())
        out << "  edge: " << edge.from << " -> " << edge.to << "\n";

    auto appendOrder = [&out, this](const char* label, const std::vector<size_t>& order) {
        if (order.empty())
            return;
        out << "  " << label << " 拓扑序: ";
        for (size_t i = 0; i < order.size(); ++i)
            out << (i == 0 ? "" : " -> ") << m_nodes[order[i]].id;
        out << "\n";
    };
    appendOrder("video", m_videoOrder);
    appendOrder("audio", m_audioOrder);

    return out.str();
}

// ============================================================================
// 数据接口
// ============================================================================

int mediafilter_graph::pushVideo(const std::string& nodeId, const VideoPtr& frame)
{
    if (!frame)
        return MF_ERR_INVALID_ARG;

    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Video || node->source || !node->upstream.empty())
        return MF_ERR_INVALID_ARG;

    if (m_graphOwner)
    {
        auto& stats = node->externalInputStats;
        const QueuePolicy policy = node->video ? node->video->queuePolicy()
                                               : QueuePolicy::Block;
        if (node->externalInputLatest || node->externalInput)
        {
            VideoItem item;
            item.frame = frame;
            item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
            if (node->externalInputLatest)
            {
                const bool dropped = node->externalInputLatest->publish(std::move(item));
                if (m_runtime.edgeStats && stats)
                {
                    stats->pushed.fetch_add(1, std::memory_order_relaxed);
                    if (dropped)
                        stats->dropped.fetch_add(1, std::memory_order_relaxed);
                }
                notify(MediaKind::Video);
                return MF_SUCCESS;
            }
            if (node->externalInput->try_push(std::move(item)))
            {
                if (m_runtime.edgeStats && stats)
                    stats->pushed.fetch_add(1, std::memory_order_relaxed);
                notify(MediaKind::Video);
                return MF_SUCCESS;
            }
        }
        else if (node->externalInputPlain
                 && node->externalInputPlain->try_push(frame))
        {
            notify(MediaKind::Video);
            return MF_SUCCESS;
        }

        if (m_runtime.edgeStats && stats)
            stats->backpressure.fetch_add(1, std::memory_order_relaxed);
        if (policy == QueuePolicy::DropNewest)
        {
            if (m_runtime.edgeStats && stats)
                stats->dropped.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        return MF_ERR_BUSY;
    }

    const int result = node->video->push(frame);
    if (result == MF_SUCCESS)
        notify(MediaKind::Video);
    return result;
}

int mediafilter_graph::pushAudio(const std::string& nodeId, const AudioPtr& frame)
{
    if (!frame)
        return MF_ERR_INVALID_ARG;

    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Audio || node->source || !node->upstream.empty())
        return MF_ERR_INVALID_ARG;

    if (m_graphOwner)
    {
        auto& stats = node->externalInputStats;
        const QueuePolicy policy = node->audio ? node->audio->queuePolicy()
                                               : QueuePolicy::Block;
        if (node->externalInputAudioLatest || node->externalInputAudio)
        {
            AudioItem item;
            item.frame = frame;
            item.enqueueUs = m_runtime.edgeStats ? edgeNowUs() : 0;
            if (node->externalInputAudioLatest)
            {
                const bool dropped = node->externalInputAudioLatest->publish(std::move(item));
                if (m_runtime.edgeStats && stats)
                {
                    stats->pushed.fetch_add(1, std::memory_order_relaxed);
                    if (dropped)
                        stats->dropped.fetch_add(1, std::memory_order_relaxed);
                }
                notify(MediaKind::Audio);
                return MF_SUCCESS;
            }
            if (node->externalInputAudio->try_push(std::move(item)))
            {
                if (m_runtime.edgeStats && stats)
                    stats->pushed.fetch_add(1, std::memory_order_relaxed);
                notify(MediaKind::Audio);
                return MF_SUCCESS;
            }
        }
        else if (node->externalInputAudioPlain
                 && node->externalInputAudioPlain->try_push(frame))
        {
            notify(MediaKind::Audio);
            return MF_SUCCESS;
        }

        if (m_runtime.edgeStats && stats)
            stats->backpressure.fetch_add(1, std::memory_order_relaxed);
        if (policy == QueuePolicy::DropNewest)
        {
            if (m_runtime.edgeStats && stats)
                stats->dropped.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        return MF_ERR_BUSY;
    }

    const int result = node->audio->push(frame);
    if (result == MF_SUCCESS)
        notify(MediaKind::Audio);
    return result;
}

bool mediafilter_graph::pullVideo(const std::string& nodeId, VideoPtr& out)
{
    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Video || !node->downstream.empty())
        return false;

    if (m_graphOwner)
    {
        if (node->externalOutputLatest || node->externalOutput)
        {
            VideoItem item;
            const bool got = node->externalOutputLatest
                                 ? node->externalOutputLatest->take(item)
                                 : node->externalOutput->try_pop(item);
            if (got)
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out = std::move(item.frame);
                notify(MediaKind::Video);
            }
            return got;
        }
        const bool gotPlain = node->externalOutputPlain
                              && node->externalOutputPlain->try_pop(out);
        if (gotPlain)
            notify(MediaKind::Video);
        return gotPlain;
    }

    const bool got = node->video->pull(out);
    if (got)
        notify(MediaKind::Video);
    return got;
}

bool mediafilter_graph::pullAudio(const std::string& nodeId, AudioPtr& out)
{
    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Audio || !node->downstream.empty())
        return false;

    if (m_graphOwner)
    {
        if (node->externalOutputAudioLatest || node->externalOutputAudio)
        {
            AudioItem item;
            const bool got = node->externalOutputAudioLatest
                                 ? node->externalOutputAudioLatest->take(item)
                                 : node->externalOutputAudio->try_pop(item);
            if (got)
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out = std::move(item.frame);
                notify(MediaKind::Audio);
            }
            return got;
        }
        const bool gotPlain = node->externalOutputAudioPlain
                              && node->externalOutputAudioPlain->try_pop(out);
        if (gotPlain)
            notify(MediaKind::Audio);
        return gotPlain;
    }

    const bool got = node->audio->pull(out);
    if (got)
        notify(MediaKind::Audio);
    return got;
}

size_t mediafilter_graph::pullVideo(const std::string& nodeId, std::vector<VideoPtr>& out,
                                    size_t maxCount)
{
    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Video || !node->downstream.empty())
        return 0;

    if (m_graphOwner)
    {
        size_t count = 0;
        VideoItem item;
        if (node->externalOutputLatest)
        {
            if (maxCount > 0 && node->externalOutputLatest->take(item))
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out.push_back(std::move(item.frame));
                count = 1;
            }
        }
        else if (node->externalOutput)
        {
            while (count < maxCount && node->externalOutput
                   && node->externalOutput->try_pop(item))
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out.push_back(std::move(item.frame));
                ++count;
            }
        }
        else if (node->externalOutputPlain)
        {
            VideoPtr value;
            while (count < maxCount && node->externalOutputPlain->try_pop(value))
            {
                out.push_back(std::move(value));
                ++count;
            }
        }
        if (count > 0)
            notify(MediaKind::Video);
        return count;
    }

    const size_t got = node->video->pull(out, maxCount);
    if (got > 0)
        notify(MediaKind::Video);
    return got;
}

size_t mediafilter_graph::pullAudio(const std::string& nodeId, std::vector<AudioPtr>& out,
                                    size_t maxCount)
{
    Node* node = findNode(nodeId);
    if (node == nullptr || node->kind != MediaKind::Audio || !node->downstream.empty())
        return 0;

    if (m_graphOwner)
    {
        size_t count = 0;
        AudioItem item;
        if (node->externalOutputAudioLatest)
        {
            if (maxCount > 0 && node->externalOutputAudioLatest->take(item))
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out.push_back(std::move(item.frame));
                count = 1;
            }
        }
        else if (node->externalOutputAudio)
        {
            while (count < maxCount && node->externalOutputAudio
                   && node->externalOutputAudio->try_pop(item))
            {
                if (m_runtime.edgeStats && node->externalOutputStats)
                    recordEdgePop(*node->externalOutputStats, item.enqueueUs);
                out.push_back(std::move(item.frame));
                ++count;
            }
        }
        else if (node->externalOutputAudioPlain)
        {
            AudioPtr value;
            while (count < maxCount && node->externalOutputAudioPlain->try_pop(value))
            {
                out.push_back(std::move(value));
                ++count;
            }
        }
        if (count > 0)
            notify(MediaKind::Audio);
        return count;
    }

    const size_t got = node->audio->pull(out, maxCount);
    if (got > 0)
        notify(MediaKind::Audio);
    return got;
}

// ============================================================================
// 状态
// ============================================================================

std::vector<mediafilter_graph::EdgeStatistics> mediafilter_graph::edgeStatistics() const
{
    std::vector<EdgeStatistics> result;
    result.reserve(m_edges.size());

    auto percentileUpper = [](const EdgeCounters& counters, double p) -> double {
        uint64_t total = 0;
        for (const auto& bucket : counters.latencyBuckets)
            total += bucket.load(std::memory_order_relaxed);
        if (total == 0)
            return 0.0;
        const uint64_t target = static_cast<uint64_t>(total * p);
        uint64_t cumulative = 0;
        for (size_t i = 0; i < EdgeCounters::kLatencyBuckets; ++i)
        {
            cumulative += counters.latencyBuckets[i].load(std::memory_order_relaxed);
            if (cumulative > target)
            {
                const double upper = static_cast<double>(uint64_t(1) << (i + 1));
                return upper;
            }
        }
        return static_cast<double>(counters.latencyMaxUs.load(std::memory_order_relaxed));
    };

    auto fill = [&](EdgeStatistics& stats, const std::shared_ptr<EdgeCounters>& counters) {
        if (!counters)
            return;
        stats.pushed = counters->pushed.load(std::memory_order_relaxed);
        stats.popped = counters->popped.load(std::memory_order_relaxed);
        stats.dropped = counters->dropped.load(std::memory_order_relaxed);
        stats.backpressure = counters->backpressure.load(std::memory_order_relaxed);
        stats.latencySumUs = counters->latencySumUs.load(std::memory_order_relaxed);
        stats.latencyMaxUs = counters->latencyMaxUs.load(std::memory_order_relaxed);
        stats.latencyP50Us = percentileUpper(*counters, 0.50);
        stats.latencyP99Us = percentileUpper(*counters, 0.99);
    };

    for (const RuntimeEdge& edge : m_edges)
    {
        EdgeStatistics stats;
        stats.from = edge.from < m_nodes.size() ? m_nodes[edge.from].id : std::string();
        stats.to = edge.to < m_nodes.size() ? m_nodes[edge.to].id : std::string();
        stats.kind = edge.to < m_nodes.size() ? m_nodes[edge.to].kind : MediaKind::Unknown;
        stats.policy = edge.policy;
        stats.capacity = edge.capacity;
        fill(stats, edge.stats);
        result.push_back(std::move(stats));
    }

    for (const Node& node : m_nodes)
    {
        const QueuePolicy policy = node.video ? node.video->queuePolicy()
                                              : (node.audio ? node.audio->queuePolicy()
                                                            : QueuePolicy::Block);
        if (node.externalInputStats)
        {
            EdgeStatistics stats;
            stats.from = "<external>";
            stats.to = node.id;
            stats.kind = node.kind;
            stats.policy = policy;
            stats.capacity = node.inputCapacity;
            fill(stats, node.externalInputStats);
            result.push_back(std::move(stats));
        }
        if (node.externalOutputStats)
        {
            EdgeStatistics stats;
            stats.from = node.id;
            stats.to = "<external>";
            stats.kind = node.kind;
            stats.policy = policy;
            stats.capacity = node.outputCapacity;
            fill(stats, node.externalOutputStats);
            result.push_back(std::move(stats));
        }
    }
    return result;
}

std::vector<mediafilter_graph::NodeStatistics> mediafilter_graph::statistics() const
{
    std::vector<NodeStatistics> result;
    result.reserve(m_nodes.size());

    for (const Node& node : m_nodes)
    {
        NodeStatistics stats;
        stats.id = node.id;
        stats.type = node.type;
        stats.kind = node.kind;

        if (node.video)
        {
            const auto source = node.video->stats();
            stats.inputFrames     = source.inputFrames;
            stats.rejectedFrames  = source.rejectedFrames;
            stats.processedFrames = source.processedFrames;
            stats.outputFrames    = source.outputFrames;
            stats.failedFrames    = source.failedFrames;
            stats.droppedFrames   = source.droppedFrames;
            stats.produceCalls    = source.produceCalls;
        }
        else if (node.audio)
        {
            const auto source = node.audio->stats();
            stats.inputFrames     = source.inputFrames;
            stats.rejectedFrames  = source.rejectedFrames;
            stats.processedFrames = source.processedFrames;
            stats.outputFrames    = source.outputFrames;
            stats.failedFrames    = source.failedFrames;
            stats.droppedFrames   = source.droppedFrames;
            stats.produceCalls    = source.produceCalls;
        }

        result.push_back(std::move(stats));
    }

    return result;
}

void mediafilter_graph::resetStatistics()
{
    for (Node& node : m_nodes)
    {
        if (node.video)
            node.video->resetStats();
        if (node.audio)
            node.audio->resetStats();
    }
}

bool mediafilter_graph::idle() const
{
    for (const Node& node : m_nodes)
    {
        const bool nodeIdle = node.video ? node.video->idle() : node.audio->idle();
        if (!nodeIdle)
            return false;
    }
    return true;
}

size_t mediafilter_graph::backlog() const
{
    if (m_graphOwner)
    {
        size_t count = 0;
        for (const RuntimeEdge& edge : m_edges)
        {
            if (edge.latest && edge.latest->hasNew())
                ++count;
            if (edge.video)
                count += edge.video->size();
            if (edge.videoPlain)
                count += edge.videoPlain->size();
            if (edge.audioLatest && edge.audioLatest->hasNew())
                ++count;
            if (edge.audio)
                count += edge.audio->size();
            if (edge.audioPlain)
                count += edge.audioPlain->size();
        }
        for (const Node& node : m_nodes)
        {
            if (node.externalInput)
                count += node.externalInput->size();
            if (node.externalInputLatest && node.externalInputLatest->hasNew())
                ++count;
            if (node.externalOutput)
                count += node.externalOutput->size();
            if (node.externalOutputLatest && node.externalOutputLatest->hasNew())
                ++count;
            if (node.externalInputPlain)
                count += node.externalInputPlain->size();
            if (node.externalOutputPlain)
                count += node.externalOutputPlain->size();
            if (node.externalInputAudio)
                count += node.externalInputAudio->size();
            if (node.externalInputAudioLatest && node.externalInputAudioLatest->hasNew())
                ++count;
            if (node.externalOutputAudio)
                count += node.externalOutputAudio->size();
            if (node.externalOutputAudioLatest && node.externalOutputAudioLatest->hasNew())
                ++count;
            if (node.externalInputAudioPlain)
                count += node.externalInputAudioPlain->size();
            if (node.externalOutputAudioPlain)
                count += node.externalOutputAudioPlain->size();
        }
        return count;
    }

    size_t total = 0;
    for (const Node& node : m_nodes)
        total += inputCount(node) + outputCount(node);
    return total;
}

const mediafilter_graph::Node* mediafilter_graph::findNode(const std::string& nodeId) const
{
    auto iter = m_nodeIndex.find(nodeId);
    return iter == m_nodeIndex.end() ? nullptr : &m_nodes[iter->second];
}

mediafilter_graph::Node* mediafilter_graph::findNode(const std::string& nodeId)
{
    auto iter = m_nodeIndex.find(nodeId);
    return iter == m_nodeIndex.end() ? nullptr : &m_nodes[iter->second];
}

} // namespace zMedia
