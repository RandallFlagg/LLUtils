#include "AllocFailure.h"
#include <LLUtils/Platform.h>

#if LLUTILS_PLATFORM == LLUTILS_PLATFORM_LINUX
    #include <atomic>
    #include <cstdlib>
    #include <new>

namespace
{
    std::atomic<long> remaining{-1};

    bool ShouldFail() noexcept
    {
        long value = remaining.load(std::memory_order_relaxed);
        while (value >= 0)
        {
            if (value == 0)
            {
                remaining.store(-1, std::memory_order_relaxed);
                return true;
            }
            if (remaining.compare_exchange_weak(value, value - 1, std::memory_order_relaxed))
                return false;
        }
        return false;
    }

    void* Allocate(std::size_t size) noexcept
    {
        if (ShouldFail())
            return nullptr;
        return std::malloc(size != 0 ? size : 1);
    }

    void* AllocateAligned(std::size_t size, std::align_val_t alignment) noexcept
    {
        if (ShouldFail())
            return nullptr;
        const auto align   = static_cast<std::size_t>(alignment);
        const auto rounded = (size + align - 1) / align * align;
        void* pointer      = nullptr;
        return posix_memalign(&pointer, align, rounded != 0 ? rounded : align) == 0 ? pointer : nullptr;
    }
}  // namespace

namespace LLUtils::TestSupport
{
    void ArmAllocationFailure(long afterAllocations) { remaining.store(afterAllocations, std::memory_order_relaxed); }
    void DisarmAllocationFailure() { remaining.store(-1, std::memory_order_relaxed); }
}  // namespace LLUtils::TestSupport

void* operator new(std::size_t size)
{
    if (void* pointer = Allocate(size))
        return pointer;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size)
{
    if (void* pointer = Allocate(size))
        return pointer;
    throw std::bad_alloc();
}

void* operator new(std::size_t size, const std::nothrow_t&) noexcept { return Allocate(size); }
void* operator new[](std::size_t size, const std::nothrow_t&) noexcept { return Allocate(size); }

void* operator new(std::size_t size, std::align_val_t alignment)
{
    if (void* pointer = AllocateAligned(size, alignment))
        return pointer;
    throw std::bad_alloc();
}

void* operator new[](std::size_t size, std::align_val_t alignment)
{
    if (void* pointer = AllocateAligned(size, alignment))
        return pointer;
    throw std::bad_alloc();
}

void* operator new(std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return AllocateAligned(size, alignment);
}

void* operator new[](std::size_t size, std::align_val_t alignment, const std::nothrow_t&) noexcept
{
    return AllocateAligned(size, alignment);
}

void operator delete(void* pointer) noexcept { std::free(pointer); }
void operator delete[](void* pointer) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::align_val_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::align_val_t) noexcept { std::free(pointer); }
void operator delete(void* pointer, std::size_t, std::align_val_t) noexcept { std::free(pointer); }
void operator delete[](void* pointer, std::size_t, std::align_val_t) noexcept { std::free(pointer); }
#else
namespace LLUtils::TestSupport
{
    void ArmAllocationFailure(long) {}
    void DisarmAllocationFailure() {}
}  // namespace LLUtils::TestSupport
#endif
