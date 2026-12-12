/* SPDX-License-Identifier: ISC */

#include <astrial/usb/bulk_device.hpp>
#include "detail/libusb_helpers.hpp"
#include "detail/memory.hpp"
#include <condition_variable>
#include <future>
#include <optional>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <climits>
#include <mutex>
#include <thread>
#include <utility>

#if defined(ASTRIAL_USB_STATS) && ASTRIAL_USB_STATS
#define ASTRIAL_USB_HAS_STATS 1
#define ASTRIAL_USB_STAT_ADD(counter, amount)                                                      \
    ((counter).fetch_add((amount), std::memory_order_relaxed))
#else
#define ASTRIAL_USB_HAS_STATS 0
#define ASTRIAL_USB_STAT_ADD(counter, amount) ((void)0)
#endif

namespace astrial::usb
{
#ifdef _MSC_VER
#pragma warning(push)
#pragma warning(disable : 4324) // Intentional alignas(64) padding on stats counters.
#endif
class BulkDevice::Impl
{
    enum class ReadState
    {
        Idle,
        Running,
        StopRequested,
        Closed
    };

    // Owned by the blocking caller until the completion callback retires it.
    // Registration, submit, cancellation and retirement share m_device_mutex.
    struct ControlRequest
    {
        Impl& owner;
        libusb_transfer* transfer;
        std::condition_variable completed{};
        bool done{};
        bool cancelling{};
    };

  public:
    struct ReadSlot
    {
        Impl* owner{};
        libusb_transfer* transfer{};
        BorrowedBuffer buffer{};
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

    Impl(BulkConfig config, bool control_only)
        : m_config(std::move(config)), m_control_only(control_only),
          m_interfaces{m_config.bulk_interface.interface_number}
    {
        for (auto number : m_config.extra_interfaces)
        {
            if (std::find(m_interfaces.begin(), m_interfaces.end(), number) == m_interfaces.end())
                m_interfaces.push_back(number);
        }
    }

    ~Impl() { close(); }

    tl::expected<void, std::error_code> initialize()
    {
        const int init_result = libusb_init(&m_context);
        if (init_result != LIBUSB_SUCCESS)
        {
            return tl::make_unexpected(detail::from_libusb_error(init_result));
        }

        auto open_result = open_matching_device();
        if (!open_result)
            return open_result;

        if (!m_control_only)
        {
            m_read_slots.reserve(m_config.read_queue_depth);
            for (std::size_t index = 0; index < m_config.read_queue_depth; ++index)
            {
                auto slot = std::make_unique<ReadSlot>();
                slot->owner = this;
                slot->index = index;
                slot->transfer = libusb_alloc_transfer(0);
                if (slot->transfer == nullptr)
                {
                    return tl::make_unexpected(make_error_code(Error::IoError));
                }
                m_read_slots.push_back(std::move(slot));
            }

            m_write_transfer = libusb_alloc_transfer(0);
            if (m_write_transfer == nullptr)
            {
                return tl::make_unexpected(make_error_code(Error::IoError));
            }
        }

        m_state.store(State::Connected, std::memory_order_release);
        if (m_config.run_event_thread)
        {
            m_event_thread = std::thread([this] { event_loop(); });
        }
        return {};
    }

    tl::expected<void, std::error_code> start_reads(const ReadBufferConfig& config,
                                                    OwnedReadCallback callback)
    {
        if (!callback || config.buffer_size == 0 ||
            config.buffer_size > static_cast<std::size_t>(INT_MAX))
        {
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));
        }
        if (m_stopping.load(std::memory_order_acquire))
        {
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        }
        if (s_event_owner == this)
        {
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
        }

        auto owner_lock = lock_manual_events();
        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        if (m_stopping.load(std::memory_order_acquire))
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        if (m_read_state.load() != ReadState::Idle)
        {
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
        }

        if (!allocate_owned_buffers(config.buffer_size))
        {
            return tl::make_unexpected(make_error_code(Error::IoError));
        }
        m_owned_read_callback = std::move(callback);
        m_owned_reads.store(true, std::memory_order_release);
        m_read_provider = {};
        m_read_callback = {};
        return enable_reads();
    }

