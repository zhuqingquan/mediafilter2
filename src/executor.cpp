/*
 * @file    executor.cpp
 * @brief   graph_executor 实现：Serial / Inline / Pool / PerStage + 线程参数。
 */
#include "mediafilter2/graph/executor.h"

#include "mediafilter2/filter/filter_result.h"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <deque>
#include <mutex>
#include <thread>
#include <utility>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

namespace zMedia
{
namespace
{

void collectWarning(std::vector<std::string>& warnings, std::mutex& mutex,
                    const std::string& warning)
{
    std::lock_guard<std::mutex> lock(mutex);
    if (std::find(warnings.begin(), warnings.end(), warning) == warnings.end())
        warnings.push_back(warning);
}

} // namespace

struct graph_executor::Impl
{
    Config config;
    mutable std::mutex mutex;
    std::condition_variable cv;  ///< wake / stop
    std::atomic<uint64_t> wakeGeneration{0};
    std::atomic<bool> stop{false};
    std::atomic<bool> stopSources{false};
    std::atomic<bool> running{false};

    std::vector<std::thread> threads;        ///< 媒体/池/stage 线程
    std::vector<std::thread> sourceThreadsVec; ///< 源 worker，最后 join
    size_t sourceThreads = 0;                ///< 独立 source task 数量

    std::shared_ptr<StageSet> stages;

    mutable std::mutex warningMutex;
    std::vector<std::string> warnings;

    // Pool 调度
    std::mutex workMutex;
    std::condition_variable workCv;
    std::deque<size_t> workQueue;
    std::vector<uint8_t> busy;
    size_t poolWorkers = 0;

    void warn(const std::string& warning)
    {
        collectWarning(warnings, warningMutex, warning);
    }

    void applyThreadOptions(const ThreadOptions& options)
    {
#if defined(__linux__)
        const int cpu = options.cpu;
        if (cpu >= 0)
        {
            cpu_set_t set;
            CPU_ZERO(&set);
            if (cpu < CPU_SETSIZE)
                CPU_SET(cpu, &set);

            if (pthread_setaffinity_np(pthread_self(), sizeof(set), &set) != 0)
            {
                warn("affinity cpu " + std::to_string(cpu) + " failed: "
                     + std::strerror(errno));
            }
        }

        if (options.realtime)
        {
            sched_param param{};
            param.sched_priority = std::min(99, std::max(1, options.priority));
            if (pthread_setschedparam(pthread_self(), SCHED_FIFO, &param) != 0)
            {
                warn("SCHED_FIFO priority " + std::to_string(param.sched_priority)
                     + " failed: " + std::strerror(errno)
                     + " (需要 CAP_SYS_NICE/root)");
            }
        }
#else
        (void)cpu;
#endif
    }

    void waitFor(std::chrono::microseconds duration)
    {
        waitFor(duration, wakeGeneration.load(std::memory_order_acquire));
    }

