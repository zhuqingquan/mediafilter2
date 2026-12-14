/*
 * @file    clock.cpp
 * @brief   media_clock 实现（seqlock + 整数定点 rate）。
 */
#include "mediafilter2/graph/clock.h"

#include <chrono>
#include <cmath>

namespace zMedia
{

namespace
{
constexpr int64_t kRateScale = 1000000;
}

int64_t media_clock::wallNowNs() const
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void media_clock::start()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_seq.fetch_add(1, std::memory_order_acq_rel);  // odd: writer active
    m_wallStartNs.store(wallNowNs(), std::memory_order_relaxed);
    m_baseUs.store(0, std::memory_order_relaxed);
    m_started.store(true, std::memory_order_relaxed);
    m_seq.fetch_add(1, std::memory_order_release);  // even: stable
}

void media_clock::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_seq.fetch_add(1, std::memory_order_acq_rel);
    m_wallStartNs.store(0, std::memory_order_relaxed);
    m_baseUs.store(0, std::memory_order_relaxed);
    m_started.store(false, std::memory_order_relaxed);
    m_seq.fetch_add(1, std::memory_order_release);
}

int64_t media_clock::nowUs() const
{
    for (;;)
    {
        const uint32_t seq1 = m_seq.load(std::memory_order_acquire);
        if (seq1 & 1u)
            continue;

        const bool started = m_started.load(std::memory_order_relaxed);
        const int64_t wallStartNs = m_wallStartNs.load(std::memory_order_relaxed);
        const int64_t baseUs = m_baseUs.load(std::memory_order_relaxed);
        const int64_t rateScaled = m_rateScaled.load(std::memory_order_relaxed);

        const uint32_t seq2 = m_seq.load(std::memory_order_acquire);
        if (seq1 != seq2)
            continue;

        if (!started)
            return 0;

        const int64_t elapsedNs = wallNowNs() - wallStartNs;
        return baseUs
               + static_cast<int64_t>(static_cast<double>(elapsedNs) * rateScaled / kRateScale
                                      / 1000.0);
    }
}

void media_clock::setRate(double rate)
{
    if (!(rate > 0.0) || !std::isfinite(rate))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    const int64_t newScaled = static_cast<int64_t>(rate * kRateScale);
    if (newScaled <= 0)
        return;

    m_seq.fetch_add(1, std::memory_order_acq_rel);

    if (m_started.load(std::memory_order_relaxed))
    {
        // 用旧 rate 把当前媒体时间固化为新的 base，再切换 rate。
        const int64_t rateScaled = m_rateScaled.load(std::memory_order_relaxed);
        const int64_t elapsedNs = wallNowNs() - m_wallStartNs.load(std::memory_order_relaxed);
        const int64_t advancedUs =
            static_cast<int64_t>(static_cast<double>(elapsedNs) * rateScaled / kRateScale / 1000.0);
        m_baseUs.store(m_baseUs.load(std::memory_order_relaxed) + advancedUs,
                       std::memory_order_relaxed);
        m_wallStartNs.store(wallNowNs(), std::memory_order_relaxed);
    }
    m_rateScaled.store(newScaled, std::memory_order_relaxed);
    m_seq.fetch_add(1, std::memory_order_release);
}

double media_clock::rate() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return static_cast<double>(m_rateScaled.load(std::memory_order_relaxed)) / kRateScale;
}

} // namespace zMedia
