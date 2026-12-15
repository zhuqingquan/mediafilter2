/*
 * @file    demux_file.cpp
 * @brief   POSIX mmap 只读文件映射实现。
 */
#include "demux_file.h"

#include <cerrno>
#include <cstring>
#include <limits>

#if !defined(_WIN32)
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace zMedia
{
namespace demux_internal
{

bool mapReadOnlyFile(const std::string& path, const uint8_t*& data, uint64_t& size,
                     std::string& error)
{
    data = nullptr;
    size = 0;
#if defined(_WIN32)
    (void)path;
    error = "容器 demux 当前仅支持 POSIX mmap 平台";
    return false;
#else
    const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);
    if (fd < 0)
    {
        error = "打开文件失败：" + std::string(std::strerror(errno));
        return false;
    }

    struct stat st {};
    if (::fstat(fd, &st) != 0)
    {
        const int saved = errno;
        ::close(fd);
        error = "stat 文件失败：" + std::string(std::strerror(saved));
        return false;
    }
    if (st.st_size <= 0)
    {
        ::close(fd);
        error = "文件为空";
        return false;
    }
    if (static_cast<uint64_t>(st.st_size) > std::numeric_limits<size_t>::max())
    {
        ::close(fd);
        error = "文件过大";
        return false;
    }

    const size_t mapSize = static_cast<size_t>(st.st_size);
    void* ptr = ::mmap(nullptr, mapSize, PROT_READ, MAP_PRIVATE, fd, 0);
    const int saved = errno;
    ::close(fd);
    if (ptr == MAP_FAILED)
    {
        error = "mmap 失败：" + std::string(std::strerror(saved));
        return false;
    }
    data = static_cast<const uint8_t*>(ptr);
    size = mapSize;
    error.clear();
    return true;
#endif
}

void unmapReadOnlyFile(const uint8_t* data, uint64_t size)
{
#if !defined(_WIN32)
    if (data != nullptr && size > 0)
        ::munmap(const_cast<uint8_t*>(data), static_cast<size_t>(size));
#else
    (void)data;
    (void)size;
#endif
}

} // namespace demux_internal
} // namespace zMedia