    void waitFor(std::chrono::microseconds duration, uint64_t generation)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, duration, [this, generation]() {
            return stop.load(std::memory_order_acquire)
                   || wakeGeneration.load(std::memory_order_acquire) != generation;
        });
    }

    void waitUntil(std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_until(lock, deadline, [this]() {
            return stop.load(std::memory_order_acquire);
        });
    }

    void waitForSource(std::chrono::microseconds duration)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_for(lock, duration, [this]() {
            return stopSources.load(std::memory_order_acquire);
        });
    }

    void waitUntilSource(std::chrono::steady_clock::time_point deadline)
    {
        std::unique_lock<std::mutex> lock(mutex);
        cv.wait_until(lock, deadline, [this]() {
            return stopSources.load(std::memory_order_acquire);
        });
    }

    void runSource(SourceTask task)
    {
        while (!stopSources.load(std::memory_order_acquire))
        {
            int result = -1;
            try
            {
                if (task.produce)
                    result = task.produce();
            }
            catch (...)
            {
                result = -1;
            }

            if (result == MF_SUCCESS && task.notify)
            {
                try
                {
                    task.notify();
                }
                catch (...)
                {
                }
            }

            if (result != MF_SUCCESS)
                waitForSource(std::chrono::milliseconds(1));
        }

        if (task.stop)
        {
            try
            {
                task.stop();
            }
            catch (...)
            {
            }
        }
    }

    void runInline()
    {
        while (!stop.load(std::memory_order_acquire))
        {
            const uint64_t generation =
                wakeGeneration.load(std::memory_order_acquire);
            bool progressed = false;
            if (stages && stages->inlinePump)
            {
                try
                {
                    progressed = stages->inlinePump();
                }
                catch (...)
                {
                    progressed = false;
                }
            }

            if (!progressed)
                waitFor(std::chrono::milliseconds(1), generation);
        }

        if (stages)
        {
            for (size_t i = 0; i < stages->nodeCount; ++i)
            {
                if (stages->stopNode)
                {
                    try
                    {
                        stages->stopNode(i);
                    }
                    catch (...)
                    {
                    }
                }
            }
        }
    }

    void runStage(size_t index)
    {
        if (!stages || index >= stages->nodeCount)
            return;

        const bool source = index < stages->isSource.size() && stages->isSource[index] != 0;

        const auto shouldStop = [this, source]() {
            return source ? stopSources.load(std::memory_order_acquire)
                          : stop.load(std::memory_order_acquire);
        };

        while (!shouldStop())
        {
            const uint64_t generation =
                wakeGeneration.load(std::memory_order_acquire);
            bool progressed = false;
            try
            {
                if (stages->ready && stages->ready(index))
                    progressed = stages->step && stages->step(index);
            }
            catch (...)
            {
                progressed = false;
            }

            if (progressed)
                cv.notify_all();

            if (!progressed)
            {
                // 源节拍由 Graph 的 RuntimePolicy/Clock 控制；这里只做短等待，
                // 避免在节点或 Executor 里重复限速。generation 防止 lost wakeup。
                if (source)
                    waitForSource(std::chrono::milliseconds(1));
                else
                    waitFor(std::chrono::microseconds(500), generation);
            }
        }

        if (stages->stopNode)
        {
            try
            {
                stages->stopNode(index);
            }
            catch (...)
            {
            }
        }
    }

    void runPoolScheduler()
    {
        while (!stop.load(std::memory_order_acquire))
        {
            bool progressed = false;

            {
                std::lock_guard<std::mutex> lock(workMutex);
                for (size_t i = 0; i < stages->nodeCount; ++i)
                {
                    if (i < stages->isSource.size() && stages->isSource[i] != 0)
                        continue;
                    if (busy[i] != 0)
                        continue;
                    if (!stages->ready || !stages->ready(i))
                        continue;

                    busy[i] = 1;
                    workQueue.push_back(i);
                    workCv.notify_one();
                    progressed = true;
                }
            }

            // 源节点由独立 worker 产帧；这里只把源输出搬到下游
            if (stages->transfer)
            {
                for (size_t i = 0; i < stages->nodeCount; ++i)
                {
                    if (i < stages->isSource.size() && stages->isSource[i] == 0)
                        continue;
                    try
                    {
                        if (stages->transfer(i))
                            progressed = true;
                    }
                    catch (...)
                    {
                    }
                }
            }

            if (progressed)
                cv.notify_all();
            else
                waitFor(std::chrono::microseconds(500));
        }
    }

    void runPoolWorker()
    {
        while (!stop.load(std::memory_order_acquire))
        {
            size_t index = 0;
            {
                std::unique_lock<std::mutex> lock(workMutex);
                workCv.wait(lock, [this]() {
                    return stop.load(std::memory_order_acquire) || !workQueue.empty();
                });
                if (stop.load(std::memory_order_acquire) && workQueue.empty())
                    break;
                index = workQueue.front();
                workQueue.pop_front();
            }

            try
            {
                if (stages->step)
                    stages->step(index);
            }
            catch (...)
            {
            }

            {
                std::lock_guard<std::mutex> lock(workMutex);
                if (index < busy.size())
                    busy[index] = 0;
                workCv.notify_all();
            }

            cv.notify_all();
        }
    }
};

