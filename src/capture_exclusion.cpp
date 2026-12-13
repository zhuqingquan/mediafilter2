/*
 * @file    capture_exclusion.cpp
 * @brief   进程内采集排除窗口注册。
 */
#include "mediafilter2/capture/capture_exclusion.h"

#include <mutex>
#include <set>

namespace zMedia
{
namespace capture_exclusion
{
namespace
{

std::mutex g_mutex;
std::set<uint64_t> g_windows;

} // namespace

void add(uint64_t window)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.insert(window);
}

void remove(uint64_t window)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.erase(window);
}

bool contains(uint64_t window)
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_windows.find(window) != g_windows.end();
}

std::vector<uint64_t> snapshot()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    return std::vector<uint64_t>(g_windows.begin(), g_windows.end());
}

void clear()
{
    std::lock_guard<std::mutex> lock(g_mutex);
    g_windows.clear();
}

} // namespace capture_exclusion
} // namespace zMedia
