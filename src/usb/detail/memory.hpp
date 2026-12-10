/* SPDX-License-Identifier: ISC */

#pragma once

#include <cstddef>

namespace astrial::usb::detail
{
std::size_t platform_page_size() noexcept;
void* allocate_page_aligned(std::size_t size) noexcept;
void free_page_aligned(void* pointer) noexcept;
} // namespace astrial::usb::detail