graph_executor::graph_executor()
    : m_impl(new Impl())
{
}

graph_executor::~graph_executor()
{
    stop();
}

void graph_executor::setConfig(const Config& config)
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    if (!m_impl->running.load(std::memory_order_acquire))
        m_impl->config = config;
}

graph_executor::Config graph_executor::config() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->config;
}

bool graph_executor::start(Task videoLoop, Task audioLoop, std::vector<SourceTask> sources,
                           StageSet stages, std::string* error)
{
    std::unique_lock<std::mutex> lock(m_impl->mutex);

    if (m_impl->running.load(std::memory_order_acquire))
    {
        if (error != nullptr)
            *error = "executor already running";
        return false;
    }

    m_impl->stop.store(false, std::memory_order_release);
    m_impl->stopSources.store(false, std::memory_order_release);
    m_impl->running.store(true, std::memory_order_release);
    m_impl->threads.clear();
    m_impl->sourceThreads = 0;
    {
        std::lock_guard<std::mutex> warningLock(m_impl->warningMutex);
        m_impl->warnings.clear();
    }

    m_impl->stages = std::make_shared<StageSet>(std::move(stages));

    const Config config = m_impl->config;
    auto spawn = [this](std::function<void()> function, const ThreadOptions& options) {
        m_impl->threads.emplace_back(
            [this, function = std::move(function), options]() {
                m_impl->applyThreadOptions(options);
                function();
            });
    };
    auto spawnSource = [this](std::function<void()> function, const ThreadOptions& options) {
        m_impl->sourceThreadsVec.emplace_back(
            [this, function = std::move(function), options]() {
                m_impl->applyThreadOptions(options);
                function();
            });
    };

    try
    {
        switch (config.profile)
        {
        case Profile::Serial:
        {
            if (videoLoop)
                spawn(std::move(videoLoop), config.video);
            if (audioLoop)
                spawn(std::move(audioLoop), config.audio);

            size_t sourceIndex = 0;
            for (SourceTask& source : sources)
            {
                if (!source.dedicated)
                    continue;
                SourceTask task = std::move(source);
                ThreadOptions options = config.source;
                if (task.cpu >= 0)
                    options.cpu = task.cpu;
                else if (options.cpu >= 0)
                    options.cpu += static_cast<int>(sourceIndex);
                spawnSource([this, task = std::move(task)]() mutable {
                    m_impl->runSource(std::move(task));
                }, options);
                ++sourceIndex;
                ++m_impl->sourceThreads;
            }
            break;
        }

        case Profile::Inline:
        {
            spawn([this]() { m_impl->runInline(); }, config.video);
            break;
        }

        case Profile::PerStage:
        {
            for (size_t i = 0; i < m_impl->stages->nodeCount; ++i)
            {
                const bool isSource = i < m_impl->stages->isSource.size()
                                      && m_impl->stages->isSource[i] != 0;
                ThreadOptions options = isSource ? config.source : config.pool;
                if (options.cpu >= 0)
                    options.cpu += static_cast<int>(i);
                if (isSource)
                    spawnSource([this, i]() { m_impl->runStage(i); }, options);
                else
                    spawn([this, i]() { m_impl->runStage(i); }, options);
            }
            break;
        }

        case Profile::Pool:
        {
            // 阻塞源/所有源都由独立 worker 产帧，避免占满线程池
            size_t sourceIndex = 0;
            for (SourceTask& source : sources)
            {
                SourceTask task = std::move(source);
                ThreadOptions options = config.source;
                if (task.cpu >= 0)
                    options.cpu = task.cpu;
                else if (options.cpu >= 0)
                    options.cpu += static_cast<int>(sourceIndex);
                spawnSource([this, task = std::move(task)]() mutable {
                    m_impl->runSource(std::move(task));
                }, options);
                ++sourceIndex;
                ++m_impl->sourceThreads;
            }

            m_impl->poolWorkers = config.poolThreads > 0
                                      ? config.poolThreads
                                      : std::max<size_t>(2, std::thread::hardware_concurrency() / 2);
            m_impl->busy.assign(m_impl->stages->nodeCount, 0);
            m_impl->workQueue.clear();

            ThreadOptions schedulerOptions = config.pool;
            schedulerOptions.cpu = -1;
            spawn([this]() { m_impl->runPoolScheduler(); }, schedulerOptions);
            for (size_t i = 0; i < m_impl->poolWorkers; ++i)
            {
                ThreadOptions options = config.pool;
                if (options.cpu >= 0)
                    options.cpu += static_cast<int>(i);
                spawn([this]() { m_impl->runPoolWorker(); }, options);
            }
            break;
        }
        }
    }
    catch (const std::exception& exception)
    {
        lock.unlock();
        stop();
        if (error != nullptr)
            *error = std::string("executor thread creation failed: ") + exception.what();
        return false;
    }
    catch (...)
    {
        lock.unlock();
        stop();
        if (error != nullptr)
            *error = "executor thread creation failed";
        return false;
    }

    if (error != nullptr)
        error->clear();
    return true;
}

