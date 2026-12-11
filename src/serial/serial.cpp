/* SPDX-License-Identifier: ISC */

#include <astrial/serial/serial.hpp>
#include <astrial/serial/builder.hpp>
#include "detail/port_config.hpp"
#include "detail/serial_control.hpp"

#include <asio.hpp>
#include <algorithm>
#include <array>
#include <atomic>
#include <condition_variable>
#include <thread>
#include <future>
#include <mutex>
#include <optional>
#include <type_traits>
#include <utility>

#ifdef __APPLE__
#include <termios.h>
#endif

namespace astrial
{
class Serial::Impl
{
  public:
    asio::io_context m_ctx;
    asio::serial_port m_port;
    std::string m_port_name;
    uint32_t m_baud_rate{};
    Parity m_parity{};
    StopBits m_stop_bits{};
    DataBits m_data_bits{DataBits::Eight};
    FlowControl m_flow_control{FlowControl::None};
    std::unique_ptr<asio::executor_work_guard<asio::io_context::executor_type>> m_work_guard;

    asio::steady_timer m_reconnect_timer;
    asio::steady_timer m_pinout_timer;
    asio::steady_timer m_break_timer;
    std::mutex m_write_mutex; // command admission vs close/work-guard release
    std::optional<bool> m_dtr;
    std::optional<bool> m_rts;
    bool m_break_enabled{false};
    bool m_break_pulse_active{false};
    ControlCallback m_break_callback;
    uint64_t m_break_generation{};
    PinoutCallback m_pinout_callback;
    std::optional<PinoutSignals> m_pinout_baseline;
    std::chrono::milliseconds m_pinout_interval{20};
    uint64_t m_pinout_generation{};

    std::mutex m_join_mutex;
    std::jthread m_thread;
    std::array<uint8_t, ASTRIAL_READ_BUFFER_LENGTH> m_rx_buffer{};

    struct SyncWaiter
    {
        std::mutex mutex;
        std::condition_variable cv;
        std::error_code error;
        bool done{false};
        std::atomic<uint32_t> refs{0}; // timed writes: one caller, one completion

        tl::expected<void, std::error_code> wait(std::optional<std::chrono::milliseconds> timeout)
        {
            std::unique_lock lock(mutex);
            const auto ready = [this] { return done; };
            if (!timeout)
                cv.wait(lock, ready);
            else if (!cv.wait_for(lock, *timeout, ready))
                return tl::make_unexpected(make_error_code(SerialError::WriteTimeout));
            if (error)
                return tl::make_unexpected(error);
            return {};
        }
    };

    struct AsyncWriteReq
    {
        std::vector<uint8_t> owned;
        std::span<const uint8_t> borrowed;
        WriteCallback callback;
        SyncWaiter* waiter{};
        bool pooled_waiter{};
        std::span<const uint8_t> bytes() const noexcept
        {
            return owned.empty() ? borrowed : std::span<const uint8_t>(owned);
        }
    };

    // All queue and pool operations are serialized with admission and close.
    class WriteQueue
    {
        std::vector<AsyncWriteReq> slots{64}; // power of two
        std::size_t head{}, count{};

      public:
        bool empty() const { return count == 0; }

        void push(AsyncWriteReq&& req)
        {
            if (count == slots.size())
            {
                std::vector<AsyncWriteReq> larger(2 * count);
                for (std::size_t i = 0; i < count; ++i)
                    larger[i] = std::move(slots[(head + i) & (count - 1)]);
                slots.swap(larger);
                head = 0;
            }
            slots[(head + count++) & (slots.size() - 1)] = std::move(req);
        }

        AsyncWriteReq pop()
        {
            auto req = std::exchange(slots[head], {});
            head = (head + 1) & (slots.size() - 1);
            --count;
            return req;
        }
    } m_write_queue;
    bool m_write_scheduled{false};
    static constexpr std::size_t kMaxTxBuffers = 32, kMaxSyncWaiters = 16;
    std::vector<std::vector<uint8_t>> m_tx_buf_pool;
    std::vector<std::unique_ptr<SyncWaiter>> m_sync_waiter_pool;

    // The batch, including Asio's buffer descriptors, lives until completion.
    static constexpr std::size_t kMaxWriteBatch = 16;
    std::array<AsyncWriteReq, kMaxWriteBatch> m_active_batch;
    std::array<asio::const_buffer, kMaxWriteBatch> m_active_buffers;
    std::size_t m_active_count{}, m_active_offset{};

