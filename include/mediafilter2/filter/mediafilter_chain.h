/*
 * @file    mediafilter_chain.h
 * @brief   把多个 mediafilter 串成一条链，并提供驱动接口。
 *
 *          mediafilter 本身没有线程，链也没有线程：调用者（解码线程、渲染线程、
 *          定时器……）决定何时调用 pump()/push()/pull()。典型的单线程驱动循环：
 *
 *              chain.push(frame);
 *              chain.pump();          // 让帧尽可能往后流动
 *              while (chain.pull(out)) { 消费输出 }
 *
 *          多线程场景：生产者线程负责 push()，消费者线程负责 pump() + pull()，
 *          帧在节点之间通过各自的队列传递。
 */
#pragma once
#ifndef MEDIAFILTER2_FILTER_MEDIAFILTER_CHAIN_H_
#define MEDIAFILTER2_FILTER_MEDIAFILTER_CHAIN_H_

#include <cstddef>
#include <memory>
#include <utility>
#include <vector>

#include "mediafilter2/filter/filter_result.h"
#include "mediafilter2/filter/mediafilter.h"

namespace zMedia
{

template <typename T>
class mediafilter_chain
{
public:
    using filter_type = mediafilter<T>;
    using filter_ptr  = std::shared_ptr<filter_type>;
    using frame_type  = T;
    using frame_ptr   = typename T::SPtr;
    using frame_list  = std::vector<frame_ptr>;

    mediafilter_chain() = default;

    /// 追加一个节点（不允许同一个对象重复加入）
    bool addFilter(const filter_ptr& filter)
    {
        if (!filter)
            return false;
        for (const auto& item : m_filters)
        {
            if (item.get() == filter.get())
                return false;
        }
        m_filters.push_back(filter);
        return true;
    }

    /// 移除一个节点
    bool removeFilter(const filter_ptr& filter)
    {
        if (!filter)
            return false;
        for (auto iter = m_filters.begin(); iter != m_filters.end(); ++iter)
        {
            if (iter->get() == filter.get())
            {
                m_filters.erase(iter);
                return true;
            }
        }
        return false;
    }

    void clearFilters() { m_filters.clear(); }

    bool empty() const { return m_filters.empty(); }
    size_t size() const { return m_filters.size(); }

    const filter_ptr& at(size_t index) const { return m_filters.at(index); }
    const std::vector<filter_ptr>& filters() const { return m_filters; }

    // ======================= 数据接口 =======================

    /// 把帧推入第一个节点
    int push(const frame_ptr& frame)
    {
        if (!frame)
            return MF_ERR_INVALID_ARG;
        if (m_filters.empty())
            return MF_ERR_EMPTY;
        return m_filters.front()->push(frame);
    }

    int push(frame_ptr&& frame)
    {
        if (!frame)
            return MF_ERR_INVALID_ARG;
        if (m_filters.empty())
            return MF_ERR_EMPTY;
        return m_filters.front()->push(std::move(frame));
    }

    /// 批量推入，返回成功推入的帧数
    size_t push(const frame_list& frames)
    {
        if (m_filters.empty())
            return 0;
        return m_filters.front()->push(frames);
    }

    /**
     * @brief 驱动整条链处理数据。
     *
     *        每一轮依次处理每个节点，并把节点的输出搬运到下一个节点的输入队列，
     *        重复若干轮直到没有任何节点能继续处理为止。
     *
     *        注意：本函数与 push()/pull() 一样不创建线程，并且假设链由单个
     *        驱动者使用（同一个 chain 不要被多个线程同时 pump）。
     *
     * @param maxRounds 最大轮数，0 表示不限制（直到没有进展）
     * @return 本次驱动实际处理的输入帧总数
     */
    size_t pump(size_t maxRounds = 0)
    {
        if (m_filters.empty())
            return 0;

        const size_t rounds = (maxRounds == 0) ? static_cast<size_t>(-1) : maxRounds;
        size_t total = 0;
        for (size_t round = 0; round < rounds; ++round)
        {
            bool progressed = false;
            for (size_t i = 0; i < m_filters.size(); ++i)
            {
                if (m_filters[i]->process(1) > 0)
                {
                    progressed = true;
                    ++total;
                }
                // 把本节点的产出交给下一个节点，让数据在一轮内尽量流到链尾
                if (transfer(i) > 0)
                    progressed = true;
            }
            if (!progressed)
                break;
        }
        return total;
    }

    /// 驱动整条链，并把最后一个节点的所有输出取出来
    size_t drain(frame_list& out, size_t maxRounds = 0)
    {
        const size_t before = out.size();
        for (;;)
        {
            pump(maxRounds);
            if (pull(out) == 0)
                break;  // 链尾已无输出且无法继续推进
        }
        return out.size() - before;
    }

    /// 从最后一个节点取一帧
    bool pull(frame_ptr& out)
    {
        if (m_filters.empty())
            return false;
        return m_filters.back()->pull(out);
    }

    /// 从最后一个节点取至多 maxCount 帧
    size_t pull(frame_list& out, size_t maxCount = static_cast<size_t>(-1))
    {
        if (m_filters.empty())
            return 0;
        return m_filters.back()->pull(out, maxCount);
    }

    // ======================= 状态 =======================

    /// 丢弃所有节点缓存的帧
    size_t flush()
    {
        size_t dropped = 0;
        for (auto& filter : m_filters)
            dropped += filter->flush();
        return dropped;
    }

    /// 所有节点都空闲才算空闲
    bool idle() const
    {
        for (const auto& filter : m_filters)
        {
            if (!filter->idle())
                return false;
        }
        return true;
    }

    /// 链上所有节点积压的帧数
    size_t backlog() const
    {
        size_t count = 0;
        for (const auto& filter : m_filters)
            count += filter->inputCount() + filter->outputCount();
        return count;
    }

private:
    /**
     * @brief 把第 index 个节点的输出搬运到第 index+1 个节点的输入队列。
     *        下游输入队列没有空位时保留在上游输出队列中，不会丢帧。
     */
    size_t transfer(size_t index)
    {
        if (index + 1 >= m_filters.size())
            return 0;

        filter_type& from = *m_filters[index];
        filter_type& to   = *m_filters[index + 1];

        size_t moved = 0;
        while (from.outputCount() > 0 && to.inputCount() < to.inputCapacity())
        {
            frame_ptr frame;
            if (!from.pull(frame))
                break;
            if (to.push(frame) != MF_SUCCESS)
                break;  // 已确认有空位，正常不会发生
            ++moved;
        }
        return moved;
    }

    std::vector<filter_ptr> m_filters;
};

} // namespace zMedia

#endif // MEDIAFILTER2_FILTER_MEDIAFILTER_CHAIN_H_