    tl::expected<void, std::error_code> start_reads_borrowed(ReadBufferProvider provider,
                                                             ReadCallback callback)
    {
        if (!provider || !callback)
        {
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));
        }
        if (m_stopping.load(std::memory_order_acquire))
        {
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        }
        // The lifecycle mutex is taken below, and stop_reads() holds it while
        // waiting for the event thread to retire in-flight reads. Calling
        // either start function from the event thread could therefore deadlock,
        // so reject it the same way stop_reads() does.
        if (s_event_owner == this)
        {
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
        }

        auto owner_lock = lock_manual_events();
        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        if (m_stopping.load(std::memory_order_acquire))
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        if (m_read_state.load() != ReadState::Idle)
        {
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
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
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
        }

        auto owner_lock = lock_manual_events();
        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        ReadState running = ReadState::Running;
        if (!m_read_state.compare_exchange_strong(running, ReadState::StopRequested))
            return {};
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
        auto owner_lock = lock_manual_events();
        m_reads_paused.store(false, std::memory_order_relaxed);
        if (m_config.run_event_thread)
        {
            wake_event_thread();
        }
        else if (s_event_owner != this && can_arm_reads())
        {
            EventOwnerGuard owner_guard(this);
            arm_reads();
        }
    }

    tl::expected<void, std::error_code> submit_write(std::span<const uint8_t> data,
                                                     WriteCallback callback, WriteOptions options,
                                                     bool copy, uint64_t* generation = nullptr)
    {
        if (data.size() > static_cast<std::size_t>(INT_MAX))
        {
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));
        }
        std::lock_guard device_lock(m_device_mutex);
        if (m_stopping.load(std::memory_order_acquire) || state() != State::Connected)
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        if (m_write_active.load(std::memory_order_acquire))
            return tl::make_unexpected(make_error_code(Error::InterfaceBusy));
        if (copy)
        {
            m_owned_write_buffer.assign(data.begin(), data.end());
            data = m_owned_write_buffer;
        }
        ++m_write_generation;
        if (generation)
            *generation = m_write_generation;
        m_write_active.store(true, std::memory_order_release);
        m_write_callback = std::move(callback);
        m_write_size = data.size();
        const std::size_t mps = m_endpoint_info.maximum_packet_size_out;
        const bool packet_aligned = mps > 0 && !data.empty() &&
                                    ((mps & (mps - 1U)) == 0U ? (data.size() & (mps - 1U)) == 0U
                                                              : (data.size() % mps) == 0U);
        const bool append_zlp = options.append_zero_length_packet && packet_aligned;
#ifdef __linux__
        m_write_transfer->flags = append_zlp ? LIBUSB_TRANSFER_ADD_ZERO_PACKET : 0;
#else
        m_write_needs_zlp = append_zlp;
        m_write_cancelled = false;