    std::function<void(std::span<const uint8_t>)> m_data_callback;
    ReadBufferProvider m_read_buffer_provider;
    ReadCallback m_read_callback;
    std::optional<std::pair<ReadBufferProvider, ReadCallback>> m_next_reader;
    std::function<void(const asio::error_code& code)> m_disconnect_callback;
    std::function<void()> m_reconnect_callback;

    enum class ReadMode
    {
        None,
        Buffered,
        Borrowed
    };
    ReadMode m_read_mode{ReadMode::None};
    bool m_read_started{false};
    bool m_read_paused{false};
    bool m_auto_reconnect{true};
    std::chrono::milliseconds m_reconnect_interval{std::chrono::seconds(2)};
    std::atomic<SerialState> m_state{SerialState::Disconnected};
    std::atomic<bool> m_is_closed_by_user{false};

    Impl()
        : m_ctx(1), m_port(m_ctx), m_reconnect_timer(m_ctx), m_pinout_timer(m_ctx),
          m_break_timer(m_ctx)
    {
        m_tx_buf_pool.reserve(kMaxTxBuffers);
        m_sync_waiter_pool.reserve(kMaxSyncWaiters);
    }

    ~Impl() { close(); }

    void drain_all_writes(const std::error_code& ec)
    {
        for (;;)
        {
            AsyncWriteReq req;
            {
                std::lock_guard lock(m_write_mutex);
                if (m_write_queue.empty())
                {
                    m_write_scheduled = false;
                    return;
                }
                req = m_write_queue.pop();
            }
            finish_write(req, ec, 0);
        }
    }

    void close_transport()
    {
        if (!m_port.is_open())
            return;

        asio::error_code ignored;
        m_port.cancel(ignored);
#ifdef __APPLE__
        // Cancel stops Asio operations, not bytes already queued in the TTY.
        // Discard those bytes so close need not wait for a stalled peer.
        ::tcflush(m_port.native_handle(), TCOFLUSH);
#endif
        m_port.close(ignored);
    }

    void close_on_context()
    {
        m_state.store(ConnectionState::Closed);
        m_reconnect_timer.cancel();
        auto break_callback = stop_controls();

        close_transport();

        if (m_active_count == 0)
        {
            drain_all_writes(asio::error::operation_aborted);
        }
        if (break_callback)
            break_callback(asio::error::operation_aborted);
    }

    void close()
    {
        const bool on_context = m_ctx.get_executor().running_in_this_thread();
        bool close_inline = false;
        {
            std::lock_guard lock(m_write_mutex);
            const bool first_close = !m_is_closed_by_user.exchange(true, std::memory_order_acq_rel);
            if (first_close)
            {
                if (on_context || !m_thread.joinable())
                    close_inline = true;
                else
                    asio::post(m_ctx, [this] { close_on_context(); });
            }
            m_work_guard.reset();
        }
        if (close_inline)
            close_on_context();
        if (!on_context)
        {
            std::lock_guard lock(m_join_mutex);
            if (m_thread.joinable())
                m_thread.join();
        }
    }

    void handle_disconnection(const std::error_code& ec)
    {
        // filter error
        if (ec == asio::error::operation_aborted)
        {
            // Port was intentionally closed (e.g. Serial::close()): do not
            // notify or attempt reconnect.
            return;
        }

        // Ignore re-entrant notifications: a physical unplug can surface on
        // both the read and an in-flight write completion, and we only want a
        // single on_disconnect / reconnect sequence.
        if (m_state.load(std::memory_order_acquire) != SerialState::Connected)
        {
            return;
        }

        // Cancel control work before closing; callbacks see the disconnected
        // state, and no BREAK or sampled baseline leaks into a new connection.
        auto break_callback = stop_controls();
        close_transport();
        m_state.store(SerialState::Disconnected, std::memory_order_release);

        drain_all_writes(ec);
        if (break_callback)
            break_callback(ec);
        // notifying user
        if (m_disconnect_callback)
        {
            m_disconnect_callback(ec);
        }

        // reconnect if needed
        if (m_auto_reconnect && !m_is_closed_by_user.load(std::memory_order_acquire))
        {
            m_state.store(SerialState::Reconnecting, std::memory_order_release);
            schedule_reconnect();
        }
    }

