/* SPDX-License-Identifier: MIT */

#include <astrial/Usb.hpp>

#if defined(_WIN32)
#include <winsock2.h>
#include <windows.h>
#include <malloc.h>
#else
#include <unistd.h>
#endif

#include <libusb.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <utility>

// Statistics counters are opt-in at configure time. When ASTRIAL_USB_STATS is
// off, the counter members and the public stats() API are compiled out and the
// hot path performs no atomic read-modify-write operations at all.
#if defined(ASTRIAL_USB_STATS) && ASTRIAL_USB_STATS
#  define ASTRIAL_USB_HAS_STATS 1
#  define ASTRIAL_USB_STAT_ADD(counter, amount) \
        ((counter).fetch_add((amount), std::memory_order_relaxed))
#else
#  define ASTRIAL_USB_HAS_STATS 0
#  define ASTRIAL_USB_STAT_ADD(counter, amount) ((void)0)
#endif

namespace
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
    return value > 0 ? static_cast<std::size_t>(value)
                     : static_cast<std::size_t>(4096);
#endif
}

// Page-aligned allocations keep DMA paths from needing a bounce buffer. The
// size is rounded up so the alignment holds for the whole block.
void* allocate_page_aligned(std::size_t size) noexcept
{
    if (size == 0) return nullptr;
    const std::size_t page = platform_page_size();
    const std::size_t rounded = (size + page - 1) / page * page;
#if defined(_WIN32)
    return ::_aligned_malloc(rounded, page);
#else
    void* pointer{};
    if (::posix_memalign(&pointer, page, rounded) != 0) return nullptr;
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

class UsbErrorCategory final : public std::error_category
{
public:
    const char* name() const noexcept override
    {
        return "astrial.usb";
    }

    std::string message(int value) const override
    {
        switch (static_cast<UsbError>(value))
        {
        case UsbError::Success: return "success";
        case UsbError::DeviceNotFound: return "USB device not found";
        case UsbError::PermissionDenied: return "permission denied";
        case UsbError::InterfaceBusy: return "USB interface busy";
        case UsbError::InvalidArgument: return "invalid argument";
        case UsbError::DeviceDisconnected: return "USB device disconnected";
        case UsbError::TransferTimeout: return "USB transfer timed out";
        case UsbError::TransferCancelled: return "USB transfer cancelled";
        case UsbError::TransferStalled: return "USB endpoint stalled";
        case UsbError::TransferOverflow: return "USB transfer overflow";
        case UsbError::NotSupported: return "operation not supported";
        case UsbError::IoError: return "USB I/O error";
        }
        return "unknown USB error";
    }
};

std::error_code from_libusb_error(int value)
{
    switch (value)
    {
    case LIBUSB_SUCCESS: return {};
    case LIBUSB_ERROR_ACCESS: return UsbError::PermissionDenied;
    case LIBUSB_ERROR_BUSY: return UsbError::InterfaceBusy;
    case LIBUSB_ERROR_INVALID_PARAM: return UsbError::InvalidArgument;
    case LIBUSB_ERROR_NO_DEVICE: return UsbError::DeviceDisconnected;
    case LIBUSB_ERROR_NOT_FOUND: return UsbError::DeviceNotFound;
    case LIBUSB_ERROR_TIMEOUT: return UsbError::TransferTimeout;
    case LIBUSB_ERROR_INTERRUPTED: return UsbError::TransferCancelled;
    case LIBUSB_ERROR_PIPE: return UsbError::TransferStalled;
    case LIBUSB_ERROR_OVERFLOW: return UsbError::TransferOverflow;
    case LIBUSB_ERROR_NOT_SUPPORTED: return UsbError::NotSupported;
    default: return UsbError::IoError;
    }
}

std::error_code from_transfer_status(libusb_transfer_status status)
{
    switch (status)
    {
    case LIBUSB_TRANSFER_COMPLETED: return {};
    case LIBUSB_TRANSFER_ERROR: return UsbError::IoError;
    case LIBUSB_TRANSFER_TIMED_OUT: return UsbError::TransferTimeout;
    case LIBUSB_TRANSFER_CANCELLED: return UsbError::TransferCancelled;
    case LIBUSB_TRANSFER_STALL: return UsbError::TransferStalled;
    case LIBUSB_TRANSFER_NO_DEVICE: return UsbError::DeviceDisconnected;
    case LIBUSB_TRANSFER_OVERFLOW: return UsbError::TransferOverflow;
    }
    return UsbError::IoError;
}

std::string read_string(libusb_device_handle* handle, uint8_t index)
{
    if (handle == nullptr || index == 0) return {};

    unsigned char value[256]{};
    const int size = libusb_get_string_descriptor_ascii(handle, index, value,
                                                         sizeof(value));
    if (size <= 0) return {};
    return {reinterpret_cast<const char*>(value), static_cast<std::size_t>(size)};
}

bool valid_config(const UsbBulkConfig& config)
{
    return config.device.vendor_id != 0 && config.device.product_id != 0 &&
           (config.bulk_interface.endpoint_in & LIBUSB_ENDPOINT_DIR_MASK) ==
               LIBUSB_ENDPOINT_IN &&
           (config.bulk_interface.endpoint_out & LIBUSB_ENDPOINT_DIR_MASK) ==
               LIBUSB_ENDPOINT_OUT &&
           config.read_queue_depth > 0 && config.read_queue_depth <= 32 &&
           config.reconnect_interval.count() >= 0;
}

bool matches_port_path(libusb_device* device, const std::vector<uint8_t>& expected)
{
    if (expected.empty()) return true;
    uint8_t actual[8]{};
    const int count = libusb_get_port_numbers(device, actual,
                                               static_cast<int>(std::size(actual)));
    return count >= 0 && expected.size() == static_cast<std::size_t>(count) &&
           std::equal(expected.begin(), expected.end(), actual);
}

tl::expected<UsbBulkEndpointInfo, std::error_code>
inspect_bulk_interface(libusb_device* device, const UsbBulkInterface& wanted)
{
    libusb_config_descriptor* config{};
    const int result = libusb_get_active_config_descriptor(device, &config);
    if (result != LIBUSB_SUCCESS)
    {
        return tl::make_unexpected(from_libusb_error(result));
    }

    UsbBulkEndpointInfo info{};
    bool interface_found = false;
    for (uint8_t index = 0; index < config->bNumInterfaces; ++index)
    {
        const auto& interface = config->interface[index];
        for (int alternate = 0; alternate < interface.num_altsetting; ++alternate)
        {
            const auto& descriptor = interface.altsetting[alternate];
            if (descriptor.bInterfaceNumber != wanted.interface_number ||
                descriptor.bAlternateSetting != 0)
            {
                continue;
            }
            interface_found = true;
            for (uint8_t endpoint = 0; endpoint < descriptor.bNumEndpoints; ++endpoint)
            {
                const auto& ep = descriptor.endpoint[endpoint];
                if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) !=
                    LIBUSB_TRANSFER_TYPE_BULK)
                {
                    continue;
                }
                if (ep.bEndpointAddress == wanted.endpoint_in)
                {
                    info.maximum_packet_size_in = ep.wMaxPacketSize & 0x07ffU;
                }
                else if (ep.bEndpointAddress == wanted.endpoint_out)
                {
                    info.maximum_packet_size_out = ep.wMaxPacketSize & 0x07ffU;
                }
            }
        }
    }
    libusb_free_config_descriptor(config);

    if (!interface_found || info.maximum_packet_size_in == 0 ||
        info.maximum_packet_size_out == 0)
    {
        return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
    }
    return info;
}
} // namespace