#endif
        libusb_fill_bulk_transfer(m_write_transfer, m_handle, m_config.bulk_interface.endpoint_out,
                                  const_cast<unsigned char*>(data.data()),
                                  static_cast<int>(data.size()), write_completed, this, 0);
        m_write_submitted.store(true, std::memory_order_release);
        const int result = libusb_submit_transfer(m_write_transfer);
        if (result != LIBUSB_SUCCESS)
        {
            m_write_submitted.store(false, std::memory_order_release);
            m_write_callback = {};
            m_owned_write_buffer.clear();
            m_write_active.store(false, std::memory_order_release);
            if (result == LIBUSB_ERROR_NO_DEVICE)
            {
                m_disconnect_pending.store(true);
                wake_event_thread();
            }
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
            return tl::make_unexpected(detail::from_libusb_error(result));
        }
        ASTRIAL_USB_STAT_ADD(m_writes_submitted, 1);
        return {};
    }

    tl::expected<void, std::error_code>
    write(std::span<const uint8_t> data, std::chrono::milliseconds timeout, WriteOptions options)
    {
        if (s_event_owner == this)
            return tl::make_unexpected(
                std::make_error_code(std::errc::resource_deadlock_would_occur));
        if (timeout.count() <= 0)
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));

        auto done = std::make_shared<std::promise<std::error_code>>();
        auto future = done->get_future();
        uint64_t generation;
        auto submitted = submit_write(
            data, [done](const std::error_code& error, std::size_t) { done->set_value(error); },
            options, false, &generation);
        if (!submitted)
            return submitted;

        const auto deadline = std::chrono::steady_clock::now() + timeout;
        auto owner_lock = lock_manual_events();
        if (!m_config.run_event_thread)
        {
            while (future.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
            {
                auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    break;
                if (m_stopping.load(std::memory_order_acquire))
                {
                    // A manual-mode callback may close the device while polling.
                    cancel_write(generation);
                    EventOwnerGuard owner(this);
                    handle_events();
                }
                else
                    (void)poll_once(
                        std::chrono::duration_cast<std::chrono::microseconds>(deadline - now));
            }
        }
        if (future.wait_until(deadline) != std::future_status::ready)
        {
            // The slot can be reused before this waiter wakes. Only cancel our submission.
            cancel_write(generation);
            if (!m_config.run_event_thread)
            {
                EventOwnerGuard owner(this);
                while (future.wait_for(std::chrono::seconds{0}) != std::future_status::ready)
                    handle_events();
            }
            else
                future.wait();
            return tl::make_unexpected(make_error_code(Error::TransferTimeout));
        }
        if (auto error = future.get())
            return tl::make_unexpected(error);
        return {};
    }

    template <typename Byte>
    tl::expected<std::size_t, std::error_code> control_transfer(const ControlSetup& setup,
                                                                std::span<Byte> data,
                                                                std::chrono::milliseconds timeout)
    {
        if (s_event_owner == this)
            return tl::make_unexpected(
                std::make_error_code(std::errc::resource_deadlock_would_occur));
        const bool in = (setup.request_type & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN;
        if ((in && std::is_const_v<Byte>) || data.size() > UINT16_MAX || timeout.count() <= 0 ||
            timeout.count() > UINT_MAX)
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));

        const auto deadline = std::chrono::steady_clock::now() + timeout;
        std::unique_lock manual(m_manual_event_mutex, std::defer_lock);
        if (!m_config.run_event_thread && !manual.try_lock_until(deadline))
            return tl::make_unexpected(make_error_code(Error::TransferTimeout));

        std::vector<uint8_t> packet(LIBUSB_CONTROL_SETUP_SIZE + data.size());
        libusb_fill_control_setup(packet.data(), setup.request_type, setup.request, setup.value,
                                  setup.index, static_cast<uint16_t>(data.size()));
        auto* payload = packet.data() + LIBUSB_CONTROL_SETUP_SIZE;
        if (!in)
            std::copy(data.begin(), data.end(), payload);

        std::unique_ptr<libusb_transfer, decltype(&libusb_free_transfer)> transfer(
            libusb_alloc_transfer(0), libusb_free_transfer);
        if (!transfer)
            return tl::make_unexpected(make_error_code(Error::IoError));
        ControlRequest request{*this, transfer.get()};
        std::unique_lock lock(m_device_mutex);
        if (m_stopping.load() || state() != State::Connected)
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        libusb_fill_control_transfer(transfer.get(), m_handle, packet.data(), control_completed,
                                     &request, static_cast<unsigned int>(timeout.count()));
        m_controls.push_back(&request);
        const int result = libusb_submit_transfer(transfer.get());
        if (result != LIBUSB_SUCCESS)
        {
            m_controls.pop_back();
            if (result == LIBUSB_ERROR_NO_DEVICE)
            {
                // Only the event owner may cancel reads or run disconnect callbacks.
                m_disconnect_pending.store(true);
                lock.unlock();
                if (manual.owns_lock())
                {
                    EventOwnerGuard owner(this);
                    process_disconnect();
                }
                else
                    wake_event_thread();
            }
            return tl::make_unexpected(detail::from_libusb_error(result));
        }

        const bool timed_out = wait_control(request, deadline, lock);
        lock.unlock();
        if (timed_out)
            return tl::make_unexpected(make_error_code(Error::TransferTimeout));
        if (auto error = detail::from_transfer_status(transfer->status))
            return tl::make_unexpected(error);
        const auto bytes = static_cast<std::size_t>(transfer->actual_length);
        if (bytes > data.size())
            return tl::make_unexpected(make_error_code(Error::TransferOverflow));
        if constexpr (!std::is_const_v<Byte>)
        {
            if (in && bytes)
                std::copy_n(payload, bytes, data.begin());
        }
        return bytes;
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

    [[nodiscard]] State state() const noexcept { return m_state.load(std::memory_order_acquire); }

    [[nodiscard]] EndpointInfo endpoint_info() const noexcept
    {
        std::lock_guard device_lock(m_device_mutex);
        return m_endpoint_info;
    }

    [[nodiscard]] ReadBufferInfo read_buffer_info() const noexcept
    {
        ReadBufferInfo info;
        if (m_owned_reads.load(std::memory_order_acquire))
        {
            info.buffer_size = m_owned_buffer_size.load(std::memory_order_relaxed);
            info.depth = m_config.read_queue_depth;
            info.page_aligned = true;
            info.zero_copy = m_owned_zero_copy.load(std::memory_order_relaxed);
        }
        return info;
    }

