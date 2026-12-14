/*
 * @file    mediafilter.h
 * @brief   音视频处理节点模板。
 *
 * 设计要点
 * ---------------------------------------------------------------------------
 * 1. 一个 mediafilter<T> 对象就是一个处理节点（例如：缩放、旋转、增益、混音、
 *    像素格式转换……）。T 是该节点处理的数据帧类型：
 *        mediafilter<VideoData>   —— 视频节点
 *        mediafilter<AudioData>   —— 音频节点
 *    因为 VideoData/AudioData 同时容纳「码流帧 + 原始帧」
 *    （mediadata_tpl<CodecData, RawData>），解码、编码类节点也可以用同一个
 *    模板表达，不需要为输入/输出定义两套类型。
 *
 * 2. 节点内部【不创建任何线程】，也不做任何定时驱动。节点只提供三组接口：
 *      - push()    外部把待处理的帧放进输入队列（不阻塞，满了返回 MF_ERR_BUSY）
 *      - process() 外部在【自己的线程】里驱动节点处理，执行 onProcess()
 *      - pull()    外部把处理完的帧取走（不阻塞，空了返回 false）
 *    因此「什么时候处理、在哪个线程处理、处理多少」完全由外部决定，
 *    节点本身是纯被动的、可预测的、易测试的。
 *
 * 3. 子类只需要实现 onProcess()（默认实现是原样透传）：
 *        int onProcess(frame_ptr in, output_sink& out);
 *    - in  是本次处理的帧，所有权已经转移到节点（输入队列的引用已被移出），
 *          因此可以原地修改后 out.emit(std::move(in)) 返回，避免额外拷贝；
 *    - out 是输出端口，可以 emit 0 帧（丢帧）、1 帧或 N 帧（如插帧、分轨）；
 *    - 返回 MF_SUCCESS 表示这一帧处理完成；返回其它值表示处理失败，
 *      该帧被丢弃并计入统计。
 *
 * 4. 背压：
 *    - 输入队列是硬上限，满了 push() 返回 MF_ERR_BUSY，由上游降速或重试；
 *    - 输出队列是软上限：达到 outputCapacity() 后 process() 暂停从输入队列取帧，
 *      已经产生的帧不会丢。因此单帧扇出多帧（1:N）的节点也不会丢数据。
 *
 * 5. 线程模型：
 *    - 队列由内部 mutex 保护，push()/pull() 可以和 process() 并发调用；
 *    - 同一个节点实例同一时刻只允许一个线程执行 process()（单消费者），
 *      若并发调用，后到的 process() 直接返回 0，不报错。
 *
 * 使用示例
 * ---------------------------------------------------------------------------
 *      auto gain = std::make_shared<AudioGainFilter>(0.5f);
 *      gain->push(frame);           // 生产者线程
 *      gain->process(1);            // 消费者线程
 *      AudioData::SPtr out;
 *      if (gain->pull(out)) { ... } // 消费者线程
 */
#pragma once
#ifndef MEDIAFILTER2_FILTER_MEDIAFILTER_H_
#define MEDIAFILTER2_FILTER_MEDIAFILTER_H_

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "mediafilter2/filter/filter_result.h"
#include "mediafilter2/lockfree/latest_slot.h"
#include "mediafilter2/lockfree/mpmc_ring.h"
#include "mediafilter2/lockfree/spsc_ring.h"

namespace zMedia
{

template <typename T>
class mediafilter
{
public:
    using frame_type  = T;
    using frame_ptr   = typename T::SPtr;
    using self_type   = mediafilter<T>;
    using frame_list  = std::vector<frame_ptr>;

    static constexpr size_t kDefaultInputCapacity  = 8;
    static constexpr size_t kDefaultOutputCapacity = 8;

    /// 运行统计，可通过 statistics() 获取快照
    struct statistics
    {
        uint64_t inputFrames     = 0;  ///< 成功进入输入队列的帧数
        uint64_t rejectedFrames  = 0;  ///< 因输入队列满被拒绝的帧数
        uint64_t processedFrames = 0;  ///< 从输入队列取出并交给 onProcess 的帧数
        uint64_t outputFrames    = 0;  ///< 通过 emit 进入输出队列的帧数
        uint64_t failedFrames    = 0;  ///< onProcess / onProduce 返回失败的次数
        uint64_t droppedFrames   = 0;  ///< flush 时丢弃的帧数
        uint64_t produceCalls    = 0;  ///< produce() 被调用的次数（源节点）
    };