const std::error_category& get_usb_category()
{
    static UsbErrorCategory category;
    return category;
}

std::error_code make_error_code(UsbError error)
{
    return {static_cast<int>(error), get_usb_category()};
}

class UsbBulkDevice::Impl
{
    enum class ReadState { Idle, Running, StopRequested, Closed };

public:
    struct ReadSlot
    {
        Impl* owner{};
        libusb_transfer* transfer{};
        UsbBorrowedBuffer buffer{};
        // Non-empty only in the library-owned read mode.
        std::span<uint8_t> owned_storage{};
        bool submitted{}; // Event thread only, including cancellation.
        std::size_t index{};
    };

    struct OwnedAllocation
    {
        void* pointer{};
        std::size_t size{};
        bool dev_mem{false};
    };

    explicit Impl(UsbBulkConfig config) : m_config(std::move(config))
    {
    }

    ~Impl()
    {
        close();
    }

    tl::expected<void, std::error_code> initialize()
    {
        const int init_result = libusb_init(&m_context);
        if (init_result != LIBUSB_SUCCESS)
        {
            return tl::make_unexpected(from_libusb_error(init_result));
        }

        auto open_result = open_matching_device();
        if (!open_result) return open_result;

        m_read_slots.reserve(m_config.read_queue_depth);
        for (std::size_t index = 0; index < m_config.read_queue_depth; ++index)
        {
            auto slot = std::make_unique<ReadSlot>();
            slot->owner = this;
            slot->index = index;
            slot->transfer = libusb_alloc_transfer(0);
            if (slot->transfer == nullptr)
            {
                return tl::make_unexpected(make_error_code(UsbError::IoError));
            }
            m_read_slots.push_back(std::move(slot));
        }

        m_write_transfer = libusb_alloc_transfer(0);
        if (m_write_transfer == nullptr)
        {
            return tl::make_unexpected(make_error_code(UsbError::IoError));
        }

        m_state.store(UsbState::Connected, std::memory_order_release);
        if (m_config.run_event_thread)
        {
            m_event_thread = std::thread([this] { event_loop(); });
        }
        return {};
    }