    void schedule_reconnect()
    {
        if (m_is_closed_by_user)
            return;

        m_reconnect_timer.expires_after(m_reconnect_interval);
        m_reconnect_timer.async_wait(
            [this](const asio::error_code& timer_ec)
            {
                if (timer_ec) // timer was canceled, exiting
                {
                    return;
                }

                // Retire completions for the old handle before lending buffers
                // or accepting writes on the new connection.
                if (m_read_started || m_active_count)
                {
                    schedule_reconnect();
                    return;
                }

                // try re-opening port
                auto result = detail::try_configure_port(m_port, m_port_name, m_baud_rate, m_parity,
                                                         m_stop_bits, m_data_bits, m_flow_control);
                if (result)
                    result = restore_modem_outputs();
                if (!result)
                {
                    asio::error_code ignored;
                    m_port.close(ignored);
                    schedule_reconnect();
                    return;
                }
                m_state.store(SerialState::Connected, std::memory_order_release);
                start_read_loop();
                start_write_loop();
                restart_pinout_monitor();
                if (!m_is_closed_by_user && m_reconnect_callback)
                    m_reconnect_callback();
            });
    }

    void start_read_loop()
    {
        if (m_read_started || !m_port.is_open())
            return;

        if (m_read_mode == ReadMode::Borrowed)
        {
            if (!m_read_buffer_provider || !m_read_callback)
                return;

            auto buffer = m_read_buffer_provider();
            if (buffer.empty())
            {
                m_read_paused = true;
                return;
            }

            m_read_paused = false;
            m_read_started = true;
            struct BorrowedReader
            {
                Impl& impl;
                void operator()(const asio::error_code& ec, std::size_t bytes) const
                {
                    impl.m_read_started = false;
                    impl.m_read_callback(ec, bytes);
                    if (impl.m_next_reader)
                    {
                        impl.m_read_buffer_provider = std::move(impl.m_next_reader->first);
                        impl.m_read_callback = std::move(impl.m_next_reader->second);
                        impl.m_next_reader.reset();
                    }
                    if (!ec || ec == asio::error::interrupted)
                        impl.start_read_loop();
                    else
                        impl.handle_disconnection(ec);
                }
            };
            m_port.async_read_some(asio::buffer(buffer.data(), buffer.size()),
                                   BorrowedReader{*this});
            return;
        }

        if (m_read_mode != ReadMode::Buffered || !m_data_callback)
            return;
        m_read_started = true;

        struct Reader
        {
            Impl& impl;

            void operator()(const asio::error_code& ec, std::size_t bytes)
            {
                impl.m_read_started = false;
                if (!ec)
                {
                    if (bytes > 0 && impl.m_data_callback)
                    {
                        impl.m_data_callback(
                            std::span<const uint8_t>(impl.m_rx_buffer.data(), bytes));
                    }
                    impl.start_read_loop();
                }
                else if (ec == asio::error::interrupted)
                {
                    impl.start_read_loop();
                }
                else
                {
                    if (ec == asio::error::operation_aborted &&
                        impl.m_is_closed_by_user.load(std::memory_order_acquire))
                    {
                        return;
                    }
                    impl.handle_disconnection(ec);
                }
            }
        };
        m_port.async_read_some(asio::buffer(m_rx_buffer), Reader{*this});
    }

    std::vector<uint8_t> copy_tx_locked(std::span<const uint8_t> data)
    {
        std::vector<uint8_t> buf;
        if (!m_tx_buf_pool.empty())
        {
            buf = std::move(m_tx_buf_pool.back());
            m_tx_buf_pool.pop_back();
        }
        buf.assign(data.begin(), data.end());
        return buf;
    }

    struct WriteStarter
    {
        Impl& impl;
        void operator()() const { impl.start_write_loop(); }
    };

    bool accepts_writes_locked() const
    {
        return !m_is_closed_by_user && m_state == ConnectionState::Connected;
    }

    void enqueue_locked(AsyncWriteReq&& req)
    {
        // Post under the admission lock, before close can release the work guard.
        if (!m_write_scheduled)
        {
            asio::post(m_ctx, WriteStarter{*this});
            m_write_scheduled = true;
        }
        m_write_queue.push(std::move(req));
    }

    void enqueue_async(std::span<const uint8_t> data, WriteCallback callback, bool copy)
    {
        {
            std::lock_guard lock(m_write_mutex);
            if (accepts_writes_locked())
            {
                AsyncWriteReq req;
                if (copy)
                    req.owned = copy_tx_locked(data);
                else
                    req.borrowed = data;
                req.callback = std::move(callback);
                enqueue_locked(std::move(req));
                return;
            }
        }
        if (callback)
            callback(SerialError::DeviceDisconnected, 0);
    }