    explicit mediafilter(std::string id = std::string(),
                         size_t inputCapacity  = kDefaultInputCapacity,
                         size_t outputCapacity = kDefaultOutputCapacity)
        : m_id(std::move(id))
        , m_inputCapacity(inputCapacity == 0 ? 1 : inputCapacity)
        , m_outputCapacity(outputCapacity == 0 ? 1 : outputCapacity)
    {
    }

    virtual ~mediafilter() = default;

    mediafilter(const mediafilter&) = delete;
    mediafilter& operator=(const mediafilter&) = delete;

    /// 节点的标识，仅用于日志/调试
    const std::string& id() const noexcept { return m_id; }

    // ======================= 输入侧 =======================

    /**
     * @brief 把一帧数据放入输入队列。不会阻塞，也不会触发处理。
     * @return MF_SUCCESS 入队成功；MF_ERR_BUSY 输入队列已满；MF_ERR_INVALID_ARG 空帧
     */
    int push(const frame_ptr& frame) { return pushFrame(frame); }
    int push(frame_ptr&& frame) { return pushFrame(std::move(frame)); }

    /// 批量入队，返回成功入队的帧数
    size_t push(const frame_list& frames)
    {
        size_t accepted = 0;
        for (const auto& frame : frames)
        {
            if (push(frame) != MF_SUCCESS)
                break;
            ++accepted;
        }
        return accepted;
    }

    size_t inputCount() const
    {
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Spsc)
            return m_inputSpsc ? m_inputSpsc->size() : 0;
        if (backend == QueueBackend::Latest)
            return (m_inputLatest && m_inputLatest->hasNew()) ? 1 : 0;
        if (backend == QueueBackend::Mpmc)
            return m_inputMpmc ? m_inputMpmc->size() : 0;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_input.size();
    }

    size_t inputCapacity() const
    {
        return m_inputCapacity.load(std::memory_order_relaxed);
    }