    tl::expected<void, std::error_code> start_reads(const UsbReadBufferConfig& config,
                                                    OwnedReadCallback callback)
    {
        if (!callback || config.buffer_size == 0 ||
            config.buffer_size > static_cast<std::size_t>(INT_MAX))
        {
            return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
        }
        if (m_stopping.load(std::memory_order_acquire))
        {
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        }
        if (s_event_owner == this)
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }

        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        if (m_stopping.load(std::memory_order_acquire))
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        if (m_read_state.load() != ReadState::Idle)
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }

        if (!allocate_owned_buffers(config.buffer_size))
        {
            return tl::make_unexpected(make_error_code(UsbError::IoError));
        }
        m_owned_read_callback = std::move(callback);
        m_owned_reads.store(true, std::memory_order_release);
        m_read_provider = {};
        m_read_callback = {};
        return enable_reads();
    }

    tl::expected<void, std::error_code>
    start_reads_borrowed(ReadBufferProvider provider, ReadCallback callback)
    {
        if (!provider || !callback)
        {
            return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
        }
        if (m_stopping.load(std::memory_order_acquire))
        {
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        }
        // The lifecycle mutex is taken below, and stop_reads() holds it while
        // waiting for the event thread to retire in-flight reads. Calling
        // either start function from the event thread could therefore deadlock,
        // so reject it the same way stop_reads() does.
        if (s_event_owner == this)
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }

        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        if (m_stopping.load(std::memory_order_acquire))
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        if (m_read_state.load() != ReadState::Idle)
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }
        m_read_provider = std::move(provider);
        m_read_callback = std::move(callback);
        m_owned_read_callback = {};
        m_owned_reads.store(false, std::memory_order_release);
        return enable_reads();
    }

    tl::expected<void, std::error_code> stop_reads()
    {
        if (s_event_owner == this)
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }

        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        ReadState running = ReadState::Running;
        if (!m_read_state.compare_exchange_strong(running, ReadState::StopRequested)) return {};
        if (m_config.run_event_thread)
        {
            wake_event_thread();
            m_read_state.wait(ReadState::StopRequested);
        }
        else
        {
            EventOwnerGuard owner_guard(this);
            drain_reads(ReadState::Idle);
        }
        m_read_provider = {};
        m_read_callback = {};
        release_owned_buffers();
        return {};
    }

    void resume_reads()
    {
        m_reads_paused.store(false, std::memory_order_relaxed);
        if (m_config.run_event_thread)
        {
            wake_event_thread();
        }
        else if (can_arm_reads())
        {
            EventOwnerGuard owner_guard(this);
            arm_reads();
        }
    }

    tl::expected<void, std::error_code>
    async_write_borrowed(std::span<const uint8_t> data, WriteCallback callback,
                         UsbWriteOptions options)
    {
        if (data.size() > static_cast<std::size_t>(INT_MAX))
        {
            return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
        }
        bool inactive = false;
        if (!m_write_active.compare_exchange_strong(inactive, true,
                                                    std::memory_order_acq_rel))
        {
            return tl::make_unexpected(make_error_code(UsbError::InterfaceBusy));
        }
        // Hold the device lock across reading m_handle/m_endpoint_info and the
        // submit so a concurrently reconnecting event thread cannot close the
        // handle underneath this transfer.
        std::lock_guard device_lock(m_device_mutex);

        if (m_stopping.load(std::memory_order_acquire) ||
            m_state.load(std::memory_order_acquire) != UsbState::Connected)
        {
            m_write_active.store(false, std::memory_order_release);
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        }

        m_write_callback = std::move(callback);
        m_write_size = data.size();
        const std::size_t mps = m_endpoint_info.maximum_packet_size_out;
        const bool packet_aligned =
            mps > 0 && !data.empty() &&
            ((mps & (mps - 1U)) == 0U ? (data.size() & (mps - 1U)) == 0U
                                      : (data.size() % mps) == 0U);
        const bool append_zlp = options.append_zero_length_packet && packet_aligned;
#ifdef __linux__
        m_write_transfer->flags = append_zlp ? LIBUSB_TRANSFER_ADD_ZERO_PACKET : 0;
#else
        m_write_needs_zlp = append_zlp;
#endif
        libusb_fill_bulk_transfer(m_write_transfer, m_handle,
                                  m_config.bulk_interface.endpoint_out,
                                  const_cast<unsigned char*>(data.data()),
                                  static_cast<int>(data.size()), write_completed, this, 0);
        m_write_submitted.store(true, std::memory_order_release);
        const int result = libusb_submit_transfer(m_write_transfer);
        if (result != LIBUSB_SUCCESS)
        {
            m_write_submitted.store(false, std::memory_order_release);
            m_write_callback = {};
            m_write_active.store(false, std::memory_order_release);
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
            return tl::make_unexpected(from_libusb_error(result));
        }
        ASTRIAL_USB_STAT_ADD(m_writes_submitted, 1);
        return {};
    }

    void set_disconnect_callback(std::function<void(const std::error_code&)> callback)
    {
        std::lock_guard lock(m_mutex);
        m_disconnect_callback = std::move(callback);
    }

    void set_reconnect_callback(std::function<void()> callback)
    {
        std::lock_guard lock(m_mutex);
        m_reconnect_callback = std::move(callback);
    }

    [[nodiscard]] UsbState state() const noexcept
    {
        return m_state.load(std::memory_order_acquire);
    }

    [[nodiscard]] UsbBulkEndpointInfo endpoint_info() const noexcept
    {
        std::lock_guard device_lock(m_device_mutex);
        return m_endpoint_info;
    }

    [[nodiscard]] UsbReadBufferInfo read_buffer_info() const noexcept
    {
        UsbReadBufferInfo info;
        if (m_owned_reads.load(std::memory_order_acquire))
        {
            info.buffer_size =
                m_owned_buffer_size.load(std::memory_order_relaxed);
            info.depth = m_config.read_queue_depth;
            info.page_aligned = true;
            info.zero_copy = m_owned_zero_copy.load(std::memory_order_relaxed);
        }
        return info;
    }

#if ASTRIAL_USB_HAS_STATS
    [[nodiscard]] UsbBulkStats stats() const noexcept
    {
        return {
            .reads_submitted = m_reads_submitted.load(std::memory_order_relaxed),
            .reads_completed = m_reads_completed.load(std::memory_order_relaxed),
            .bytes_received = m_bytes_received.load(std::memory_order_relaxed),
            .writes_submitted = m_writes_submitted.load(std::memory_order_relaxed),
            .writes_completed = m_writes_completed.load(std::memory_order_relaxed),
            .bytes_transmitted = m_bytes_transmitted.load(std::memory_order_relaxed),
            .cancellations = m_cancellations.load(std::memory_order_relaxed),
            .errors = m_errors.load(std::memory_order_relaxed),
            .reconnects = m_reconnects.load(std::memory_order_relaxed),
        };
    }
#endif

    void close()
    {
        const bool first_close = !m_stopping.exchange(true, std::memory_order_acq_rel);
        if (first_close)
        {
            m_state.store(UsbState::Closed, std::memory_order_release);
            if (m_config.run_event_thread) wake_event_thread();
        }

        // close() is valid from a completion callback. Cleanup is deferred
        // until a different thread destroys the object or calls close again.
        if (s_event_owner == this)
        {
            return;
        }
        std::lock_guard close_lock(m_close_mutex);
        if (m_event_thread.joinable())
        {
            m_event_thread.join();
        }

        if (m_cleanup_done) return;
        m_cleanup_done = true;
        if (!m_config.run_event_thread && m_context != nullptr)
        {
            EventOwnerGuard owner_guard(this);
            cancel_write();
            drain_reads(ReadState::Closed);
            while (m_write_active.load(std::memory_order_acquire)) handle_events();
        }
        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        release_owned_buffers();
        for (const auto& slot : m_read_slots)
        {
            libusb_free_transfer(slot->transfer);
        }
        m_read_slots.clear();
        if (m_write_transfer != nullptr)
        {
            libusb_free_transfer(m_write_transfer);
            m_write_transfer = nullptr;
        }
        close_handle();
        std::lock_guard wake_lock(m_wake_mutex);
        if (m_context != nullptr)
        {
            libusb_exit(m_context);
            m_context = nullptr;
        }
    }

    tl::expected<bool, std::error_code> poll_events(std::chrono::microseconds timeout)
    {
        if (m_config.run_event_thread)
        {
            return tl::make_unexpected(make_error_code(UsbError::NotSupported));
        }
        if (m_stopping.load(std::memory_order_acquire) || m_context == nullptr)
        {
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        }

        EventOwnerGuard owner_guard(this);
        int completed = 0;
        PollCompletedGuard completed_guard(m_poll_completed, completed);

        if (m_read_state.load(std::memory_order_acquire) == ReadState::StopRequested)
            drain_reads(ReadState::Idle);
        else if (state() == UsbState::Connected && can_arm_reads())
            arm_reads();
        else if (state() == UsbState::Reconnecting &&
                 std::chrono::steady_clock::now() >= m_next_reconnect &&
                 !m_write_active.load(std::memory_order_acquire) && !reads_active())
            attempt_reconnect();

        timeval tv{};
        int* completed_arg = nullptr;
        if (timeout.count() > 0)
        {
            const auto total_us = timeout.count();
            tv.tv_sec = static_cast<decltype(tv.tv_sec)>(total_us / 1000000);
            tv.tv_usec = static_cast<decltype(tv.tv_usec)>(total_us % 1000000);
            completed_arg = &completed;
        }
        const int result =
            libusb_handle_events_timeout_completed(m_context, &tv, completed_arg);
        if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_INTERRUPTED)
        {
            const auto error = from_libusb_error(result);
            mark_disconnected(error);
            return tl::make_unexpected(error);
        }
        return completed != 0;
    }