    void start_write_loop()
    {
        if (m_active_count)
            return;
        {
            std::lock_guard lock(m_write_mutex);
            if (m_write_queue.empty() || !accepts_writes_locked())
            {
                m_write_scheduled = false;
                return;
            }
            m_write_scheduled = true;
            do
                m_active_batch[m_active_count++] = m_write_queue.pop();
            while (m_active_count < kMaxWriteBatch && !m_write_queue.empty());
        }
        submit_active_write();
    }

    struct WriteHandler
    {
        Impl& impl;
        void operator()(const asio::error_code& ec, std::size_t transferred) const
        {
            impl.on_write(ec, transferred);
        }
    };

    void submit_active_write()
    {
        if (m_active_count == 1)
        {
            const auto bytes = m_active_batch[0].bytes().subspan(m_active_offset);
            asio::async_write(m_port, asio::buffer(bytes.data(), bytes.size()),
                              WriteHandler{*this});
            return;
        }

        auto skip = m_active_offset;
        std::size_t count = 0;
        for (std::size_t i = 0; i < m_active_count; ++i)
        {
            auto bytes = m_active_batch[i].bytes();
            if (skip >= bytes.size())
            {
                skip -= bytes.size();
                continue;
            }
            bytes = bytes.subspan(skip);
            skip = 0;
            m_active_buffers[count++] = asio::buffer(bytes.data(), bytes.size());
        }
        asio::async_write(m_port,
                          std::span<const asio::const_buffer>(m_active_buffers.data(), count),
                          WriteHandler{*this});
    }

    void release_sync_waiter(SyncWaiter* w)
    {
        if (w->refs.fetch_sub(1, std::memory_order_acq_rel) == 1)
        {
            std::unique_ptr<SyncWaiter> owner(w);
            std::lock_guard lock(m_write_mutex);
            if (!m_is_closed_by_user && m_sync_waiter_pool.size() < kMaxSyncWaiters)
                m_sync_waiter_pool.push_back(std::move(owner));
        }
    }

    void finish_write(AsyncWriteReq& req, const std::error_code& ec, std::size_t sent)
    {
        if (req.owned.capacity() && req.owned.capacity() <= 65536)
        {
            std::lock_guard lock(m_write_mutex);
            if (m_tx_buf_pool.size() < kMaxTxBuffers)
                m_tx_buf_pool.push_back(std::move(req.owned));
        }
        if (auto* w = req.waiter)
        {
            std::unique_lock lock(w->mutex);
            w->error = ec;
            w->done = true;
            if (req.pooled_waiter)
            {
                lock.unlock();
                w->cv.notify_one();
                release_sync_waiter(w);
            }
            else
            {
                // A stack waiter may be destroyed as soon as its caller
                // reacquires this lock. Notify before letting it go.
                w->cv.notify_one();
            }
        }
        else if (req.callback)
            req.callback(ec, sent);
    }

    void on_write(const asio::error_code& ec, std::size_t transferred)
    {
        m_active_offset += transferred;
        if (ec == asio::error::interrupted && !m_is_closed_by_user && m_port.is_open())
        {
            submit_active_write();
            return;
        }

        auto remaining = m_active_offset;
        bool failed = false;
        for (std::size_t i = 0; i < m_active_count; ++i)
        {
            auto& req = m_active_batch[i];
            const auto size = req.bytes().size();
            const auto sent = std::min(remaining, size);
            remaining -= sent;
            // Completed prefixes succeed; the failing request and its suffix
            // report the error, including the single-request/full-count case.
            failed |= ec && (sent < size || i + 1 == m_active_count);
            finish_write(req, failed ? ec : std::error_code{}, sent);
            req = {};
        }
        m_active_count = m_active_offset = 0;

        if (ec)
        {
            handle_disconnection(ec);
            drain_all_writes(ec);
        }
        else if (m_is_closed_by_user)
            drain_all_writes(asio::error::operation_aborted);
        else
            start_write_loop();
    }