    /// 设置输入队列上限（不会丢弃已有帧；SPSC 启用后不可 resize）
    void setInputCapacity(size_t capacity)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_backend.load(std::memory_order_relaxed) != QueueBackend::Mutex)
            return;
        m_inputCapacity.store(capacity == 0 ? 1 : capacity, std::memory_order_relaxed);
    }

    bool inputFull() const { return inputCount() >= inputCapacity(); }

    /// 队列满时的策略（输入/输出共用）
    void setQueuePolicy(QueuePolicy policy)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        const QueueBackend backend = m_backend.load(std::memory_order_relaxed);
        if (backend == QueueBackend::Spsc && policy == QueuePolicy::DropOldest)
            return;  // SPSC FIFO 无法安全丢弃最旧帧
        if (backend == QueueBackend::Latest && policy != QueuePolicy::DropOldest)
            return;  // LatestSlot 只表达 drop-oldest
        if (backend == QueueBackend::Mpmc && policy == QueuePolicy::DropOldest)
            return;  // MPMC FIFO 不表达 drop-oldest
        m_queuePolicy.store(policy, std::memory_order_relaxed);
    }

    QueuePolicy queuePolicy() const
    {
        return m_queuePolicy.load(std::memory_order_relaxed);
    }

    /// 切换队列后端；SPSC 必须在 start 前、队列为空时设置。
    /// DropOldest 不能用纯 SPSC FIFO 表达，返回 false。
    bool setQueueBackend(QueueBackend backend)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (backend == m_backend.load(std::memory_order_relaxed))
            return true;

        if (backend == QueueBackend::Spsc)
        {
            if (m_queuePolicy.load(std::memory_order_relaxed) == QueuePolicy::DropOldest)
                return false;
            if (!m_input.empty() || !m_output.empty())
                return false;

            m_inputLatest.reset();
            m_outputLatest.reset();
            m_inputSpsc.reset(new spsc_ring<frame_ptr>(m_inputCapacity.load()));
            m_outputSpsc.reset(new spsc_ring<frame_ptr>(m_outputCapacity.load()));
            m_backend.store(QueueBackend::Spsc, std::memory_order_release);
            return true;
        }

        if (backend == QueueBackend::Latest)
        {
            if (m_queuePolicy.load(std::memory_order_relaxed) != QueuePolicy::DropOldest)
                return false;
            if (!m_input.empty() || !m_output.empty())
                return false;

            m_inputSpsc.reset();
            m_outputSpsc.reset();
            m_inputMpmc.reset();
            m_outputMpmc.reset();
            m_inputLatest.reset(new latest_slot<frame_ptr>());
            m_outputLatest.reset(new latest_slot<frame_ptr>());
            m_backend.store(QueueBackend::Latest, std::memory_order_release);
            return true;
        }

        if (backend == QueueBackend::Mpmc)
        {
            if (m_queuePolicy.load(std::memory_order_relaxed) == QueuePolicy::DropOldest)
                return false;
            if (!m_input.empty() || !m_output.empty())
                return false;

            m_inputSpsc.reset();
            m_outputSpsc.reset();
            m_inputLatest.reset();
            m_outputLatest.reset();
            m_inputMpmc.reset(new mpmc_ring<frame_ptr>(m_inputCapacity.load()));
            m_outputMpmc.reset(new mpmc_ring<frame_ptr>(m_outputCapacity.load()));
            m_backend.store(QueueBackend::Mpmc, std::memory_order_release);
            return true;
        }

        m_backend.store(QueueBackend::Mutex, std::memory_order_release);
        m_inputSpsc.reset();
        m_outputSpsc.reset();
        m_inputMpmc.reset();
        m_outputMpmc.reset();
        m_inputLatest.reset();
        m_outputLatest.reset();
        return true;
    }

    QueueBackend queueBackend() const
    {
        return m_backend.load(std::memory_order_acquire);
    }

    // ======================= 处理 =======================

    /**
     * @brief 在调用者线程中处理至多 maxFrames 帧输入数据。
     *
     *        每处理一帧都会调用一次 onProcess()，处理结果由子类通过
     *        output_sink::emit() 放入输出队列。
     *
     *        当输入队列为空、输出队列达到软上限、或已有其它线程正在
     *        process() 时，函数会提前返回。
     *
     * @return 本次实际处理的输入帧数
     */
    size_t process(size_t maxFrames = 1)
    {
        if (maxFrames == 0)
            return 0;

        // 保证同一节点只有一个消费者线程在处理
        if (m_processing.exchange(true, std::memory_order_acq_rel))
            return 0;

        struct ProcessingGuard
        {
            std::atomic<bool>& flag;
            ~ProcessingGuard() { flag.store(false, std::memory_order_release); }
        } guard{m_processing};

        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        const bool spsc = backend == QueueBackend::Spsc;
        const bool latest = backend == QueueBackend::Latest;
        const bool mpmc = backend == QueueBackend::Mpmc;
        const size_t outputCap = m_outputCapacity.load(std::memory_order_relaxed);

        size_t processed = 0;
        for (; processed < maxFrames; ++processed)
        {
            frame_ptr input;
            if (latest)
            {
                if (!m_inputLatest || !m_inputLatest->take(input))
                    break;
            }
            else if (mpmc)
            {
                if (!m_inputMpmc || m_inputMpmc->size() == 0)
                    break;
                if (m_outputMpmc && m_outputMpmc->size() >= outputCap)
                    break;
                if (!m_inputMpmc->try_pop(input))
                    break;
            }
            else if (spsc)
            {
                if (!m_inputSpsc || m_inputSpsc->size() == 0)
                    break;
                // 输出队列达到软上限，暂停取输入，形成背压
                if (m_outputSpsc && m_outputSpsc->size() >= outputCap)
                    break;
                if (!m_inputSpsc->try_pop(input))
                    break;
            }
            else
            {
                std::lock_guard<std::mutex> lock(m_mutex);
                if (m_input.empty())
                    break;
                if (m_output.size() >= outputCap)
                    break;
                input = std::move(m_input.front());
                m_input.pop_front();
            }

            output_sink sink(*this);
            int result = MF_SUCCESS;
            try
            {
                result = onProcess(std::move(input), sink);
            }
            catch (...)
            {
                result = MF_ERR_UNKNOWN;
            }

            m_processedFrames.fetch_add(1, std::memory_order_relaxed);
            if (result != MF_SUCCESS)
                m_failedFrames.fetch_add(1, std::memory_order_relaxed);
        }
        return processed;
    }

    /**
     * @brief 处理一帧。
     * @return MF_SUCCESS 处理成功；MF_ERR_EMPTY 没有待处理数据；MF_ERR_BUSY 正被占用
     */
    int processOnce()
    {
        if (process(1) > 0)
            return MF_SUCCESS;
        if (isProcessing())
            return MF_ERR_BUSY;
        return MF_ERR_EMPTY;
    }

    bool isProcessing() const { return m_processing.load(std::memory_order_acquire); }

    /**
     * @brief Graph-owned 路径：直接处理一帧，输出写入 out，不经过节点内部队列。
     *
     *        这是把队列所有权上移到 Graph 的前置 API；调用者负责边队列、
     *        背压和 EOS。节点本身不再 push/process/pull。
     */
    int processFrame(frame_ptr in, frame_list& out)
    {
        if (!in)
            return MF_ERR_INVALID_ARG;
        if (m_processing.exchange(true, std::memory_order_acq_rel))
            return MF_ERR_BUSY;

        struct ProcessingGuard
        {
            std::atomic<bool>& flag;
            ~ProcessingGuard() { flag.store(false, std::memory_order_release); }
        } guard{m_processing};

        m_directOutput = &out;
        struct DirectGuard
        {
            frame_list*& target;
            ~DirectGuard() { target = nullptr; }
        } directGuard{m_directOutput};

        output_sink sink(*this);
        int result = MF_SUCCESS;
        try
        {
            result = onProcess(std::move(in), sink);
        }
        catch (...)
        {
            result = MF_ERR_UNKNOWN;
        }

        m_processedFrames.fetch_add(1, std::memory_order_relaxed);
        if (result != MF_SUCCESS)
            m_failedFrames.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    /**
     * @brief Graph-owned 路径：源节点直接产帧到 out，不经过节点输出队列。
     */
    int produceFrame(frame_list& out)
    {
        if (!isSource())
            return MF_ERR_UNSUPPORTED;
        if (m_processing.exchange(true, std::memory_order_acq_rel))
            return MF_ERR_BUSY;

        struct ProcessingGuard
        {
            std::atomic<bool>& flag;
            ~ProcessingGuard() { flag.store(false, std::memory_order_release); }
        } guard{m_processing};

        m_directOutput = &out;
        struct DirectGuard
        {
            frame_list*& target;
            ~DirectGuard() { target = nullptr; }
        } directGuard{m_directOutput};

        output_sink sink(*this);
        int result = MF_SUCCESS;
        try
        {
            result = onProduce(sink);
        }
        catch (...)
        {
            result = MF_ERR_UNKNOWN;
        }

        m_produceCalls.fetch_add(1, std::memory_order_relaxed);
        if (result == MF_SUCCESS && out.empty())
            result = MF_ERR_EMPTY;
        if (result != MF_SUCCESS && result != MF_ERR_EMPTY)
            m_failedFrames.fetch_add(1, std::memory_order_relaxed);
        return result;
    }

    // ======================= 生命周期（由 Graph 调用） =======================

    /// 由 Graph 在启动时调用；需要资源的节点（异步采集等）重载 onStart()
    void startNode() { onStart(); }

    /// 由 Graph 在停止时调用；需要资源的节点重载 onStop()
    void stopNode() { onStop(); }

    // ======================= 源节点（自产帧） =======================

    /**
     * @brief 本节点是否为「源节点」：不依赖输入，由图/外部周期性驱动它产帧。
     *        典型例子：屏幕采集、摄像头采集、音频采集、测试信号源。
     *        默认返回 false。
     */
    virtual bool isSource() const { return false; }

    /**
     * @brief 该源节点是否需要 Executor 提供独立 worker 线程。
     *
     *        屏幕采集/摄像头等阻塞式源返回 true：Executor 为每个这样的节点
     *        启动一个 worker，按 sourceFps() 调用 produce()，节点内部不再
     *        创建线程。测试图案等非阻塞源返回 false，由媒体驱动线程内联产帧。
     */
    virtual bool needsDedicatedWorker() const { return false; }

    /// 源节点的产帧节奏（仅 needsDedicatedWorker()==true 时由 Executor 使用）
    virtual int sourceFps() const { return 30; }

    /// 源是否已经自然结束（达到帧数上限/文件 EOS）；Graph 用它判断 EOS
    virtual bool sourceEnded() const { return false; }

    /**
     * @brief 驱动源节点生产一帧。
     *
     *        由 Graph 的驱动线程周期性调用；源节点可在内部按自己的节奏
     *        （例如采集帧率）决定本次是否产帧：
     *          - MF_SUCCESS   本次产出了至少 1 帧（已通过 out.emit() 输出）
     *          - MF_ERR_EMPTY 当前没有可产出的帧（例如帧间隔未到 / 已达到帧数上限）
     *          - MF_ERR_BUSY  输出队列已满，调用者稍后重试
     *          - 其它值        失败
     *
     * @return 见上
     */
    int produce()
    {
        if (!isSource())
            return MF_ERR_UNSUPPORTED;

        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        const bool spsc = backend == QueueBackend::Spsc;
        const bool latest = backend == QueueBackend::Latest;
        const bool mpmc = backend == QueueBackend::Mpmc;
        const QueuePolicy policy = m_queuePolicy.load(std::memory_order_relaxed);
        const size_t outputCap = m_outputCapacity.load(std::memory_order_relaxed);

        if (latest)
        {
            // LatestSlot 永远覆盖旧值，不存在输出满。
        }
        else if (mpmc)
        {
            if (m_outputMpmc && m_outputMpmc->size() >= outputCap)
            {
                if (policy == QueuePolicy::DropNewest)
                    m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
        }
        else if (spsc)
        {
            if (m_outputSpsc && m_outputSpsc->size() >= outputCap)
            {
                if (policy == QueuePolicy::DropNewest)
                    m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
        }
        else
        {
            // 源输出也受软上限约束；根据 QueuePolicy 决定阻塞/丢旧/丢新。
            std::lock_guard<std::mutex> lock(m_mutex);
            if (m_output.size() >= outputCap)
            {
                if (policy == QueuePolicy::DropOldest)
                {
                    m_output.pop_front();
                    m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                }
                else
                {
                    if (policy == QueuePolicy::DropNewest)
                        m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                    return MF_ERR_BUSY;
                }
            }
        }

        if (m_processing.exchange(true, std::memory_order_acq_rel))
            return MF_ERR_BUSY;

        struct ProduceGuard
        {
            std::atomic<bool>& flag;
            ~ProduceGuard() { flag.store(false, std::memory_order_release); }
        } guard{m_processing};

        output_sink sink(*this);
        const uint64_t outputBefore = m_outputFrames.load(std::memory_order_relaxed);

        int result = MF_SUCCESS;
        try
        {
            result = onProduce(sink);
        }
        catch (...)
        {
            result = MF_ERR_UNKNOWN;
        }

        m_produceCalls.fetch_add(1, std::memory_order_relaxed);
        const bool emitted =
            m_outputFrames.load(std::memory_order_relaxed) > outputBefore;
        if (result == MF_SUCCESS && !emitted)
            result = MF_ERR_EMPTY;   // 声称成功但没产出，按「本次无帧」处理
        if (result != MF_SUCCESS && result != MF_ERR_EMPTY)
            m_failedFrames.fetch_add(1, std::memory_order_relaxed);

        return result;
    }

    // ======================= 输出侧 =======================

    /// 取出一帧处理结果，不会阻塞
    bool pull(frame_ptr& out)
    {
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Spsc)
            return m_outputSpsc && m_outputSpsc->try_pop(out);
        if (backend == QueueBackend::Latest)
            return m_outputLatest && m_outputLatest->take(out);
        if (backend == QueueBackend::Mpmc)
            return m_outputMpmc && m_outputMpmc->try_pop(out);

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_output.empty())
            return false;
        out = std::move(m_output.front());
        m_output.pop_front();
        return true;
    }

    /// 取出至多 maxCount 帧处理结果，返回取出的帧数
    size_t pull(frame_list& out, size_t maxCount = static_cast<size_t>(-1))
    {
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Spsc)
        {
            size_t count = 0;
            frame_ptr value;
            while (count < maxCount && m_outputSpsc->try_pop(value))
            {
                out.push_back(std::move(value));
                ++count;
            }
            return count;
        }
        if (backend == QueueBackend::Latest)
        {
            frame_ptr value;
            if (maxCount > 0 && m_outputLatest && m_outputLatest->take(value))
            {
                out.push_back(std::move(value));
                return 1;
            }
            return 0;
        }
        if (backend == QueueBackend::Mpmc)
        {
            size_t count = 0;
            frame_ptr value;
            while (count < maxCount && m_outputMpmc && m_outputMpmc->try_pop(value))
            {
                out.push_back(std::move(value));
                ++count;
            }
            return count;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        size_t count = 0;
        while (count < maxCount && !m_output.empty())
        {
            out.push_back(std::move(m_output.front()));
            m_output.pop_front();
            ++count;
        }
        return count;
    }

    /// 取出全部处理结果
    size_t pullAll(frame_list& out) { return pull(out, static_cast<size_t>(-1)); }

    size_t outputCount() const
    {
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Spsc)
            return m_outputSpsc ? m_outputSpsc->size() : 0;
        if (backend == QueueBackend::Latest)
            return (m_outputLatest && m_outputLatest->hasNew()) ? 1 : 0;
        if (backend == QueueBackend::Mpmc)
            return m_outputMpmc ? m_outputMpmc->size() : 0;
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_output.size();
    }

    size_t outputCapacity() const
    {
        return m_outputCapacity.load(std::memory_order_relaxed);
    }

    void setOutputCapacity(size_t capacity)
    {
        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_backend.load(std::memory_order_relaxed) != QueueBackend::Mutex)
            return;
        m_outputCapacity.store(capacity == 0 ? 1 : capacity, std::memory_order_relaxed);
    }

    bool outputFull() const { return outputCount() >= outputCapacity(); }

    // ======================= 状态 / 控制 =======================

    /**
     * @brief 丢弃输入队列与输出队列中的所有帧，并回调 onFlush()。
     * @return 被丢弃的帧数
     */
    size_t flush()
    {
        size_t dropped = 0;
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Latest)
        {
            frame_ptr value;
            while (m_inputLatest && m_inputLatest->take(value))
                ++dropped;
            while (m_outputLatest && m_outputLatest->take(value))
                ++dropped;
        }
        else if (backend == QueueBackend::Mpmc)
        {
            dropped = (m_inputMpmc ? m_inputMpmc->size() : 0)
                      + (m_outputMpmc ? m_outputMpmc->size() : 0);
            if (m_inputMpmc)
                m_inputMpmc->clear();
            if (m_outputMpmc)
                m_outputMpmc->clear();
        }
        else if (backend == QueueBackend::Spsc)
        {
            dropped = (m_inputSpsc ? m_inputSpsc->size() : 0)
                      + (m_outputSpsc ? m_outputSpsc->size() : 0);
            if (m_inputSpsc)
                m_inputSpsc->clear();
            if (m_outputSpsc)
                m_outputSpsc->clear();
        }
        else
        {
            std::lock_guard<std::mutex> lock(m_mutex);
            dropped = m_input.size() + m_output.size();
            m_input.clear();
            m_output.clear();
        }
        m_droppedFrames.fetch_add(dropped, std::memory_order_relaxed);
        onFlush();
        return dropped;
    }

    /// 节点是否空闲（无待处理、无待取走、未在处理）
    bool idle() const
    {
        if (isProcessing())
            return false;
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Spsc)
        {
            return (!m_inputSpsc || m_inputSpsc->empty())
                   && (!m_outputSpsc || m_outputSpsc->empty());
        }
        if (backend == QueueBackend::Latest)
        {
            return (!m_inputLatest || !m_inputLatest->hasNew())
                   && (!m_outputLatest || !m_outputLatest->hasNew());
        }
        if (backend == QueueBackend::Mpmc)
        {
            return (!m_inputMpmc || m_inputMpmc->empty())
                   && (!m_outputMpmc || m_outputMpmc->empty());
        }
        std::lock_guard<std::mutex> lock(m_mutex);
        return m_input.empty() && m_output.empty();
    }

    statistics stats() const
    {
        statistics snapshot;
        snapshot.inputFrames = m_inputFrames.load(std::memory_order_relaxed);
        snapshot.rejectedFrames = m_rejectedFrames.load(std::memory_order_relaxed);
        snapshot.processedFrames = m_processedFrames.load(std::memory_order_relaxed);
        snapshot.outputFrames = m_outputFrames.load(std::memory_order_relaxed);
        snapshot.failedFrames = m_failedFrames.load(std::memory_order_relaxed);
        snapshot.droppedFrames = m_droppedFrames.load(std::memory_order_relaxed);
        snapshot.produceCalls = m_produceCalls.load(std::memory_order_relaxed);
        return snapshot;
    }

    void resetStats()
    {
        m_inputFrames.store(0, std::memory_order_relaxed);
        m_rejectedFrames.store(0, std::memory_order_relaxed);
        m_processedFrames.store(0, std::memory_order_relaxed);
        m_outputFrames.store(0, std::memory_order_relaxed);
        m_failedFrames.store(0, std::memory_order_relaxed);
        m_droppedFrames.store(0, std::memory_order_relaxed);
        m_produceCalls.store(0, std::memory_order_relaxed);
    }

    /// 丢弃所有缓存并清空统计
    void reset()
    {
        flush();
        resetStats();
    }