#if ASTRIAL_USB_HAS_STATS
    [[nodiscard]] Stats stats() const noexcept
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
            m_state.store(State::Closed, std::memory_order_release);
            cancel_controls();
            wake_event_thread();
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

        auto owner_lock = lock_manual_events();
        if (m_cleanup_done)
            return;
        m_cleanup_done = true;
        if (!m_config.run_event_thread && m_context != nullptr)
        {
            EventOwnerGuard owner_guard(this);
            drain_transfers();
        }
        std::lock_guard lifecycle_lock(m_read_lifecycle_mutex);
        release_owned_buffers();
        for (const auto& slot : m_read_slots)
        {
            libusb_free_transfer(slot->transfer);
        }
        m_read_slots.clear();
        {
            // A timed-out caller can still be returning from libusb_cancel_transfer.
            std::lock_guard lock(m_device_mutex);
            if (m_write_transfer)
                libusb_free_transfer(std::exchange(m_write_transfer, nullptr));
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
            return tl::make_unexpected(make_error_code(Error::NotSupported));
        }
        if (s_event_owner == this)
            return tl::make_unexpected(
                std::make_error_code(std::errc::resource_deadlock_would_occur));
        auto owner_lock = lock_manual_events();
        if (m_stopping.load(std::memory_order_acquire) || m_context == nullptr)
        {
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        }

        return poll_once(timeout);
    }

  private:
    tl::expected<bool, std::error_code> poll_once(std::chrono::microseconds timeout)
    {
        EventOwnerGuard owner_guard(this);
        int completed = 0;
        PollCompletedGuard completed_guard(m_poll_completed, completed);
        process_disconnect();

        if (m_read_state.load(std::memory_order_acquire) == ReadState::StopRequested)
            drain_reads(ReadState::Idle);
        else if (state() == State::Connected && can_arm_reads())
            arm_reads();
        else if (state() == State::Reconnecting &&
                 std::chrono::steady_clock::now() >= m_next_reconnect && m_handle == nullptr)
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
        const int result = libusb_handle_events_timeout_completed(m_context, &tv, completed_arg);
        if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_INTERRUPTED)
        {
            const auto error = detail::from_libusb_error(result);
            mark_disconnected(error);
            process_disconnect();
            return tl::make_unexpected(error);
        }
        process_disconnect();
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
        ~EventOwnerGuard() { s_event_owner = m_previous; }
        EventOwnerGuard(const EventOwnerGuard&) = delete;
        EventOwnerGuard& operator=(const EventOwnerGuard&) = delete;

      private:
        Impl* m_previous{};
    };

    class PollCompletedGuard
    {
      public:
        PollCompletedGuard(int*& target, int& flag) noexcept : m_target(target), m_previous(target)
        {
            m_target = &flag;
        }
        ~PollCompletedGuard() { m_target = m_previous; }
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
            return tl::make_unexpected(detail::from_libusb_error(static_cast<int>(count)));
        }

        std::error_code last_error = Error::DeviceNotFound;
        for (ssize_t index = 0; index < count; ++index)
        {
            libusb_device_descriptor descriptor{};
            if (libusb_get_device_descriptor(devices[index], &descriptor) != LIBUSB_SUCCESS ||
                descriptor.idVendor != m_config.device.vendor_id ||
                descriptor.idProduct != m_config.device.product_id ||
                !detail::matches_port_path(devices[index], m_config.device.port_path))
            {
                continue;
            }

            libusb_device_handle* candidate{};
            const int open_result = libusb_open(devices[index], &candidate);
            if (open_result != LIBUSB_SUCCESS)
            {
                last_error = detail::from_libusb_error(open_result);
                continue;
            }

            if (!m_config.device.serial_number.empty() &&
                detail::read_string(candidate, descriptor.iSerialNumber) !=
                    m_config.device.serial_number)
            {
                libusb_close(candidate);
                continue;
            }

            auto endpoint_info = detail::inspect_interfaces(
                devices[index], m_interfaces, m_control_only ? nullptr : &m_config.bulk_interface);
            if (!endpoint_info)
            {
                last_error = endpoint_info.error();
                libusb_close(candidate);
                continue;
            }

            if (m_config.auto_detach_kernel_driver)
            {
                const int detach_result = libusb_set_auto_detach_kernel_driver(candidate, 1);
                if (detach_result != LIBUSB_SUCCESS && detach_result != LIBUSB_ERROR_NOT_SUPPORTED)
                {
                    last_error = detail::from_libusb_error(detach_result);
                    libusb_close(candidate);
                    continue;
                }
            }

            std::size_t claimed = 0;
            for (auto number : m_interfaces)
            {
                const int result = libusb_claim_interface(candidate, number);
                if (result != LIBUSB_SUCCESS)
                {
                    last_error = detail::from_libusb_error(result);
                    break;
                }
                ++claimed;
            }
            if (claimed != m_interfaces.size())
            {
                release_interfaces(candidate, claimed);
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

    void release_interfaces(libusb_device_handle* handle, std::size_t count) const
    {
        while (count > 0)
            (void)libusb_release_interface(handle, m_interfaces[--count]);
    }

    void close_handle()
    {
        std::lock_guard device_lock(m_device_mutex);
        if (m_handle == nullptr)
            return;
        release_interfaces(m_handle, m_interfaces.size());
        libusb_close(m_handle);
        m_handle = nullptr;
    }

    tl::expected<void, std::error_code> enable_reads()
    {
        m_reads_paused.store(false, std::memory_order_relaxed);
        ReadState idle = ReadState::Idle;
        if (!m_read_state.compare_exchange_strong(idle, ReadState::Running))
            return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
        if (m_config.run_event_thread)
        {
            wake_event_thread();
        }
        else if (s_event_owner != this && can_arm_reads())
        {
            EventOwnerGuard owner_guard(this);
            arm_reads();
        }
        return {};
    }

    bool reads_active() const
    {
        return std::any_of(m_read_slots.begin(), m_read_slots.end(),
                           [](const auto& slot) { return slot->submitted; });
    }

    void cancel_reads()
    {
        for (const auto& slot : m_read_slots)
        {
            if (slot->submitted && libusb_cancel_transfer(slot->transfer) == LIBUSB_SUCCESS)
                ASTRIAL_USB_STAT_ADD(m_cancellations, 1);
        }
    }

    static void LIBUSB_CALL control_completed(libusb_transfer* transfer)
    {
        auto& request = *static_cast<ControlRequest*>(transfer->user_data);
        auto& self = request.owner;
        if (self.m_poll_completed)
            *self.m_poll_completed = 1;
        std::unique_lock lock(self.m_device_mutex);
        std::erase(self.m_controls, &request);
        if (transfer->status == LIBUSB_TRANSFER_NO_DEVICE)
        {
            // The transfer has retired; neither a deadline nor close() from
            // on_disconnect should attempt to cancel it during the callback.
            request.cancelling = true;
            lock.unlock();
            self.mark_disconnected(Error::DeviceDisconnected);
            lock.lock();
        }
        request.done = true;
        request.completed.notify_one();
    }

    static void cancel_control(ControlRequest& request)
    {
        if (!request.cancelling)
        {
            request.cancelling = true;
            (void)libusb_cancel_transfer(request.transfer);
        }
    }

    void cancel_controls()
    {
        std::lock_guard lock(m_device_mutex);
        for (auto* request : m_controls)
            cancel_control(*request);
    }

    bool controls_active() const
    {
        std::lock_guard lock(m_device_mutex);
        return !m_controls.empty();
    }

    // Manual callers hold the event lock throughout, but never the device
    // lock while dispatching callbacks. Cancellation still needs a completion.
    bool wait_control(ControlRequest& request, std::chrono::steady_clock::time_point deadline,
                      std::unique_lock<std::mutex>& lock)
    {
        const auto done = [&] { return request.done; };
        if (m_config.run_event_thread)
        {
            if (request.completed.wait_until(lock, deadline, done))
                return false;
        }
        else
        {
            while (!done())
            {
                const auto now = std::chrono::steady_clock::now();
                if (now >= deadline)
                    break;
                lock.unlock();
                (void)poll_once(
                    std::chrono::duration_cast<std::chrono::microseconds>(deadline - now));
                lock.lock();
            }
            if (done())
                return false;
        }

        const bool timed_out = !request.cancelling;
        cancel_control(request);
        if (m_config.run_event_thread)
            request.completed.wait(lock, done);
        else
        {
            EventOwnerGuard owner(this);
            while (!done())
            {
                lock.unlock();
                handle_events();
                lock.lock();
            }
        }
        return timed_out;
    }

    void cancel_write(std::optional<uint64_t> generation = std::nullopt)
    {
        // Wait for an accepted cross-thread submit before trying to cancel it.
        std::lock_guard lock(m_device_mutex);
        if (generation && *generation != m_write_generation)
            return;
#ifndef __linux__
        m_write_cancelled = true;
#endif
        if (m_write_submitted.load(std::memory_order_acquire) &&
            libusb_cancel_transfer(m_write_transfer) == LIBUSB_SUCCESS)
            ASTRIAL_USB_STAT_ADD(m_cancellations, 1);
    }

    void wake_event_thread()
    {
        std::lock_guard lock(m_wake_mutex);
        if (m_context != nullptr)
            libusb_interrupt_event_handler(m_context);
    }

    void handle_events()
    {
        timeval timeout = state() == State::Reconnecting ? timeval{0, 10000} : timeval{1, 0};
        const int result = libusb_handle_events_timeout_completed(m_context, &timeout, nullptr);
        if (result != LIBUSB_SUCCESS && result != LIBUSB_ERROR_INTERRUPTED)
            mark_disconnected(detail::from_libusb_error(result));
    }

    // Called only by the event thread, outside libusb callbacks. No submit
    // can overlap the cancellation pass. Acknowledge only after every buffer
    // has been returned and its callback has finished.
    void drain_reads(ReadState next)
    {
        cancel_reads();
        while (reads_active())
            handle_events();
        if (m_read_state.exchange(next) == ReadState::StopRequested)
            m_read_state.notify_one();
    }

    void event_loop()
    {
        s_event_owner = this;
        while (!m_stopping.load(std::memory_order_acquire))
        {
            process_disconnect();
            if (m_read_state.load(std::memory_order_acquire) == ReadState::StopRequested)
                drain_reads(ReadState::Idle);
            else if (state() == State::Connected)
                arm_reads();
            else if (state() == State::Reconnecting &&
                     std::chrono::steady_clock::now() >= m_next_reconnect && m_handle == nullptr)
                attempt_reconnect();

            handle_events();
        }

        drain_transfers();
        s_event_owner = nullptr;
    }

    void drain_transfers()
    {
        cancel_controls();
        cancel_write();
        drain_reads(ReadState::Closed);
        while (m_write_active.load(std::memory_order_acquire) || controls_active())
            handle_events();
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
                allocation.pointer = detail::allocate_page_aligned(size);
                allocation.dev_mem = false;
            }
            if (allocation.pointer == nullptr)
            {
                free_owned_buffers();
                return false;
            }
            all_dev_mem = all_dev_mem && allocation.dev_mem;
            m_owned_allocations.push_back(allocation);
            m_read_slots[index]->owned_storage = {static_cast<std::uint8_t*>(allocation.pointer),
                                                  size};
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
            if (allocation.pointer == nullptr)
                continue;
            if (allocation.dev_mem && m_handle != nullptr)
            {
                (void)libusb_dev_mem_free(m_handle, static_cast<unsigned char*>(allocation.pointer),
                                          allocation.size);
            }
            else
            {
                detail::free_page_aligned(allocation.pointer);
            }
        }
        m_owned_allocations.clear();
        for (auto& slot : m_read_slots)
            slot->owned_storage = {};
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
               !m_stopping.load(std::memory_order_acquire) && state() == State::Connected &&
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
            if (slot.buffer.bytes.empty())
                return;
            m_reads_paused.store(false, std::memory_order_relaxed);
            if (!can_arm_reads()) // The provider itself may have closed us.
            {
                deliver_read(slot, Error::TransferCancelled, 0);
                return;
            }
        }
        if (slot.buffer.bytes.size() > static_cast<std::size_t>(INT_MAX))
        {
            deliver_read(slot, Error::InvalidArgument, 0);
            return;
        }

        libusb_fill_bulk_transfer(
            slot.transfer, m_handle, m_config.bulk_interface.endpoint_in, slot.buffer.bytes.data(),
            static_cast<int>(slot.buffer.bytes.size()), read_completed, &slot, 0);
        const int result = libusb_submit_transfer(slot.transfer);
        if (result != LIBUSB_SUCCESS)
        {
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
            deliver_read(slot, detail::from_libusb_error(result), 0);
            if (result == LIBUSB_ERROR_NO_DEVICE)
                mark_disconnected(Error::DeviceDisconnected);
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
                if (!can_arm_reads())
                    break;
                arm_read(*slot);
            }
        }
    }

    static void LIBUSB_CALL read_completed(libusb_transfer* transfer)
    {
        auto& slot = *static_cast<ReadSlot*>(transfer->user_data);
        Impl& self = *slot.owner;
        if (self.m_poll_completed != nullptr)
            *self.m_poll_completed = 1;
        const std::error_code error = (transfer->status == LIBUSB_TRANSFER_COMPLETED)
                                          ? std::error_code{}
                                          : detail::from_transfer_status(transfer->status);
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
        if (error != make_error_code(Error::TransferCancelled))
        {
            ASTRIAL_USB_STAT_ADD(self.m_errors, 1);
        }
        if (error == make_error_code(Error::DeviceDisconnected))
        {
            self.mark_disconnected(error);
        }
    }

    void deliver_read(ReadSlot& slot, const std::error_code& error, std::size_t size)
    {
        auto buffer = std::exchange(slot.buffer, {});
        if (m_owned_reads.load(std::memory_order_acquire))
        {
            const std::size_t valid = size < buffer.bytes.size() ? size : buffer.bytes.size();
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
        std::error_code error = (transfer->status == LIBUSB_TRANSFER_COMPLETED)
                                    ? std::error_code{}
                                    : detail::from_transfer_status(transfer->status);
#ifndef __linux__
        if (!error && m_write_needs_zlp)
        {
            m_write_needs_zlp = false;
            std::lock_guard lock(m_device_mutex);
            if (m_write_cancelled || state() != State::Connected)
                error = Error::TransferCancelled;
            else
            {
                libusb_fill_bulk_transfer(m_write_transfer, m_handle,
                                          m_config.bulk_interface.endpoint_out, nullptr, 0,
                                          write_completed, this, 0);
                const int result = libusb_submit_transfer(m_write_transfer);
                if (result == LIBUSB_SUCCESS)
                    return;
                error = detail::from_libusb_error(result);
            }
        }
#endif
        if (m_poll_completed != nullptr)
            *m_poll_completed = 1;
        WriteCallback callback = std::move(m_write_callback);
        const std::size_t transferred = !error ? m_write_size : 0;
        m_write_size = 0;
        m_owned_write_buffer.clear();
        m_write_submitted.store(false, std::memory_order_release);
        if (error && error == make_error_code(Error::DeviceDisconnected))
        {
            mark_disconnected(error);
        }
        m_write_active.store(false, std::memory_order_release);
        if (callback)
            callback(error, transferred);
        ASTRIAL_USB_STAT_ADD(m_writes_completed, 1);
        if (!error)
        {
            ASTRIAL_USB_STAT_ADD(m_bytes_transmitted, transferred);
        }
        else if (error != make_error_code(Error::TransferCancelled))
        {
            ASTRIAL_USB_STAT_ADD(m_errors, 1);
        }
    }

    void mark_disconnected(const std::error_code& error)
    {
        State expected = State::Connected;
        const State target = m_config.auto_reconnect ? State::Reconnecting : State::Disconnected;
        if (!m_state.compare_exchange_strong(expected, target, std::memory_order_acq_rel))
        {
            return;
        }

        if (m_config.run_event_thread)
            wake_event_thread();
        cancel_reads();
        cancel_write();
        cancel_controls();
        m_disconnect_pending.store(false);
        m_next_reconnect = std::chrono::steady_clock::now() + m_config.reconnect_interval;

        std::function<void(const std::error_code&)> callback;
        {
            std::lock_guard lock(m_mutex);
            callback = m_disconnect_callback;
        }
        if (callback)
            callback(error);
    }

    // Only run outside libusb callbacks. Even without auto-reconnect, retire
    // the old handle once every transfer (including EP0) has drained.
    void process_disconnect()
    {
        if (m_disconnect_pending.load())
            mark_disconnected(Error::DeviceDisconnected);
        const auto current = state();
        if ((current != State::Reconnecting && current != State::Disconnected) || !m_handle ||
            m_write_active.load() || reads_active() || controls_active())
            return;
        std::unique_lock lifecycle_lock(m_read_lifecycle_mutex, std::try_to_lock);
        if (!lifecycle_lock)
            return;
        // DMA allocations belong to the old handle. Keep the requested size
        // so attempt_reconnect can allocate against the replacement.
        free_owned_buffers();
        close_handle();
    }

    void attempt_reconnect()
    {
        // stop_reads may hold this mutex waiting for our drain acknowledgment.
        std::unique_lock lifecycle_lock(m_read_lifecycle_mutex, std::try_to_lock);
        if (!lifecycle_lock)
            return;
        const bool owned = m_owned_reads.load(std::memory_order_acquire);
        const std::size_t owned_size = m_owned_buffer_size.load(std::memory_order_relaxed);
        auto result = open_matching_device();
        if (!result)
        {
            m_next_reconnect = std::chrono::steady_clock::now() + m_config.reconnect_interval;
            return;
        }

        // A read loop started while disconnected may have fallback buffers.
        if (owned && !m_owned_allocations.empty())
            free_owned_buffers();
        if (owned && !allocate_owned_buffers(owned_size))
        {
            // Out of memory: stop the read loop instead of submitting against
            // buffers that do not exist.
            m_read_state.store(ReadState::Idle);
            release_owned_buffers();
        }

        m_reads_paused.store(false, std::memory_order_relaxed);
        State expected = State::Reconnecting;
        if (!m_state.compare_exchange_strong(expected, State::Connected))
            return;
        lifecycle_lock.unlock();
        if (m_config.run_event_thread)
            wake_event_thread();
        ASTRIAL_USB_STAT_ADD(m_reconnects, 1);
        std::function<void()> callback;
        {
            std::lock_guard lock(m_mutex);
            callback = m_reconnect_callback;
        }
        if (callback)
            callback();
    }

    BulkConfig m_config;
    const bool m_control_only;
    std::vector<uint8_t> m_interfaces; // Claim order, primary first.
    libusb_context* m_context{};
    libusb_device_handle* m_handle{};
    EndpointInfo m_endpoint_info{};
    std::vector<std::unique_ptr<ReadSlot>> m_read_slots;
    libusb_transfer* m_write_transfer{};
    std::thread m_event_thread;
    inline static thread_local Impl* s_event_owner{};
    int* m_poll_completed{};
    std::timed_mutex m_manual_event_mutex;
    std::unique_lock<std::timed_mutex> lock_manual_events()
    {
        std::unique_lock lock(m_manual_event_mutex, std::defer_lock);
        if (!m_config.run_event_thread && s_event_owner != this)
            lock.lock();
        return lock;
    }
    std::mutex m_close_mutex;
    std::mutex m_wake_mutex;

    mutable std::mutex m_mutex;
    std::mutex m_read_lifecycle_mutex;
    // Protects m_handle and m_endpoint_info against the cross-thread write path.
    // The event thread touches both from its own thread when arming reads and
    // completing writes; async_write_borrowed(), endpoint_info(), handle
    // (re)open, cancel, and close acquire this mutex.
    mutable std::mutex m_device_mutex;
    std::vector<ControlRequest*> m_controls;
    std::atomic<bool> m_disconnect_pending{false};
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
    uint64_t m_write_generation{}; // protected by m_device_mutex
    std::vector<uint8_t> m_owned_write_buffer;
    std::size_t m_write_size{};
#ifndef __linux__
    bool m_write_needs_zlp{};
    bool m_write_cancelled{}; // protected by m_device_mutex
#endif
    std::atomic<State> m_state{State::Disconnected};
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
#ifdef _MSC_VER
#pragma warning(pop)
#endif

tl::expected<BulkDevice, std::error_code> BulkDevice::open(const BulkConfig& config)
{
    return open_session(config, false);
}

tl::expected<BulkDevice, std::error_code> BulkDevice::open_session(const BulkConfig& config,
                                                                   bool control_only)
{
    if (!detail::valid_config(config))
    {
        return tl::make_unexpected(make_error_code(Error::InvalidArgument));
    }

    auto implementation = std::make_unique<Impl>(config, control_only);
    auto result = implementation->initialize();
    if (!result)
        return tl::make_unexpected(result.error());
    return BulkDevice(std::move(implementation));
}

tl::expected<BulkDevice, std::error_code> BulkDevice::open(const DeviceInfo& device,
                                                           BulkConfig config)
{
    config.device.vendor_id = device.vendor_id;
    config.device.product_id = device.product_id;
    config.device.serial_number = device.serial_number;
    config.device.port_path = device.port_path;
    return open(config);
}

BulkDevice::BulkDevice(std::unique_ptr<Impl> implementation) : m_impl(std::move(implementation)) {}

BulkDevice::~BulkDevice() = default;
BulkDevice::BulkDevice(BulkDevice&&) noexcept = default;
BulkDevice& BulkDevice::operator=(BulkDevice&&) noexcept = default;

tl::expected<void, std::error_code> BulkDevice::start_reads(const ReadBufferConfig& config,
                                                            OwnedReadCallback callback)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    }
    return m_impl->start_reads(config, std::move(callback));
}

