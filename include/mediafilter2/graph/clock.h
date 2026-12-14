/*
 * @file    clock.h
 * @brief   Graph 的媒体时钟。
 *
 *          P0 使用 steady_clock 作为时间源；rate 控制媒体时间相对墙钟的速率：
 *            rate = 1.0  -> 实时
 *            rate = 2.0  -> 媒体时间 2 倍速前进（源 deadline 提前）
 *            rate = 0.5  -> 慢放
 *
 *          nowUs() 使用 seqlock 读取，不加 mutex；rate() 为控制面查询。
 *          rate 以整数定点（micro-rate）存储，避免 std::atomic<double> 可能
 *          不是 lock-free。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_CLOCK_H_
#define MEDIAFILTER2_GRAPH_CLOCK_H_

#include <atomic>
#include <cstdint>
#include <mutex>

namespace zMedia
{

class media_clock
{
public:
    media_clock() = default;

    void start();
    void reset();

    /// 当前媒体时间（微秒）；热路径无锁。
    int64_t nowUs() const;

    /// 运行中修改 rate 时保持媒体时间连续。
    void setRate(double rate);
    double rate() const;

private:
    int64_t wallNowNs() const;

private:
    mutable std::mutex m_mutex;  ///< 保护 start/reset/setRate 写操作
    mutable std::atomic<uint32_t> m_seq{0};
    std::atomic<int64_t> m_wallStartNs{0};
    std::atomic<int64_t> m_baseUs{0};
    std::atomic<int64_t> m_rateScaled{1000000};  // rate * 1e6
    std::atomic<bool> m_started{false};
};

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_CLOCK_H_