private:
    class EventOwnerGuard
    {
    public:
        explicit EventOwnerGuard(Impl* self) noexcept : m_previous(s_event_owner)
        {
            s_event_owner = self;
        }
        ~EventOwnerGuard()
        {
            s_event_owner = m_previous;
        }
        EventOwnerGuard(const EventOwnerGuard&) = delete;
        EventOwnerGuard& operator=(const EventOwnerGuard&) = delete;

    private:
        Impl* m_previous{};
    };

    class PollCompletedGuard
    {
    public:
        PollCompletedGuard(int*& target, int& flag) noexcept
            : m_target(target), m_previous(target)
        {
            m_target = &flag;
        }
        ~PollCompletedGuard()
        {
            m_target = m_previous;
        }
        PollCompletedGuard(const PollCompletedGuard&) = delete;
        PollCompletedGuard& operator=(const PollCompletedGuard&) = delete;

    private:
        int*& m_target;
        int* m_previous{};
    };
    tl::expected<void, std::error_code> open_matching_device()
    {
        libusb_device** devices{};
        const ssize_t count = libusb_get_device_list(m_context, &devices);
        if (count < 0)
        {
            return tl::make_unexpected(from_libusb_error(static_cast<int>(count)));
        }

        std::error_code last_error = UsbError::DeviceNotFound;
        for (ssize_t index = 0; index < count; ++index)
        {
            libusb_device_descriptor descriptor{};
            if (libusb_get_device_descriptor(devices[index], &descriptor) != LIBUSB_SUCCESS ||
                descriptor.idVendor != m_config.device.vendor_id ||
                descriptor.idProduct != m_config.device.product_id ||
                !matches_port_path(devices[index], m_config.device.port_path))
            {
                continue;
            }

            libusb_device_handle* candidate{};
            const int open_result = libusb_open(devices[index], &candidate);
            if (open_result != LIBUSB_SUCCESS)
            {
                last_error = from_libusb_error(open_result);
                continue;
            }

            if (!m_config.device.serial_number.empty() &&
                read_string(candidate, descriptor.iSerialNumber) !=
                    m_config.device.serial_number)
            {
                libusb_close(candidate);
                continue;
            }

            auto endpoint_info =
                inspect_bulk_interface(devices[index], m_config.bulk_interface);
            if (!endpoint_info)
            {
                last_error = endpoint_info.error();
                libusb_close(candidate);
                continue;
            }

            if (m_config.auto_detach_kernel_driver)
            {
                const int detach_result = libusb_set_auto_detach_kernel_driver(candidate, 1);
                if (detach_result != LIBUSB_SUCCESS &&
                    detach_result != LIBUSB_ERROR_NOT_SUPPORTED)
                {
                    last_error = from_libusb_error(detach_result);
                    libusb_close(candidate);
                    continue;
                }
            }

            const int claim_result = libusb_claim_interface(
                candidate, m_config.bulk_interface.interface_number);
            if (claim_result != LIBUSB_SUCCESS)
            {
                last_error = from_libusb_error(claim_result);
                libusb_close(candidate);
                continue;
            }

            {
                std::lock_guard device_lock(m_device_mutex);
                m_handle = candidate;
                m_endpoint_info = endpoint_info.value();
            }
            libusb_free_device_list(devices, 1);
            return {};
        }

        libusb_free_device_list(devices, 1);
        return tl::make_unexpected(last_error);
    }

    void close_handle()
    {
        std::lock_guard device_lock(m_device_mutex);
        if (m_handle == nullptr) return;
        (void)libusb_release_interface(m_handle,
                                       m_config.bulk_interface.interface_number);
        libusb_close(m_handle);
        m_handle = nullptr;
    }

    tl::expected<void, std::error_code> enable_reads()
    {
        m_reads_paused.store(false, std::memory_order_relaxed);
        ReadState idle = ReadState::Idle;
        if (!m_read_state.compare_exchange_strong(idle, ReadState::Running))
            return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
        if (m_config.run_event_thread)
        {
            wake_event_thread();
        }
        else if (can_arm_reads())
        {
            EventOwnerGuard owner_guard(this);
            arm_reads();
        }
        return {};
    }

    bool reads_active() const
    {
        return std::any_of(m_read_slots.begin(), m_read_slots.end(), [](const auto& slot)
        {
            return slot->submitted;
        });
    }

    void cancel_reads()
    {
        for (const auto& slot : m_read_slots)
        {
            if (slot->submitted && libusb_cancel_transfer(slot->transfer) == LIBUSB_SUCCESS)
                ASTRIAL_USB_STAT_ADD(m_cancellations, 1);
        }
    }

    void cancel_write()
    {
        // Wait for an accepted cross-thread submit before trying to cancel it.
        std::lock_guard lock(m_device_mutex);
        if (m_write_submitted.load(std::memory_order_acquire) &&
            libusb_cancel_transfer(m_write_transfer) == LIBUSB_SUCCESS)
            ASTRIAL_USB_STAT_ADD(m_cancellations, 1);
    }

    void wake_event_thread()
    {
        std::lock_guard lock(m_wake_mutex);
        if (m_context != nullptr) libusb_interrupt_event_handler(m_context);
    }

    void handle_events()
    {
        timeval timeout = state() == UsbState::Reconnecting ? timeval{0, 10000}
                                                            : timeval{1, 0};
        const int result = libusb_handle_events_timeout_completed(m_context, &timeout, nullptr);
        if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_INTERRUPTED)
            mark_disconnected(from_libusb_error(result));
    }

    // Called only by the event thread, outside libusb callbacks. No submit
    // can overlap the cancellation pass. Acknowledge only after every buffer
    // has been returned and its callback has finished.
    void drain_reads(ReadState next)
    {
        cancel_reads();
        while (reads_active()) handle_events();
        if (m_read_state.exchange(next) == ReadState::StopRequested)
            m_read_state.notify_one();
    }

    void event_loop()
    {
        s_event_owner = this;
        while (!m_stopping.load(std::memory_order_acquire))
        {
            if (m_read_state.load(std::memory_order_acquire) == ReadState::StopRequested)
                drain_reads(ReadState::Idle);
            else if (state() == UsbState::Connected)
                arm_reads();
            else if (state() == UsbState::Reconnecting &&
                     std::chrono::steady_clock::now() >= m_next_reconnect &&
                     !m_write_active.load(std::memory_order_acquire) && !reads_active())
                attempt_reconnect();

            handle_events();
        }

        cancel_write();
        drain_reads(ReadState::Closed);
        while (m_write_active.load(std::memory_order_acquire)) handle_events();
        s_event_owner = nullptr;
    }

    // Prefers libusb DMA memory (zero-copy) and falls back to page-aligned
    // allocations. On failure every buffer allocated so far is released.
    bool allocate_owned_buffers(std::size_t size)
    {
        const std::size_t depth = m_read_slots.size();
        m_owned_allocations.reserve(depth);
        bool all_dev_mem = true;
        for (std::size_t index = 0; index < depth; ++index)
        {
            OwnedAllocation allocation;
            allocation.size = size;
            if (m_handle != nullptr)
            {
                auto* device_memory = libusb_dev_mem_alloc(m_handle, size);
                if (device_memory != nullptr)
                {
                    allocation.pointer = device_memory;
                    allocation.dev_mem = true;
                }
            }
            if (allocation.pointer == nullptr)
            {
                allocation.pointer = allocate_page_aligned(size);
                allocation.dev_mem = false;
            }
            if (allocation.pointer == nullptr)
            {
                free_owned_buffers();
                return false;
            }
            all_dev_mem = all_dev_mem && allocation.dev_mem;
            m_owned_allocations.push_back(allocation);
            m_read_slots[index]->owned_storage = {
                static_cast<std::uint8_t*>(allocation.pointer), size};
        }
        m_owned_buffer_size.store(size, std::memory_order_relaxed);
        m_owned_zero_copy.store(!m_owned_allocations.empty() && all_dev_mem,
                                std::memory_order_relaxed);
        return true;
    }

    void free_owned_buffers() noexcept
    {
        for (auto& allocation : m_owned_allocations)
        {
            if (allocation.pointer == nullptr) continue;
            if (allocation.dev_mem && m_handle != nullptr)
            {
                (void)libusb_dev_mem_free(
                    m_handle, static_cast<unsigned char*>(allocation.pointer),
                    allocation.size);
            }
            else
            {
                free_page_aligned(allocation.pointer);
            }
        }
        m_owned_allocations.clear();
        for (auto& slot : m_read_slots) slot->owned_storage = {};
        m_owned_zero_copy.store(false, std::memory_order_relaxed);
    }

    void release_owned_buffers() noexcept
    {
        free_owned_buffers();
        m_owned_read_callback = {};
        m_owned_reads.store(false, std::memory_order_release);
        m_owned_buffer_size.store(0, std::memory_order_relaxed);
    }

    bool can_arm_reads() const
    {
        return m_read_state.load(std::memory_order_acquire) == ReadState::Running &&
               !m_stopping.load(std::memory_order_acquire) && state() == UsbState::Connected &&
               !m_reads_paused.load(std::memory_order_relaxed);
    }

    void arm_read(ReadSlot& slot)
    {
        if (m_owned_reads.load(std::memory_order_acquire))
            slot.buffer = {slot.owned_storage, slot.index};
        else
        {
            // Publish the pause *before* asking: a concurrent resume during
            // an empty acquisition must not be overwritten after it returns.
            m_reads_paused.store(true, std::memory_order_relaxed);
            slot.buffer = m_read_provider();
            if (slot.buffer.bytes.empty()) return;
            m_reads_paused.store(false, std::memory_order_relaxed);
            if (!can_arm_reads()) // The provider itself may have closed us.
            {
                deliver_read(slot, UsbError::TransferCancelled, 0);
                return;
            }
        }
        if (slot.buffer.bytes.size() > static_cast<std::size_t>(INT_MAX))
        {
            deliver_read(slot, UsbError::InvalidArgument, 0);
            return;
        }

        libusb_fill_bulk_transfer(slot.transfer, m_handle, m_config.bulk_interface.endpoint_in,
                                  slot.buffer.bytes.data(), static_cast<int>(slot.buffer.bytes.size()),
                                  read_completed, &slot, 0);
        const int result = libusb_submit_transfer(slot.transfer);
        if (result != LIBUSB_SUCCESS)
        {
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
            deliver_read(slot, from_libusb_error(result), 0);
            if (result == LIBUSB_ERROR_NO_DEVICE) mark_disconnected(UsbError::DeviceDisconnected);
            return;
        }
        slot.submitted = true;
        ASTRIAL_USB_STAT_ADD(m_reads_submitted, 1);
    }

    void arm_reads()
    {
        for (const auto& slot : m_read_slots)
        {
            if (!slot->submitted)
            {
                if (!can_arm_reads()) break;
                arm_read(*slot);
            }
        }
    }

    static void LIBUSB_CALL read_completed(libusb_transfer* transfer)
    {
        auto& slot = *static_cast<ReadSlot*>(transfer->user_data);
        Impl& self = *slot.owner;
        if (self.m_poll_completed != nullptr) *self.m_poll_completed = 1;
        const std::error_code error =
            (transfer->status == LIBUSB_TRANSFER_COMPLETED)
                ? std::error_code{}
                : from_transfer_status(transfer->status);
        const std::size_t bytes =
            transfer->actual_length > 0 ? static_cast<std::size_t>(transfer->actual_length) : 0;
        self.deliver_read(slot, error, bytes);
        ASTRIAL_USB_STAT_ADD(self.m_reads_completed, 1);
        slot.submitted = false;
        if (!error)
        {
            ASTRIAL_USB_STAT_ADD(self.m_bytes_received, bytes);
            if (self.can_arm_reads())
            {
                self.arm_read(slot);
            }
            return;
        }
        if (error != make_error_code(UsbError::TransferCancelled))
        {
            ASTRIAL_USB_STAT_ADD(self.m_errors, 1);
        }
        if (error == make_error_code(UsbError::DeviceDisconnected))
        {
            self.mark_disconnected(error);
        }
    }

    void deliver_read(ReadSlot& slot, const std::error_code& error, std::size_t size)
    {
        auto buffer = std::exchange(slot.buffer, {});
        if (m_owned_reads.load(std::memory_order_acquire))
        {
            const std::size_t valid =
                size < buffer.bytes.size() ? size : buffer.bytes.size();
            if (m_owned_read_callback)
            {
                m_owned_read_callback(error, buffer.bytes.first(valid));
            }
        }
        else if (m_read_callback)
        {
            m_read_callback(error, buffer, size);
        }
    }

    static void LIBUSB_CALL write_completed(libusb_transfer* transfer)
    {
        static_cast<Impl*>(transfer->user_data)->handle_write_completion(transfer);
    }

    void handle_write_completion(libusb_transfer* transfer)
    {
        std::error_code error =
            (transfer->status == LIBUSB_TRANSFER_COMPLETED)
                ? std::error_code{}
                : from_transfer_status(transfer->status);
#ifndef __linux__
        if (!error && m_write_needs_zlp)
        {
            m_write_needs_zlp = false;
            if (state() != UsbState::Connected)
                error = UsbError::TransferCancelled;
            else
            {
                libusb_fill_bulk_transfer(m_write_transfer, m_handle,
                                          m_config.bulk_interface.endpoint_out,
                                          nullptr, 0, write_completed, this, 0);
                const int result = libusb_submit_transfer(m_write_transfer);
                if (result == LIBUSB_SUCCESS) return;
                error = from_libusb_error(result);
            }
        }
#endif
        if (m_poll_completed != nullptr) *m_poll_completed = 1;
        WriteCallback callback = std::move(m_write_callback);
        const std::size_t transferred = !error ? m_write_size : 0;
        m_write_size = 0;
        m_write_submitted.store(false, std::memory_order_release);
        if (error && error == make_error_code(UsbError::DeviceDisconnected))
        {
            mark_disconnected(error);
        }
        m_write_active.store(false, std::memory_order_release);
        if (callback) callback(error, transferred);
        ASTRIAL_USB_STAT_ADD(m_writes_completed, 1);
        if (!error)
        {
            ASTRIAL_USB_STAT_ADD(m_bytes_transmitted, transferred);
        }
        else if (error != make_error_code(UsbError::TransferCancelled))
        {
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
        }
    }

    void mark_disconnected(const std::error_code& error)
    {
        UsbState expected = UsbState::Connected;
        const UsbState target = m_config.auto_reconnect ? UsbState::Reconnecting
                                                        : UsbState::Disconnected;
        if (!m_state.compare_exchange_strong(expected, target, std::memory_order_acq_rel))
        {
            return;
        }

        if (m_config.run_event_thread) wake_event_thread();
        cancel_reads();
        cancel_write();
        m_next_reconnect = std::chrono::steady_clock::now() + m_config.reconnect_interval;

        std::function<void(const std::error_code&)> callback;
        {
            std::lock_guard lock(m_mutex);
            callback = m_disconnect_callback;
        }
        if (callback) callback(error);
    }

    void attempt_reconnect()
    {
        // DMA buffers are scoped to the file descriptor behind the old handle,
        // so release them while it is still open and reallocate against the new
        // handle to keep the read path zero-copy.
        // stop_reads may hold this mutex waiting for our drain acknowledgment.
        std::unique_lock lifecycle_lock(m_read_lifecycle_mutex, std::try_to_lock);
        if (!lifecycle_lock) return;
        const bool owned = m_owned_reads.load(std::memory_order_acquire);
        const std::size_t owned_size =
            m_owned_buffer_size.load(std::memory_order_relaxed);
        free_owned_buffers();

        close_handle();
        auto result = open_matching_device();
        if (!result)
        {
            m_next_reconnect = std::chrono::steady_clock::now() + m_config.reconnect_interval;
            return;
        }

        if (owned && !allocate_owned_buffers(owned_size))
        {
            // Out of memory: stop the read loop instead of submitting against
            // buffers that do not exist.
            m_read_state.store(ReadState::Idle);
            release_owned_buffers();
        }

        m_reads_paused.store(false, std::memory_order_relaxed);
        UsbState expected = UsbState::Reconnecting;
        if (!m_state.compare_exchange_strong(expected, UsbState::Connected)) return;
        lifecycle_lock.unlock();
        if (m_config.run_event_thread) wake_event_thread();
        ASTRIAL_USB_STAT_ADD(m_reconnects, 1);
        std::function<void()> callback;
        {
            std::lock_guard lock(m_mutex);
            callback = m_reconnect_callback;
        }
        if (callback) callback();
    }

    UsbBulkConfig m_config;
    libusb_context* m_context{};
    libusb_device_handle* m_handle{};
    UsbBulkEndpointInfo m_endpoint_info{};
    std::vector<std::unique_ptr<ReadSlot>> m_read_slots;
    libusb_transfer* m_write_transfer{};
    std::thread m_event_thread;
    inline static thread_local Impl* s_event_owner{};
    int* m_poll_completed{};
    std::mutex m_close_mutex;
    std::mutex m_wake_mutex;

    mutable std::mutex m_mutex;
    std::mutex m_read_lifecycle_mutex;
    // Protects m_handle and m_endpoint_info against the cross-thread write path.
    // The event thread touches both from its own thread when arming reads and
    // completing writes; async_write_borrowed(), endpoint_info(), handle
    // (re)open, cancel, and close acquire this mutex.
    mutable std::mutex m_device_mutex;
    ReadBufferProvider m_read_provider;
    ReadCallback m_read_callback;
    OwnedReadCallback m_owned_read_callback;
    std::vector<OwnedAllocation> m_owned_allocations;
    std::atomic<bool> m_owned_reads{false};
    std::atomic<bool> m_owned_zero_copy{false};
    std::atomic<std::size_t> m_owned_buffer_size{0};
    WriteCallback m_write_callback;
    std::function<void(const std::error_code&)> m_disconnect_callback;
    std::function<void()> m_reconnect_callback;
    std::atomic<ReadState> m_read_state{ReadState::Idle};
    std::atomic<bool> m_reads_paused{false};
    std::atomic<bool> m_write_active{false};
    std::atomic<bool> m_write_submitted{false};
    std::size_t m_write_size{};