    tl::expected<void, std::error_code> write(std::span<const uint8_t> data,
                                              std::optional<std::chrono::milliseconds> timeout)
    {
        if (m_ctx.get_executor().running_in_this_thread())
            return tl::make_unexpected(
                std::make_error_code(std::errc::resource_deadlock_would_occur));

        if (!timeout)
        {
            SyncWaiter waiter;
            {
                std::lock_guard lock(m_write_mutex);
                if (!accepts_writes_locked())
                    return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
                enqueue_locked({{}, data, {}, &waiter, false});
            }
            return waiter.wait(std::nullopt);
        }

        SyncWaiter* w;
        {
            std::lock_guard lock(m_write_mutex);
            if (!accepts_writes_locked())
                return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));

            auto buf = copy_tx_locked(data);
            std::unique_ptr<SyncWaiter> owner;
            if (m_sync_waiter_pool.empty())
                owner = std::make_unique<SyncWaiter>();
            else
            {
                owner = std::move(m_sync_waiter_pool.back());
                m_sync_waiter_pool.pop_back();
            }
            w = owner.get();
            w->error = {};
            w->done = false;
            w->refs.store(2, std::memory_order_relaxed);
            enqueue_locked({std::move(buf), {}, {}, w, true});
            owner.release();
        }
        auto result = w->wait(timeout);
        release_sync_waiter(w);
        return result;
    }

    // Admit commands before the work guard can be released. All accepted
    // commands complete even when another thread starts close concurrently.
    template <typename Task> auto run_on_context(Task task) -> std::invoke_result_t<Task>
    {
        using Result = std::invoke_result_t<Task>;
        if (m_ctx.get_executor().running_in_this_thread())
        {
            if (m_is_closed_by_user)
                return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
            return task();
        }
        auto completion = std::make_shared<std::promise<Result>>();
        auto future = completion->get_future();
        {
            std::lock_guard lock(m_write_mutex);
            if (m_is_closed_by_user || !m_thread.joinable())
                return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
            asio::post(m_ctx, [task = std::move(task), completion]() mutable
                       { completion->set_value(task()); });
        }
        return future.get();
    }

    tl::expected<void, std::error_code> restore_modem_outputs()
    {
        if (m_dtr)
        {
            auto result = detail::set_modem_output(m_port, true, *m_dtr);
            if (!result)
                return result;
        }
        if (m_rts && m_flow_control != FlowControl::Hardware)
            return detail::set_modem_output(m_port, false, *m_rts);
        return {};
    }

    tl::expected<void, std::error_code> apply_modem_output(bool dtr, bool asserted)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        if (!dtr && m_flow_control == FlowControl::Hardware)
            return tl::make_unexpected(make_error_code(SerialError::UnsupportedOperation));
        auto result = detail::set_modem_output(m_port, dtr, asserted);
        if (result)
            (dtr ? m_dtr : m_rts) = asserted;
        return result;
    }

    tl::expected<PinoutSignals, std::error_code> read_pinout()
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        return detail::read_pinout(m_port);
    }

    tl::expected<void, std::error_code> apply_break(bool enabled)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        if (m_break_pulse_active)
            return tl::make_unexpected(std::make_error_code(std::errc::operation_in_progress));
        auto result = detail::set_break(m_port, enabled);
        if (result)
            m_break_enabled = enabled;
        return result;
    }

    void start_break_pulse(std::chrono::milliseconds duration, ControlCallback callback)
    {
        auto reject = [&](const std::error_code& error)
        {
            if (callback)
                callback(error);
        };
        if (m_is_closed_by_user || !m_port.is_open())
        {
            reject(make_error_code(SerialError::DeviceDisconnected));
            return;
        }
        if (duration.count() <= 0)
        {
            reject(make_error_code(SerialError::InvalidArgument));
            return;
        }
        if (m_break_enabled || m_break_pulse_active)
        {
            reject(std::make_error_code(std::errc::operation_in_progress));
            return;
        }
        auto result = detail::set_break(m_port, true);
        if (!result)
        {
            reject(result.error());
            return;
        }
        m_break_enabled = true;
        m_break_pulse_active = true;
        m_break_callback = std::move(callback);
        const auto generation = ++m_break_generation;
        m_break_timer.expires_after(duration);
        m_break_timer.async_wait(
            [this, generation](const asio::error_code& error)
            {
                if (error || generation != m_break_generation)
                    return;
                auto result = detail::set_break(m_port, false);
                if (result)
                    m_break_enabled = false;
                m_break_pulse_active = false;
                auto callback = std::exchange(m_break_callback, {});
                if (callback)
                    callback(result ? std::error_code{} : result.error());
            });
    }

    ControlCallback stop_controls()
    {
        ++m_pinout_generation;
        m_pinout_timer.cancel();
        m_pinout_baseline.reset();
        ++m_break_generation;
        m_break_timer.cancel();
        if (m_break_enabled && m_port.is_open())
            (void)detail::set_break(m_port, false);
        m_break_enabled = false;
        m_break_pulse_active = false;
        return std::exchange(m_break_callback, {});
    }

    void schedule_pinout_poll()
    {
        if (!m_pinout_callback || !m_port.is_open() || m_is_closed_by_user)
            return;
        const auto generation = m_pinout_generation;
        m_pinout_timer.expires_after(m_pinout_interval);
        m_pinout_timer.async_wait(
            [this, generation](const asio::error_code& error)
            {
                if (error || generation != m_pinout_generation || m_is_closed_by_user)
                    return;
                auto result = read_pinout();
                auto callback = m_pinout_callback; // callback may unregister itself
                if (!result)
                {
                    m_pinout_baseline.reset();
                    if (callback)
                        callback(result.error(), PinoutSignals::None);
                    return;
                }
                const bool changed = m_pinout_baseline && *m_pinout_baseline != *result;
                m_pinout_baseline = *result;
                if (changed && callback)
                    callback({}, *result);
                if (generation == m_pinout_generation)
                    schedule_pinout_poll();
            });
    }

    void restart_pinout_monitor()
    {
        if (!m_pinout_callback)
            return;
        auto result = read_pinout();
        if (!result)
        {
            auto callback = m_pinout_callback;
            callback(result.error(), PinoutSignals::None);
            return;
        }
        m_pinout_baseline = *result;
        schedule_pinout_poll();
    }

    tl::expected<void, std::error_code> configure_pinout_monitor(PinoutCallback callback,
                                                                 std::chrono::milliseconds interval)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        std::optional<PinoutSignals> baseline;
        if (callback)
        {
            if (interval.count() <= 0)
                return tl::make_unexpected(make_error_code(SerialError::InvalidArgument));
            auto result = read_pinout();
            if (!result)
                return tl::make_unexpected(result.error());
            baseline = *result;
        }
        ++m_pinout_generation;
        m_pinout_timer.cancel();
        m_pinout_callback = std::move(callback);
        m_pinout_baseline = baseline;
        m_pinout_interval = interval;
        schedule_pinout_poll();
        return {};
    }

    tl::expected<void, std::error_code> apply_baud_rate(uint32_t rate)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        auto result = detail::set_baud_rate(m_port, rate);
        if (result)
            m_baud_rate = rate;
        return result;
    }

    tl::expected<void, std::error_code> apply_parity(Parity parity)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        auto result = detail::set_parity(m_port, parity);
        if (result)
            m_parity = parity;
        return result;
    }

    tl::expected<void, std::error_code> apply_stop_bits(StopBits stop_bits)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        auto result = detail::set_stop_bits(m_port, stop_bits);
        if (result)
            m_stop_bits = stop_bits;
        return result;
    }

    tl::expected<void, std::error_code> apply_data_bits(DataBits data_bits)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        auto result = detail::set_data_bits(m_port, data_bits);
        if (result)
            m_data_bits = data_bits;
        return result;
    }

    tl::expected<void, std::error_code> apply_flow_control(FlowControl flow_control)
    {
        if (!m_port.is_open())
            return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
        auto result = detail::set_flow_control(m_port, flow_control, m_rts);
        if (result)
        {
            m_flow_control = flow_control;
            if (flow_control == FlowControl::Hardware)
                m_rts.reset();
        }
        return result;
    }
};

