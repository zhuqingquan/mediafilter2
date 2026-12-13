/*
 * @file    clock.cpp
 * @brief   media_clock 实现。
 */
#include "mediafilter2/graph/clock.h"

#include <chrono>

namespace zMedia
{

int64_t media_clock::wallNowNs() const
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void media_clock::start()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wallStartNs = wallNowNs();
    m_baseUs = 0;
    m_started = true;
}

void media_clock::reset()
{
    std::lock_guard<std::mutex> lock(m_mutex);
    m_wallStartNs = 0;
    m_baseUs = 0;
    m_started = false;
}

int64_t media_clock::nowUs() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    if (!m_started)
        return 0;

    const int64_t elapsedNs = wallNowNs() - m_wallStartNs;
    return m_baseUs + static_cast<int64_t>(static_cast<double>(elapsedNs) * m_rate / 1000.0);
}

void media_clock::setRate(double rate)
{
    if (!(rate > 0.0))
        return;

    std::lock_guard<std::mutex> lock(m_mutex);
    if (m_started)
    {
        const int64_t elapsedNs = wallNowNs() - m_wallStartNs;
        m_baseUs += static_cast<int64_t>(static_cast<double>(elapsedNs) * m_rate / 1000.0);
        m_wallStartNs = wallNowNs();
    }
    m_rate = rate;
}

double media_clock::rate() const
{
    std::lock_guard<std::mutex> lock(m_mutex);
    return m_rate;
}

} // namespace zMedia