protected:
    /**
     * @brief 输出端口，由 onProcess() 使用。
     */
    class output_sink
    {
    public:
        /// 输出一帧。emit 不会阻塞，也不会因为输出队列达到软上限而丢弃。
        /// 传左值时为共享引用（1:N 扇出），传右值时转移所有权（零拷贝）。
        int emit(frame_ptr frame)
        {
            if (m_filter.m_directOutput != nullptr)
            {
                if (!frame)
                    return MF_ERR_INVALID_ARG;
                m_filter.m_directOutput->push_back(std::move(frame));
                m_filter.m_outputFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_SUCCESS;
            }
            return m_filter.appendOutput(std::move(frame));
        }

        size_t count() const
        {
            if (m_filter.m_directOutput != nullptr)
                return m_filter.m_directOutput->size();
            return m_filter.outputCount();
        }
        size_t capacity() const
        {
            if (m_filter.m_directOutput != nullptr)
                return std::numeric_limits<size_t>::max();
            return m_filter.outputCapacity();
        }
        bool full() const { return count() >= capacity(); }

    private:
        friend class mediafilter;

        explicit output_sink(mediafilter<T>& filter) : m_filter(filter) {}

        mediafilter<T>& m_filter;
    };

    /**
     * @brief 处理一帧数据。默认实现为原样透传；普通节点重载此函数。
     *
     * @param in  待处理的帧。所有权已转移到本节点，可原地修改后
     *            out.emit(std::move(in)) 返回，避免一次内存拷贝。
     *            若外部仍持有同一帧的引用（例如上游缓存了该帧），
     *            则应先克隆再修改。
     * @param out 输出端口，可 emit 0..N 帧
     * @return MF_SUCCESS 表示处理完成；其它值表示失败（该帧计入 failedFrames）
     */
    virtual int onProcess(frame_ptr in, output_sink& out)
    {
        return out.emit(std::move(in));
    }

    /**
     * @brief 源节点产帧接口，仅在 isSource() == true 时需要重载。
     *
     *        与 onProcess() 一样通过 out.emit() 输出帧；本次没有可产出的帧时
     *        返回 MF_ERR_EMPTY，图会稍后再驱动一次。
     */
    virtual int onProduce(output_sink& /*out*/) { return MF_ERR_UNSUPPORTED; }

    /// flush() 时回调，子类可重载以复位内部状态（默认为空）
    virtual void onFlush() {}

    /// Graph 启动时回调（默认空）；源节点在这里准备资源（不要再创建线程）
    virtual void onStart() {}

    /// Graph 停止时回调（默认空）；源节点在这里释放资源（由 Executor worker 或 Graph 调用）
    virtual void onStop() {}

