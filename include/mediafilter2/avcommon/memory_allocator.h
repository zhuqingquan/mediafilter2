/*
 * @file    memory_allocator.h
 * @brief   内存申请/释放策略对象。
 *
 *          参考 media_filter(https://github.com/zhuqingquan/media_filter) 中
 *          MemoryAllocator 的设计：把 malloc/free 以函数指针的形式注入到
 *          MemBuf / PictureRaw / PcmData 等数据对象中，便于上层替换为
 *          共享内存池、GPU 内存等自定义分配方式。
 */
#pragma once
#ifndef MEDIAFILTER2_AVCOMMON_MEMORY_ALLOCATOR_H_
#define MEDIAFILTER2_AVCOMMON_MEMORY_ALLOCATOR_H_

#include <cstddef>
#include <cstdlib>

namespace zMedia
{

using malloc_func = void* (*)(size_t size);
using free_func   = void (*)(void* memory);

class MemoryAllocator
{
public:
    MemoryAllocator() = default;
    MemoryAllocator(malloc_func m, free_func f) : m_malloc(m), m_free(f) {}

    malloc_func mallocFunction() const noexcept { return m_malloc; }
    free_func   freeFunction() const noexcept { return m_free; }

    /// 是否同时提供了有效的 malloc 与 free
    bool valid() const noexcept { return m_malloc != nullptr && m_free != nullptr; }

    /// 默认分配器：直接使用 std::malloc / std::free
    static const MemoryAllocator& stdAllocator();

    friend bool operator==(const MemoryAllocator& lhs, const MemoryAllocator& rhs) noexcept
    {
        return lhs.m_malloc == rhs.m_malloc && lhs.m_free == rhs.m_free;
    }
    friend bool operator!=(const MemoryAllocator& lhs, const MemoryAllocator& rhs) noexcept
    {
        return !(lhs == rhs);
    }

private:
    malloc_func m_malloc = nullptr;
    free_func   m_free   = nullptr;
};

inline const MemoryAllocator& MemoryAllocator::stdAllocator()
{
    static const MemoryAllocator allocator(
        [](size_t size) -> void* { return std::malloc(size); },
        [](void* memory) { std::free(memory); });
    return allocator;
}

} // namespace zMedia

#endif // MEDIAFILTER2_AVCOMMON_MEMORY_ALLOCATOR_H_