#ifndef __linux__
    bool m_write_needs_zlp{};
#endif
    std::atomic<UsbState> m_state{UsbState::Disconnected};
    std::atomic<bool> m_stopping{false};
    bool m_cleanup_done{}; // Protected by m_close_mutex.
#if ASTRIAL_USB_HAS_STATS
    // Kept on their own cache line so the event thread's hot flag updates and
    // any stats() reader do not share one with the counters.
    alignas(64) std::atomic<uint64_t> m_reads_submitted{};
    std::atomic<uint64_t> m_reads_completed{};
    std::atomic<uint64_t> m_bytes_received{};
    std::atomic<uint64_t> m_writes_submitted{};
    std::atomic<uint64_t> m_writes_completed{};
    std::atomic<uint64_t> m_bytes_transmitted{};
    std::atomic<uint64_t> m_cancellations{};
    std::atomic<uint64_t> m_errors{};
    std::atomic<uint64_t> m_reconnects{};
#endif
    std::chrono::steady_clock::time_point m_next_reconnect{};
};

tl::expected<std::vector<UsbDeviceInfo>, std::error_code> UsbBulkDevice::list_devices()
{
    libusb_context* context{};
    const int init_result = libusb_init(&context);
    if (init_result != LIBUSB_SUCCESS)
    {
        return tl::make_unexpected(from_libusb_error(init_result));
    }

    libusb_device** devices{};
    const ssize_t count = libusb_get_device_list(context, &devices);
    if (count < 0)
    {
        libusb_exit(context);
        return tl::make_unexpected(from_libusb_error(static_cast<int>(count)));
    }

    std::vector<UsbDeviceInfo> result;
    result.reserve(static_cast<std::size_t>(count));
    for (ssize_t index = 0; index < count; ++index)
    {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(devices[index], &descriptor) != LIBUSB_SUCCESS)
        {
            continue;
        }

        UsbDeviceInfo info;
        info.vendor_id = descriptor.idVendor;
        info.product_id = descriptor.idProduct;
        info.bus_number = libusb_get_bus_number(devices[index]);
        info.device_address = libusb_get_device_address(devices[index]);
        uint8_t ports[8]{};
        const int port_count = libusb_get_port_numbers(devices[index], ports,
                                                       static_cast<int>(std::size(ports)));
        if (port_count > 0) info.port_path.assign(ports, ports + port_count);

        libusb_device_handle* handle{};
        if (libusb_open(devices[index], &handle) == LIBUSB_SUCCESS)
        {
            info.manufacturer = read_string(handle, descriptor.iManufacturer);
            info.product = read_string(handle, descriptor.iProduct);
            info.serial_number = read_string(handle, descriptor.iSerialNumber);
            libusb_close(handle);
        }
        result.push_back(std::move(info));
    }

    libusb_free_device_list(devices, 1);
    libusb_exit(context);
    return result;
}