tl::expected<void, std::error_code> BulkDevice::start_reads_borrowed(ReadBufferProvider provider,
                                                                     ReadCallback callback)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    }
    return m_impl->start_reads_borrowed(std::move(provider), std::move(callback));
}

tl::expected<void, std::error_code> BulkDevice::stop_reads()
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    }
    return m_impl->stop_reads();
}

void BulkDevice::resume_reads()
{
    if (m_impl)
        m_impl->resume_reads();
}

tl::expected<void, std::error_code> BulkDevice::async_write_borrowed(std::span<const uint8_t> data,
                                                                     WriteCallback callback,
                                                                     WriteOptions options)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    }
    return m_impl->submit_write(data, std::move(callback), options, false);
}

tl::expected<void, std::error_code>
BulkDevice::async_write(std::span<const uint8_t> data, WriteCallback callback, WriteOptions options)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    return m_impl->submit_write(data, std::move(callback), options, true);
}

tl::expected<void, std::error_code> BulkDevice::write(std::span<const uint8_t> data,
                                                      std::chrono::milliseconds timeout,
                                                      WriteOptions options)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    return m_impl->write(data, timeout, options);
}

tl::expected<std::size_t, std::error_code>
BulkDevice::control_transfer(const ControlSetup& setup, std::span<uint8_t> data,
                             std::chrono::milliseconds timeout)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    return m_impl->control_transfer(setup, data, timeout);
}

