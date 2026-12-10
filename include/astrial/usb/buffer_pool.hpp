/* SPDX-License-Identifier: ISC */

#pragma once

#include "types.hpp"
#include <memory>
#include <tl/expected.hpp>

namespace astrial::usb
{
// A reusable pool of page-aligned buffers for the borrowed read API. Buffers
// are allocated once, stay valid for the lifetime of the pool, and are
// independent of the device handle, so they survive reconnects.
class BufferPool
{
  public:
    BufferPool();

    static tl::expected<BufferPool, std::error_code> create(std::size_t buffer_size,
                                                            std::size_t count);

    ~BufferPool();
    BufferPool(const BufferPool&) = delete;
    BufferPool& operator=(const BufferPool&) = delete;
    BufferPool(BufferPool&&) noexcept;
    BufferPool& operator=(BufferPool&&) noexcept;

    [[nodiscard]] std::span<std::uint8_t> buffer(std::size_t index) noexcept;
    [[nodiscard]] std::span<const std::uint8_t> buffer(std::size_t index) const noexcept;
    [[nodiscard]] std::size_t count() const noexcept;
    [[nodiscard]] std::size_t buffer_size() const noexcept;
    // Alignment of every buffer, in bytes (the platform page size).
    [[nodiscard]] std::size_t alignment() const noexcept;

    // Hands out a free buffer for a ReadBufferProvider and takes it back in a
    // completion callback. `acquire()` returns an empty borrowed buffer when
    // every buffer is checked out, which applies the read loop's backpressure;
    // call `BulkDevice::resume_reads()` after releasing if the device is
    // otherwise idle. Both may be called from the event thread.
    [[nodiscard]] BorrowedBuffer acquire() noexcept;
    void release(BorrowedBuffer buffer) noexcept;

  private:
    class Impl;
    explicit BufferPool(std::unique_ptr<Impl> implementation);
    std::unique_ptr<Impl> m_impl;
};
} // namespace astrial::usb