tl::expected<Serial, std::error_code> SerialBuilder::open_configured(std::string_view name) const
{
    Serial serial;
    auto& impl = *serial.m_impl;

    auto result = detail::try_configure_port(impl.m_port, name, m_rate, m_parity, m_stop_bits,
                                             m_data_bits, m_flow_control);
    if (!result)
        return tl::make_unexpected(result.error());

    impl.m_port_name = name;
    impl.m_baud_rate = m_rate;
    impl.m_parity = m_parity;
    impl.m_stop_bits = m_stop_bits;
    impl.m_data_bits = m_data_bits;
    impl.m_flow_control = m_flow_control;
    impl.m_dtr = m_dtr;
    impl.m_rts = m_rts;
    result = impl.restore_modem_outputs();
    if (!result)
        return tl::make_unexpected(result.error());
    impl.m_auto_reconnect = m_auto_reconnect;
    impl.m_reconnect_interval = m_reconnect_interval;

    // background thread setup
    impl.m_work_guard =
        std::make_unique<asio::executor_work_guard<asio::io_context::executor_type>>(
            impl.m_ctx.get_executor());
    impl.m_state.store(SerialState::Connected, std::memory_order_release);
    impl.m_thread = std::jthread(
        [&impl]
        {
#ifdef _WIN32
            ::SetThreadPriority(::GetCurrentThread(), THREAD_PRIORITY_ABOVE_NORMAL);
#endif
            impl.m_ctx.run();
        });

    return serial;
}

