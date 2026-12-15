/*
 * @file    demux_file.h
 * @brief   容器 demux 共用的只读文件映射（内部头文件）。
 */
#pragma once
#ifndef MEDIAFILTER2_DEMUX_FILE_H_
#define MEDIAFILTER2_DEMUX_FILE_H_

#include <cstdint>
#include <string>

namespace zMedia
{
namespace demux_internal
{

bool mapReadOnlyFile(const std::string& path, const uint8_t*& data, uint64_t& size,
                     std::string& error);
void unmapReadOnlyFile(const uint8_t* data, uint64_t size);

} // namespace demux_internal
} // namespace zMedia

#endif // MEDIAFILTER2_DEMUX_FILE_H_