tl::expected<UsbBulkDevice, std::error_code> UsbBulkDevice::open(const UsbBulkConfig& config)
{
    if (!valid_config(config))
    {
        return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
    }

    auto implementation = std::make_unique<Impl>(config);
    auto result = implementation->initialize();
    if (!result) return tl::make_unexpected(result.error());
    return UsbBulkDevice(std::move(implementation));
}

tl::expected<UsbBulkDevice, std::error_code>
UsbBulkDevice::open(const UsbDeviceInfo& device, UsbBulkConfig config)
{
    config.device.vendor_id = device.vendor_id;
    config.device.product_id = device.product_id;
    config.device.serial_number = device.serial_number;
    config.device.port_path = device.port_path;
    return open(config);
}

UsbBulkDevice::UsbBulkDevice(std::unique_ptr<Impl> implementation)
    : m_impl(std::move(implementation))
{
}

UsbBulkDevice::~UsbBulkDevice() = default;
UsbBulkDevice::UsbBulkDevice(UsbBulkDevice&&) noexcept = default;
UsbBulkDevice& UsbBulkDevice::operator=(UsbBulkDevice&&) noexcept = default;

tl::expected<void, std::error_code>
UsbBulkDevice::start_reads(const UsbReadBufferConfig& config, OwnedReadCallback callback)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
    }
    return m_impl->start_reads(config, std::move(callback));
}