Serial::~Serial() = default;
Serial::Serial(Serial&&) noexcept = default;
Serial& Serial::operator=(Serial&&) noexcept = default;

bool Serial::is_open() const noexcept { return state() == SerialState::Connected; }

SerialState Serial::state() const noexcept
{
    return m_impl && !m_impl->m_is_closed_by_user ? m_impl->m_state.load()
                                                  : ConnectionState::Closed;
}

tl::expected<void, std::error_code> Serial::set_baud_rate(const uint32_t rate)
{
    auto* impl = m_impl.get();
    if (!impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return impl->run_on_context([impl, rate] { return impl->apply_baud_rate(rate); });
}

tl::expected<void, std::error_code> Serial::set_parity(const Parity parity)
{
    auto* impl = m_impl.get();
    if (!impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return impl->run_on_context([impl, parity] { return impl->apply_parity(parity); });
}

tl::expected<void, std::error_code> Serial::set_stop_bits(const StopBits stop_bits)
{
    auto* impl = m_impl.get();
    if (!impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return impl->run_on_context([impl, stop_bits] { return impl->apply_stop_bits(stop_bits); });
}

tl::expected<void, std::error_code> Serial::set_data_bits(const DataBits data_bits)
{
    auto* impl = m_impl.get();
    if (!impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return impl->run_on_context([impl, data_bits] { return impl->apply_data_bits(data_bits); });
}

tl::expected<void, std::error_code> Serial::set_flow_control(const FlowControl flow_control)
{
    auto* impl = m_impl.get();
    if (!impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return impl->run_on_context([impl, flow_control]
                                { return impl->apply_flow_control(flow_control); });
}

void Serial::on_data(std::function<void(std::span<const uint8_t>)> callback)
{
    auto* impl = m_impl.get();
    if (!impl)
        return;
    asio::post(impl->m_ctx,
               [impl, cb = std::move(callback)]() mutable
               {
                   if (impl->m_read_mode == Impl::ReadMode::Borrowed)
                       return;
                   impl->m_read_mode = Impl::ReadMode::Buffered;
                   impl->m_data_callback = std::move(cb);
                   impl->start_read_loop();
               });
}

void Serial::on_data_borrowed(ReadBufferProvider provider, ReadCallback callback)
{
    auto* impl = m_impl.get();
    if (!impl)
        return;
    asio::post(impl->m_ctx,
               [impl, provider = std::move(provider), callback = std::move(callback)]() mutable
               {
                   if (impl->m_read_mode == Impl::ReadMode::Buffered)
                   {
                       if (callback)
                       {
                           callback(make_error_code(SerialError::InvalidArgument), 0);
                       }
                       return;
                   }
                   impl->m_read_mode = Impl::ReadMode::Borrowed;
                   // The provider and completion belong to the same loan.
                   if (impl->m_read_started)
                   {
                       impl->m_next_reader.emplace(std::move(provider), std::move(callback));
                       return;
                   }
                   impl->m_read_buffer_provider = std::move(provider);
                   impl->m_read_callback = std::move(callback);
                   impl->start_read_loop();
               });
}

void Serial::resume_read()
{
    auto* impl = m_impl.get();
    if (!impl)
        return;
    asio::post(impl->m_ctx,
               [impl]
               {
                   if (impl->m_read_mode == Impl::ReadMode::Borrowed && impl->m_read_paused)
                   {
                       impl->start_read_loop();
                   }
               });
}

tl::expected<void, std::error_code> Serial::write(std::span<const uint8_t> data)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return m_impl->write(data, std::nullopt);
}

tl::expected<void, std::error_code> Serial::write(std::span<const uint8_t> data,
                                                  std::chrono::milliseconds timeout)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    return m_impl->write(data, timeout);
}

void Serial::async_write(std::span<const uint8_t> data, WriteCallback callback)
{
    if (m_impl)
        m_impl->enqueue_async(data, std::move(callback), true);
    else if (callback)
        callback(SerialError::DeviceDisconnected, 0);
}

void Serial::async_write_borrowed(std::span<const uint8_t> data, WriteCallback callback)
{
    if (m_impl)
        m_impl->enqueue_async(data, std::move(callback), false);
    else if (callback)
        callback(SerialError::DeviceDisconnected, 0);
}

void Serial::close()
{
    if (m_impl)
        m_impl->close();
}

void Serial::on_disconnect(std::function<void(const std::error_code&)> callback)
{
    auto* impl = m_impl.get();
    if (!impl)
        return;
    asio::post(impl->m_ctx, [impl, cb = std::move(callback)]() mutable
               { impl->m_disconnect_callback = std::move(cb); });
}

void Serial::on_reconnect(std::function<void()> callback)
{
    auto* impl = m_impl.get();
    if (!impl)
        return;
    asio::post(impl->m_ctx, [impl, cb = std::move(callback)]() mutable
               { impl->m_reconnect_callback = std::move(cb); });
}

Serial::Serial() : m_impl(std::make_unique<Impl>()) {}

tl::expected<void, std::error_code> Serial::set_data_terminal_ready(bool asserted)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context([impl, asserted]
                                { return impl->apply_modem_output(true, asserted); });
}

tl::expected<void, std::error_code> Serial::set_request_to_send(bool asserted)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context([impl, asserted]
                                { return impl->apply_modem_output(false, asserted); });
}

tl::expected<PinoutSignals, std::error_code> Serial::pinout_signals()
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context([impl] { return impl->read_pinout(); });
}