tl::expected<std::size_t, std::error_code>
BulkDevice::control_transfer(const ControlSetup& setup, std::span<const uint8_t> data,
                             std::chrono::milliseconds timeout)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    return m_impl->control_transfer(setup, data, timeout);
}

void BulkDevice::on_disconnect(std::function<void(const std::error_code&)> callback)
{
    if (m_impl)
        m_impl->set_disconnect_callback(std::move(callback));
}

void BulkDevice::on_reconnect(std::function<void()> callback)
{
    if (m_impl)
        m_impl->set_reconnect_callback(std::move(callback));
}

State BulkDevice::state() const noexcept { return m_impl ? m_impl->state() : State::Closed; }

EndpointInfo BulkDevice::endpoint_info() const noexcept
{
    return m_impl ? m_impl->endpoint_info() : EndpointInfo{};
}

ReadBufferInfo BulkDevice::read_buffer_info() const noexcept
{
    return m_impl ? m_impl->read_buffer_info() : ReadBufferInfo{};
}

Stats BulkDevice::stats() const noexcept
{
#if ASTRIAL_USB_HAS_STATS
    if (m_impl)
        return m_impl->stats();
#endif
    return {};
}

void BulkDevice::close()
{
    if (m_impl)
        m_impl->close();
}

tl::expected<bool, std::error_code> BulkDevice::poll_events(std::chrono::microseconds timeout)
{
    if (!m_impl)
    {
        return tl::make_unexpected(make_error_code(Error::DeviceDisconnected));
    }
    return m_impl->poll_events(timeout);
}