tl::expected<void, std::error_code>
UsbBulkDevice::start_reads_borrowed(ReadBufferProvider provider, ReadCallback callback)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
    }
    return m_impl->start_reads_borrowed(std::move(provider), std::move(callback));
}

tl::expected<void, std::error_code> UsbBulkDevice::stop_reads()
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
    }
    return m_impl->stop_reads();
}

void UsbBulkDevice::resume_reads()
{
    if (m_impl) m_impl->resume_reads();
}

tl::expected<void, std::error_code>
UsbBulkDevice::async_write_borrowed(std::span<const uint8_t> data,
                                    WriteCallback callback, UsbWriteOptions options)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
    }
    return m_impl->async_write_borrowed(data, std::move(callback), options);
}

void UsbBulkDevice::on_disconnect(std::function<void(const std::error_code&)> callback)
{
    if (m_impl) m_impl->set_disconnect_callback(std::move(callback));
}

void UsbBulkDevice::on_reconnect(std::function<void()> callback)
{
    if (m_impl) m_impl->set_reconnect_callback(std::move(callback));
}

UsbState UsbBulkDevice::state() const noexcept
{
    return m_impl ? m_impl->state() : UsbState::Closed;
}

UsbBulkEndpointInfo UsbBulkDevice::endpoint_info() const noexcept
{
    return m_impl ? m_impl->endpoint_info() : UsbBulkEndpointInfo{};
}

