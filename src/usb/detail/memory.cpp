/* SPDX-License-Identifier: ISC */

#include "memory.hpp"
#include <cstdlib>
#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <malloc.h>
#else
#include <unistd.h>
#endif

namespace astrial::usb::detail
{
std::size_t platform_page_size() noexcept
{
#if defined(_WIN32)
    SYSTEM_INFO info{};
    ::GetSystemInfo(&info);
    return info.dwPageSize != 0 ? static_cast<std::size_t>(info.dwPageSize)
                                : static_cast<std::size_t>(4096);
#else
    const long value = ::sysconf(_SC_PAGESIZE);
    return value > 0 ? static_cast<std::size_t>(value) : static_cast<std::size_t>(4096);
#endif
}

// Page-aligned allocations keep DMA paths from needing a bounce buffer. The
// size is rounded up so the alignment holds for the whole block.
void* allocate_page_aligned(std::size_t size) noexcept
{
    if (size == 0)
        return nullptr;
    const std::size_t page = platform_page_size();
    const std::size_t rounded = (size + page - 1) / page * page;
#if defined(_WIN32)
    return ::_aligned_malloc(rounded, page);
#else
    void* pointer{};
    if (::posix_memalign(&pointer, page, rounded) != 0)
        return nullptr;
    return pointer;
#endif
}

void free_page_aligned(void* pointer) noexcept
{
#if defined(_WIN32)
    ::_aligned_free(pointer);
#else
    std::free(pointer);
#endif
}
} // namespace astrial::usb::detail
