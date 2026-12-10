/* SPDX-License-Identifier: ISC */

#include <astrial/usb/buffer_pool.hpp>
#include "detail/memory.hpp"
#include <algorithm>
#include <climits>
#include <mutex>

namespace astrial::usb
{
class BufferPool::Impl
{
  public:
    ~Impl() { release_all(); }

    bool allocate(std::size_t buffer_size, std::size_t count)
    {
        m_buffer_size = buffer_size;
        m_data.resize(count, nullptr);
        m_is_free.assign(count, 1);
        m_free.reserve(count);
        for (std::size_t index = 0; index < count; ++index)
        {
            m_data[index] = detail::allocate_page_aligned(buffer_size);
            if (m_data[index] == nullptr)
            {
                release_all();
                return false;
            }
            m_free.push_back(index);
        }
        // Pop from the back, so hand out buffers in ascending index order.
        std::reverse(m_free.begin(), m_free.end());
        return true;
    }

    void release_all() noexcept
    {
        for (void* pointer : m_data)
            detail::free_page_aligned(pointer);
        m_data.clear();
        m_free.clear();
        m_is_free.clear();
    }

    [[nodiscard]] std::span<std::uint8_t> buffer(std::size_t index) noexcept
    {
        if (index >= m_data.size())
            return {};
        return {static_cast<std::uint8_t*>(m_data[index]), m_buffer_size};
    }

    [[nodiscard]] std::span<const std::uint8_t> buffer(std::size_t index) const noexcept
    {
        if (index >= m_data.size())
            return {};
        return {static_cast<const std::uint8_t*>(m_data[index]), m_buffer_size};
    }

    [[nodiscard]] BorrowedBuffer acquire_buffer() noexcept
    {
        std::lock_guard lock(m_mutex);
        if (m_free.empty())
            return {};
        const std::size_t index = m_free.back();
        m_free.pop_back();
        m_is_free[index] = 0;
        return {buffer(index), index};
    }

    void release_buffer(BorrowedBuffer borrowed) noexcept
    {
        if (borrowed.bytes.empty())
            return;
        const std::size_t index = static_cast<std::size_t>(borrowed.token);
        std::lock_guard lock(m_mutex);
        if (index >= m_data.size())
            return;
        if (borrowed.bytes.data() != static_cast<std::uint8_t*>(m_data[index]))
        {
            return;
        }
        if (m_is_free[index])
        {
            return;
        }
        m_is_free[index] = 1;
        m_free.push_back(index);
    }

    [[nodiscard]] std::size_t count() const noexcept { return m_data.size(); }
    [[nodiscard]] std::size_t buffer_size() const noexcept { return m_buffer_size; }

  private:
    std::vector<void*> m_data;
    std::vector<std::size_t> m_free;
    std::vector<uint8_t> m_is_free;
    std::size_t m_buffer_size{};
    std::mutex m_mutex;
};

BufferPool::BufferPool(std::unique_ptr<Impl> implementation) : m_impl(std::move(implementation)) {}

BufferPool::BufferPool() = default;
BufferPool::~BufferPool() = default;
BufferPool::BufferPool(BufferPool&&) noexcept = default;
BufferPool& BufferPool::operator=(BufferPool&&) noexcept = default;

tl::expected<BufferPool, std::error_code> BufferPool::create(std::size_t buffer_size,
                                                             std::size_t count)
{
    if (buffer_size == 0 || count == 0 || buffer_size > static_cast<std::size_t>(INT_MAX))
    {
        return tl::make_unexpected(make_error_code(Error::InvalidArgument));
    }
    auto implementation = std::make_unique<Impl>();
    if (!implementation->allocate(buffer_size, count))
    {
        return tl::make_unexpected(make_error_code(Error::IoError));
    }
    return BufferPool(std::move(implementation));
}

std::span<std::uint8_t> BufferPool::buffer(std::size_t index) noexcept
{
    return m_impl ? m_impl->buffer(index) : std::span<std::uint8_t>{};
}

std::span<const std::uint8_t> BufferPool::buffer(std::size_t index) const noexcept
{
    return m_impl ? m_impl->buffer(index) : std::span<const std::uint8_t>{};
}

std::size_t BufferPool::count() const noexcept { return m_impl ? m_impl->count() : 0; }

std::size_t BufferPool::buffer_size() const noexcept { return m_impl ? m_impl->buffer_size() : 0; }

std::size_t BufferPool::alignment() const noexcept { return detail::platform_page_size(); }

BorrowedBuffer BufferPool::acquire() noexcept
{
    return m_impl ? m_impl->acquire_buffer() : BorrowedBuffer{};
}

void BufferPool::release(BorrowedBuffer buffer) noexcept
{
    if (m_impl && !buffer.bytes.empty())
        m_impl->release_buffer(buffer);
}
} // namespace astrial::usb
