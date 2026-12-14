/*
 * @file    executor.h
 * @brief   Graph 的线程执行器：线程所有权、profile、亲和性/实时优先级。
 *
 *          Profile：
 *            - Serial   ：每媒体一个驱动线程 + 每个阻塞源一个 worker（当前默认）
 *            - Inline   ：单线程执行整张图，源/节点/搬运在同一线程
 *            - Pool     ：固定线程池调度非源 stage；阻塞源仍用独立 worker
 *            - PerStage ：每个节点一个 worker，分支天然并行
 *
 *          线程参数：
 *            - cpu 亲和性通过 pthread_setaffinity_np；
 *            - realtime 通过 SCHED_FIFO（需要权限，失败只记录 warning，不中止）。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_EXECUTOR_H_
#define MEDIAFILTER2_GRAPH_EXECUTOR_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

namespace zMedia
{

class graph_executor
{
public:
    using Task = std::function<void()>;

    enum class Profile
    {
        Serial = 0,
        Inline,
        Pool,
        PerStage,
    };

    struct ThreadOptions
    {
        int cpu = -1;           ///< -1 = 不绑定
        bool realtime = false;  ///< SCHED_FIFO
        int priority = 50;      ///< 1..99，失败只记录 warning
    };

    struct Config
    {
        Profile profile = Profile::Serial;

        /// Pool 线程数；0 表示自动（max(2, hardware_concurrency/2)）
        size_t poolThreads = 0;

        ThreadOptions video;   ///< Serial 视频驱动 / Inline 线程
        ThreadOptions audio;   ///< Serial 音频驱动
        ThreadOptions source;  ///< source worker（cpu 为基准，多个源递增）
        ThreadOptions pool;    ///< Pool worker / PerStage 节点线程
    };

    /// 一个需要独立 worker 的阻塞源（Serial/Pool）
    struct SourceTask
    {
        std::string nodeId;
        int cpu = -1;
        bool dedicated = true;  ///< Serial 只启动 dedicated 源；Pool 启动全部源
        std::function<int()> produce;
        Task stop;
        Task notify;
    };

    /// 节点级 stage 回调（Inline/Pool/PerStage）
    struct StageSet
    {
        size_t nodeCount = 0;
        std::vector<uint8_t> isSource;
        std::vector<int> sourceFps;

        std::function<bool(size_t)> ready;
        std::function<bool(size_t)> step;
        std::function<bool(size_t)> transfer;  ///< Pool 中源输出的搬运
        std::function<void(size_t)> stopNode;
        std::function<bool()> inlinePump;  ///< Inline：整图一次 pass
    };

    graph_executor();
    ~graph_executor();

    graph_executor(const graph_executor&) = delete;
    graph_executor& operator=(const graph_executor&) = delete;

    /// 必须在 start 前调用；运行中调用无效
    void setConfig(const Config& config);
    Config config() const;

    bool start(Task videoLoop, Task audioLoop, std::vector<SourceTask> sources, StageSet stages,
               std::string* error = nullptr);

    /// 停止并 join 所有线程；可重复调用
    void stop();

    bool isRunning() const;

    /// 唤醒处于等待状态的 worker/scheduler（外部 push/pull、上游 transfer 后调用）
    void wake();

    /// 单调递增的唤醒代数；用于消除 wait 前的 lost wakeup
    uint64_t wakeGeneration() const;

    /// 当前线程总数（驱动/池/source worker）
    size_t threadCount() const;

    /// 独立 source worker 数量（Serial/Pool）
    size_t sourceThreadCount() const;

    /// 亲和性/实时优先级应用失败的警告（去重后）
    std::vector<std::string> warnings() const;

private:
    struct Impl;
    std::unique_ptr<Impl> m_impl;
};

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_EXECUTOR_H_