private:
    int pushFrame(const frame_ptr& frame)
    {
        if (!frame)
            return MF_ERR_INVALID_ARG;
        frame_ptr copy = frame;
        return enqueueInput(std::move(copy));
    }

    int pushFrame(frame_ptr&& frame)
    {
        if (!frame)
            return MF_ERR_INVALID_ARG;
        return enqueueInput(std::move(frame));
    }

    int enqueueInput(frame_ptr frame)
    {
        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        const bool spsc = backend == QueueBackend::Spsc;
        const size_t capacity = m_inputCapacity.load(std::memory_order_relaxed);
        const QueuePolicy policy = m_queuePolicy.load(std::memory_order_relaxed);

        if (backend == QueueBackend::Latest)
        {
            const bool dropped = m_inputLatest->publish(std::move(frame));
            m_inputFrames.fetch_add(1, std::memory_order_relaxed);
            if (dropped)
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        if (backend == QueueBackend::Mpmc)
        {
            if (m_inputMpmc->size() >= capacity)
            {
                if (policy == QueuePolicy::DropNewest)
                {
                    m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                    return MF_SUCCESS;
                }
                m_rejectedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
            if (!m_inputMpmc->try_push(std::move(frame)))
            {
                m_rejectedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
            m_inputFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        if (spsc)
        {
            if (m_inputSpsc->size() >= capacity)
            {
                if (policy == QueuePolicy::DropNewest)
                {
                    m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                    return MF_SUCCESS;
                }
                m_rejectedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }

            if (!m_inputSpsc->try_push(std::move(frame)))
            {
                m_rejectedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
            m_inputFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        if (m_input.size() >= capacity)
        {
            if (policy == QueuePolicy::DropOldest)
            {
                m_input.pop_front();
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            }
            else if (policy == QueuePolicy::DropNewest)
            {
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_SUCCESS;
            }
            else
            {
                m_rejectedFrames.fetch_add(1, std::memory_order_relaxed);
                return MF_ERR_BUSY;
            }
        }
        m_input.push_back(std::move(frame));
        m_inputFrames.fetch_add(1, std::memory_order_relaxed);
        return MF_SUCCESS;
    }

    int appendOutput(frame_ptr frame)
    {
        if (!frame)
            return MF_ERR_INVALID_ARG;

        const QueueBackend backend = m_backend.load(std::memory_order_acquire);
        if (backend == QueueBackend::Latest)
        {
            const bool dropped = m_outputLatest->publish(std::move(frame));
            m_outputFrames.fetch_add(1, std::memory_order_relaxed);
            if (dropped)
                m_droppedFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        if (backend == QueueBackend::Spsc)
        {
            // 输出端由节点唯一生产者写入；容量由 process/produce 预检查。
            if (!m_outputSpsc->try_push(std::move(frame)))
                return MF_ERR_BUSY;
            m_outputFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }
        if (backend == QueueBackend::Mpmc)
        {
            if (!m_outputMpmc->try_push(std::move(frame)))
                return MF_ERR_BUSY;
            m_outputFrames.fetch_add(1, std::memory_order_relaxed);
            return MF_SUCCESS;
        }

        std::lock_guard<std::mutex> lock(m_mutex);
        m_output.push_back(std::move(frame));
        m_outputFrames.fetch_add(1, std::memory_order_relaxed);
        return MF_SUCCESS;
    }

private:
    const std::string m_id;

    mutable std::mutex m_mutex;
    std::atomic<size_t> m_inputCapacity;
    std::atomic<size_t> m_outputCapacity;

    std::deque<frame_ptr> m_input;
    std::deque<frame_ptr> m_output;
    std::unique_ptr<spsc_ring<frame_ptr>> m_inputSpsc;
    std::unique_ptr<spsc_ring<frame_ptr>> m_outputSpsc;
    std::unique_ptr<latest_slot<frame_ptr>> m_inputLatest;
    std::unique_ptr<latest_slot<frame_ptr>> m_outputLatest;
    std::unique_ptr<mpmc_ring<frame_ptr>> m_inputMpmc;
    std::unique_ptr<mpmc_ring<frame_ptr>> m_outputMpmc;
    std::atomic<QueueBackend> m_backend{QueueBackend::Mutex};
    std::atomic<QueuePolicy> m_queuePolicy{QueuePolicy::Block};

    std::atomic<bool> m_processing{false};
    frame_list* m_directOutput = nullptr;

    std::atomic<uint64_t> m_inputFrames{0};
    std::atomic<uint64_t> m_rejectedFrames{0};
    std::atomic<uint64_t> m_processedFrames{0};
    std::atomic<uint64_t> m_outputFrames{0};
    std::atomic<uint64_t> m_failedFrames{0};
    std::atomic<uint64_t> m_droppedFrames{0};
    std::atomic<uint64_t> m_produceCalls{0};
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTER_MEDIAFILTER_H_