void graph_executor::stop()
{
    std::vector<std::thread> threads;
    std::vector<std::thread> sourceThreads;

    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        if (!m_impl->running.load(std::memory_order_acquire) && m_impl->threads.empty()
            && m_impl->sourceThreadsVec.empty())
        {
            return;
        }

        m_impl->stop.store(true, std::memory_order_release);
        m_impl->cv.notify_all();
        m_impl->workCv.notify_all();
        threads.swap(m_impl->threads);
    }

    // 阶段一：停消费端（媒体/池/stage），等待它们退出。
    for (std::thread& thread : threads)
    {
        if (thread.joinable())
            thread.join();
    }

    // 阶段二：消费端已停，再让 source worker 停止并销毁采集后端。
    {
        std::lock_guard<std::mutex> lock(m_impl->mutex);
        m_impl->stopSources.store(true, std::memory_order_release);
        m_impl->cv.notify_all();
        sourceThreads.swap(m_impl->sourceThreadsVec);
        m_impl->sourceThreads = 0;
    }
    for (std::thread& thread : sourceThreads)
    {
        if (thread.joinable())
            thread.join();
    }

    {
        std::lock_guard<std::mutex> lock(m_impl->workMutex);
        m_impl->workQueue.clear();
        m_impl->busy.clear();
    }
    m_impl->running.store(false, std::memory_order_release);
}

bool graph_executor::isRunning() const
{
    return m_impl->running.load(std::memory_order_acquire);
}

void graph_executor::wake()
{
    m_impl->wakeGeneration.fetch_add(1, std::memory_order_release);
    m_impl->cv.notify_all();
    m_impl->workCv.notify_all();
}

uint64_t graph_executor::wakeGeneration() const
{
    return m_impl->wakeGeneration.load(std::memory_order_acquire);
}

size_t graph_executor::threadCount() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->threads.size() + m_impl->sourceThreadsVec.size();
}

size_t graph_executor::sourceThreadCount() const
{
    std::lock_guard<std::mutex> lock(m_impl->mutex);
    return m_impl->sourceThreads;
}

std::vector<std::string> graph_executor::warnings() const
{
    std::lock_guard<std::mutex> lock(m_impl->warningMutex);
    return m_impl->warnings;
}

} // namespace zMedia
