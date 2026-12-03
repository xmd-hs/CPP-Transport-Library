#pragma once

// Core objects and Pool* containers use xmdMemoryPool by default.
// MUDUO_USE_MEMORY_POOL=0 switches these wrappers to the standard allocator for A/B tests.
// 池内部的元数据仍使用系统 operator new，因此这里不替换全局 new/delete。

#include <xmd/Allocator.h>
#include <xmd/MemoryPool.h>

#include <cstddef>
#include <cstdlib>
#include <functional>
#include <memory>
#include <new>
#include <string>
#include <type_traits>
#include <unordered_map>
#include <utility>
#include <vector>

#ifndef MUDUO_POOL_MAX_BYTES
#define MUDUO_POOL_MAX_BYTES (16 * 1024)
#endif

#ifndef MUDUO_USE_MEMORY_POOL
#define MUDUO_USE_MEMORY_POOL 1
#endif

template <typename T>
class UninitializedPoolAllocator
    : public
#if MUDUO_USE_MEMORY_POOL
      xmd_memoryPool::Allocator<T>
#else
      std::allocator<T>
#endif
{
public:
    using value_type = T;
    template <typename U> struct rebind { using other = UninitializedPoolAllocator<U>; };
    UninitializedPoolAllocator() noexcept = default;
    template <typename U>
    UninitializedPoolAllocator(const UninitializedPoolAllocator<U> &) noexcept {}
    T *allocate(size_t n)
    {
        if (n >= (MUDUO_POOL_MAX_BYTES + sizeof(T) - 1) / sizeof(T))
            return std::allocator<T>().allocate(n);
#if MUDUO_USE_MEMORY_POOL
        return xmd_memoryPool::Allocator<T>::allocate(n);
#else
        return std::allocator<T>().allocate(n);
#endif
    }
    void deallocate(T *p, size_t n) noexcept
    {
        if (n >= (MUDUO_POOL_MAX_BYTES + sizeof(T) - 1) / sizeof(T))
        { std::allocator<T>().deallocate(p, n); return; }
#if MUDUO_USE_MEMORY_POOL
        xmd_memoryPool::Allocator<T>::deallocate(p, n);
#else
        std::allocator<T>().deallocate(p, n);
#endif
    }
    template <typename U> void construct(U *p) { ::new (static_cast<void *>(p)) U; }
    template <typename U, typename... Args> void construct(U *p, Args &&...args)
    { ::new (static_cast<void *>(p)) U(std::forward<Args>(args)...); }
};

using PoolByteVector = std::vector<char, UninitializedPoolAllocator<char>>;

// Deleter keeps the allocation size/alignment from the derived makePoolUnique call so
// polymorphic unique_ptr<Base> still returns memory to the matching allocator path.
struct PoolDeleter
{
    size_t bytes = 0;
    size_t alignment = 0;

    template <typename T>
    void operator()(T *pointer) const noexcept
    {
        if (!pointer) return;
        pointer->~T();
        const size_t size = bytes ? bytes : sizeof(T);
        const size_t align = alignment ? alignment : alignof(T);
#if MUDUO_USE_MEMORY_POOL
        if (size <= MUDUO_POOL_MAX_BYTES && align <= xmd_memoryPool::kAlignment)
        {
            xmd_memoryPool::MemoryPool::deallocate(pointer, size);
            return;
        }
#endif
        if (align > alignof(std::max_align_t)) std::free(pointer);
        else ::operator delete(pointer);
    }
};

template <typename T>
using PoolUniquePtr = std::unique_ptr<T, PoolDeleter>;

template <typename T>
void *allocatePooledObject(size_t size, size_t alignment)
{
#if MUDUO_USE_MEMORY_POOL
    if (size <= MUDUO_POOL_MAX_BYTES && alignment <= xmd_memoryPool::kAlignment)
        return xmd_memoryPool::MemoryPool::allocate(size);
#endif
    if (alignment > alignof(std::max_align_t))
    {
        void *memory = nullptr;
        if (::posix_memalign(&memory, alignment, size) != 0) throw std::bad_alloc();
        return memory;
    }
    return ::operator new(size);
}

template <typename T, typename... Args>
PoolUniquePtr<T> makePoolUnique(Args &&...args)
{
    void *memory = allocatePooledObject<T>(sizeof(T), alignof(T));
    T *object = nullptr;
    try { object = ::new (memory) T(std::forward<Args>(args)...); }
    catch (...)
    {
#if MUDUO_USE_MEMORY_POOL
        if (sizeof(T) <= MUDUO_POOL_MAX_BYTES && alignof(T) <= xmd_memoryPool::kAlignment)
            xmd_memoryPool::MemoryPool::deallocate(memory, sizeof(T));
        else
#endif
        if (alignof(T) > alignof(std::max_align_t)) std::free(memory);
        else ::operator delete(memory);
        throw;
    }
    if (!object) throw std::bad_alloc();
    return PoolUniquePtr<T>(object, PoolDeleter{sizeof(T), alignof(T)});
}

template <typename T, typename... Args>
std::shared_ptr<T> makePoolShared(Args &&...args)
{
#if MUDUO_USE_MEMORY_POOL
    return std::allocate_shared<T>(xmd_memoryPool::Allocator<T>(),
                                   std::forward<Args>(args)...);
#else
    return std::make_shared<T>(std::forward<Args>(args)...);
#endif
}

template <typename T>
#if MUDUO_USE_MEMORY_POOL
using PoolVector = std::vector<T, xmd_memoryPool::Allocator<T>>;
#else
using PoolVector = std::vector<T>;
#endif

using PoolString = std::basic_string<char,
                                     std::char_traits<char>,
#if MUDUO_USE_MEMORY_POOL
                                     xmd_memoryPool::Allocator<char>>;
#else
                                     std::allocator<char>>;
#endif

template <typename Key, typename T>
using PoolUnorderedMap = std::unordered_map<
    Key,
    T,
    std::hash<Key>,
    std::equal_to<Key>,
#if MUDUO_USE_MEMORY_POOL
    xmd_memoryPool::Allocator<std::pair<const Key, T>>>;
#else
    std::allocator<std::pair<const Key, T>>>;
#endif
