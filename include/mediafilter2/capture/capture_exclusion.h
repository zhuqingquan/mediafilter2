/*
 * @file    capture_exclusion.h
 * @brief   进程内采集排除窗口注册（例如全屏预览窗口，避免自采集）。
 */
#pragma once
#ifndef MEDIAFILTER2_CAPTURE_CAPTURE_EXCLUSION_H_
#define MEDIAFILTER2_CAPTURE_CAPTURE_EXCLUSION_H_

#include <cstdint>
#include <vector>

namespace zMedia
{
namespace capture_exclusion
{

void add(uint64_t window);
void remove(uint64_t window);
bool contains(uint64_t window);
std::vector<uint64_t> snapshot();
void clear();

} // namespace capture_exclusion
} // namespace zMedia

#endif // MEDIAFILTER2_CAPTURE_CAPTURE_EXCLUSION_H_