BulkDeviceBuilder BulkDevice::builder() { return {}; }
bool BulkDevice::is_open() const noexcept { return state() == ConnectionState::Connected; }
tl::expected<BulkDevice, std::error_code> BulkDeviceBuilder::open() const
{
    return BulkDevice::open(m_config);
}
tl::expected<BulkDevice, std::error_code> BulkDeviceBuilder::open(const DeviceInfo& device) const
{
    return BulkDevice::open(device, m_config);
}

BulkDeviceBuilder& BulkDeviceBuilder::vendor_id(uint16_t vid)
{
    m_config.device.vendor_id = vid;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::product_id(uint16_t pid)
{
    m_config.device.product_id = pid;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::device(uint16_t vid, uint16_t pid)
{
    m_config.device.vendor_id = vid;
    m_config.device.product_id = pid;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::serial_number(std::string serial)
{
    m_config.device.serial_number = std::move(serial);
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::port_path(std::vector<uint8_t> path)
{
    m_config.device.port_path = std::move(path);
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::interface_number(uint8_t number)
{
    m_config.bulk_interface.interface_number = number;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::extra_interface(uint8_t number)
{
    m_config.extra_interfaces.push_back(number);
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::extra_interfaces(std::vector<uint8_t> numbers)
{
    m_config.extra_interfaces = std::move(numbers);
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::endpoints(uint8_t in, uint8_t out)
{
    m_config.bulk_interface.endpoint_in = in;
    m_config.bulk_interface.endpoint_out = out;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::read_queue_depth(std::size_t depth)
{
    m_config.read_queue_depth = depth;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::auto_detach_kernel_driver(bool enable)
{
    m_config.auto_detach_kernel_driver = enable;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::auto_reconnect(bool enable,
                                                     std::chrono::milliseconds interval)
{
    m_config.auto_reconnect = enable;
    m_config.reconnect_interval = interval;
    return *this;
}

BulkDeviceBuilder& BulkDeviceBuilder::run_event_thread(bool enable)
{
    m_config.run_event_thread = enable;
    return *this;
}
} // namespace astrial::usb