UsbReadBufferInfo UsbBulkDevice::read_buffer_info() const noexcept
{
    return m_impl ? m_impl->read_buffer_info() : UsbReadBufferInfo{};
}

#if ASTRIAL_USB_HAS_STATS
UsbBulkStats UsbBulkDevice::stats() const noexcept
{
    return m_impl ? m_impl->stats() : UsbBulkStats{};
}
#endif

void UsbBulkDevice::close()
{
    if (m_impl) m_impl->close();
}

tl::expected<bool, std::error_code> UsbBulkDevice::poll_events(std::chrono::microseconds timeout)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(UsbError::DeviceDisconnected));
    }
    return m_impl->poll_events(timeout);
}

class UsbReadBufferPool::Impl
{
public:
    ~Impl()
    {
        release_all();
    }

    bool allocate(std::size_t buffer_size, std::size_t count)
    {
        m_buffer_size = buffer_size;
        m_data.resize(count, nullptr);
        for (std::size_t index = 0; index < count; ++index)
        {
            m_data[index] = allocate_page_aligned(buffer_size);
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
        for (void* pointer : m_data) free_page_aligned(pointer);
        m_data.clear();
        m_free.clear();
    }

    [[nodiscard]] std::span<std::uint8_t> buffer(std::size_t index) noexcept
    {
        if (index >= m_data.size()) return {};
        return {static_cast<std::uint8_t*>(m_data[index]), m_buffer_size};
    }

    [[nodiscard]] std::span<const std::uint8_t>
    buffer(std::size_t index) const noexcept
    {
        if (index >= m_data.size()) return {};
        return {static_cast<const std::uint8_t*>(m_data[index]), m_buffer_size};
    }

    [[nodiscard]] UsbBorrowedBuffer acquire_buffer() noexcept
    {
        std::lock_guard lock(m_mutex);
        if (m_free.empty()) return {};
        const std::size_t index = m_free.back();
        m_free.pop_back();
        return {buffer(index), index};
    }

    void release_buffer(UsbBorrowedBuffer borrowed) noexcept
    {
        if (borrowed.bytes.empty()) return;
        const std::size_t index = static_cast<std::size_t>(borrowed.token);
        std::lock_guard lock(m_mutex);
        if (index >= m_data.size()) return;
        if (borrowed.bytes.data() !=
            static_cast<std::uint8_t*>(m_data[index]))
        {
            return;
        }
        if (std::find(m_free.begin(), m_free.end(), index) != m_free.end())
        {
            return;
        }
        m_free.push_back(index);
    }

    [[nodiscard]] std::size_t count() const noexcept { return m_data.size(); }
    [[nodiscard]] std::size_t buffer_size() const noexcept
    {
        return m_buffer_size;
    }

private:
    std::vector<void*> m_data;
    std::vector<std::size_t> m_free;
    std::size_t m_buffer_size{};
    std::mutex m_mutex;
};

UsbReadBufferPool::UsbReadBufferPool(std::unique_ptr<Impl> implementation)
    : m_impl(std::move(implementation))
{
}

UsbReadBufferPool::~UsbReadBufferPool() = default;
UsbReadBufferPool::UsbReadBufferPool(UsbReadBufferPool&&) noexcept = default;
UsbReadBufferPool& UsbReadBufferPool::operator=(UsbReadBufferPool&&) noexcept =
    default;

tl::expected<UsbReadBufferPool, std::error_code>
UsbReadBufferPool::create(std::size_t buffer_size, std::size_t count)
{
    if (buffer_size == 0 || count == 0 ||
        buffer_size > static_cast<std::size_t>(INT_MAX))
    {
        return tl::make_unexpected(make_error_code(UsbError::InvalidArgument));
    }
    auto implementation = std::make_unique<Impl>();
    if (!implementation->allocate(buffer_size, count))
    {
        return tl::make_unexpected(make_error_code(UsbError::IoError));
    }
    return UsbReadBufferPool(std::move(implementation));
}

std::span<std::uint8_t> UsbReadBufferPool::buffer(std::size_t index) noexcept
{
    return m_impl ? m_impl->buffer(index) : std::span<std::uint8_t>{};
}

std::span<const std::uint8_t>
UsbReadBufferPool::buffer(std::size_t index) const noexcept
{
    return m_impl ? m_impl->buffer(index) : std::span<const std::uint8_t>{};
}

std::size_t UsbReadBufferPool::count() const noexcept
{
    return m_impl ? m_impl->count() : 0;
}

std::size_t UsbReadBufferPool::buffer_size() const noexcept
{
    return m_impl ? m_impl->buffer_size() : 0;
}

std::size_t UsbReadBufferPool::alignment() const noexcept
{
    return platform_page_size();
}

UsbBorrowedBuffer UsbReadBufferPool::acquire() noexcept
{
    return m_impl ? m_impl->acquire_buffer() : UsbBorrowedBuffer{};
}

void UsbReadBufferPool::release(UsbBorrowedBuffer buffer) noexcept
{
    if (m_impl && !buffer.bytes.empty()) m_impl->release_buffer(buffer);
}

#undef ASTRIAL_USB_STAT_ADD
#undef ASTRIAL_USB_HAS_STATS
