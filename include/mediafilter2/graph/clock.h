/*
 * @file    clock.h
 * @brief   Graph 的媒体时钟。
 *
 *          P0 使用 steady_clock 作为时间源；rate 控制媒体时间相对墙钟的速率：
 *            rate = 1.0  -> 实时
 *            rate = 2.0  -> 媒体时间 2 倍速前进（源 deadline 提前）
 *            rate = 0.5  -> 慢放
 *
 *          后续可替换为音频主时钟，接口保持不变。
 */
#pragma once
#ifndef MEDIAFILTER2_GRAPH_CLOCK_H_
#define MEDIAFILTER2_GRAPH_CLOCK_H_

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

    /// 当前媒体时间（微秒）
    int64_t nowUs() const;

    /// 运行中修改 rate 时保持媒体时间连续
    void setRate(double rate);
    double rate() const;

private:
    int64_t wallNowNs() const;

private:
    mutable std::mutex m_mutex;
    int64_t m_wallStartNs = 0;
    int64_t m_baseUs = 0;
    double m_rate = 1.0;
    bool m_started = false;
};

} // namespace zMedia

#endif // MEDIAFILTER2_GRAPH_CLOCK_H_