tl::expected<bool, std::error_code> Serial::is_data_terminal_ready()
{
    return pinout_signals().map([](PinoutSignals signals)
                                { return has_signal(signals, PinoutSignals::DataTerminalReady); });
}

tl::expected<bool, std::error_code> Serial::is_request_to_send()
{
    return pinout_signals().map([](PinoutSignals signals)
                                { return has_signal(signals, PinoutSignals::RequestToSend); });
}

tl::expected<void, std::error_code> Serial::set_break_enabled(bool enabled)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context([impl, enabled] { return impl->apply_break(enabled); });
}

tl::expected<bool, std::error_code> Serial::is_break_enabled()
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context(
        [impl]() -> tl::expected<bool, std::error_code>
        {
            if (!impl->m_port.is_open())
                return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
            return impl->m_break_enabled;
        });
}

void Serial::async_send_break(std::chrono::milliseconds duration, ControlCallback callback)
{
    auto* impl = m_impl.get();
    if (impl)
    {
        std::lock_guard lock(impl->m_write_mutex);
        if (!impl->m_is_closed_by_user && impl->m_thread.joinable())
        {
            asio::post(impl->m_ctx, [impl, duration, callback = std::move(callback)]() mutable
                       { impl->start_break_pulse(duration, std::move(callback)); });
            return;
        }
    }
    if (callback)
        callback(make_error_code(SerialError::DeviceDisconnected));
}

tl::expected<void, std::error_code> Serial::send_break(std::chrono::milliseconds duration)
{
    if (!m_impl || m_impl->m_is_closed_by_user)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    if (m_impl->m_ctx.get_executor().running_in_this_thread())
        return tl::make_unexpected(std::make_error_code(std::errc::resource_deadlock_would_occur));
    auto completion = std::make_shared<std::promise<std::error_code>>();
    auto future = completion->get_future();
    async_send_break(duration,
                     [completion](const std::error_code& error) { completion->set_value(error); });
    const auto error = future.get();
    if (error)
        return tl::make_unexpected(error);
    return {};
}

tl::expected<void, std::error_code> Serial::on_pinout_changed(PinoutCallback callback,
                                                              std::chrono::milliseconds interval)
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context(
        [impl, callback = std::move(callback), interval]() mutable
        { return impl->configure_pinout_monitor(std::move(callback), interval); });
}

tl::expected<SerialLineErrorCounters, std::error_code> Serial::line_error_counters()
{
    if (!m_impl)
        return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
    auto* impl = m_impl.get();
    return impl->run_on_context(
        [impl]() -> tl::expected<SerialLineErrorCounters, std::error_code>
        {
            if (!impl->m_port.is_open())
                return tl::make_unexpected(make_error_code(SerialError::DeviceDisconnected));
            return detail::read_line_errors(impl->m_port);
        });
}
} // namespace astrial
