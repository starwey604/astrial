/* SPDX-License-Identifier: MIT */
// One simulated bulk endpoint in each direction. Completions run only when
// the test queues them; dispatching identifies submits made inside a callback.
#include <astrial/Usb.hpp>
#include <libusb.h>

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

namespace
{
void check(bool ok, const char* message)
{
    if (!ok) { std::cerr << message << '\n'; std::abort(); }
}

std::mutex mutex;
std::condition_variable changed;
bool interrupted{};
bool expect_default_timeout{true};
thread_local bool dispatching{};
libusb_transfer* pending_read{};
std::deque<libusb_transfer*> ready;
int reads{}, inline_reads{}, writes{};
uint8_t flags{};

void wait_reads(int n)
{
    std::unique_lock lock(mutex);
    changed.wait(lock, [=] { return reads == n; });
}

void complete_read()
{
    std::lock_guard lock(mutex);
    check(pending_read != nullptr, "no read to complete");
    pending_read->status = LIBUSB_TRANSFER_COMPLETED;
    pending_read->actual_length = 1;
    ready.push_back(std::exchange(pending_read, nullptr));
    changed.notify_one();
}
}

extern "C"
{
ssize_t __wrap_libusb_get_device_list(libusb_context*, libusb_device*** list)
{
    static int cookie;
    static libusb_device* devices[]{reinterpret_cast<libusb_device*>(&cookie), nullptr};
    *list = devices;
    return 1;
}
void __wrap_libusb_free_device_list(libusb_device**, int) {}
int __wrap_libusb_get_device_descriptor(libusb_device*, libusb_device_descriptor* desc)
{
    desc->idVendor = desc->idProduct = 1;
    return 0;
}
int __wrap_libusb_open(libusb_device* dev, libusb_device_handle** handle)
{
    *handle = reinterpret_cast<libusb_device_handle*>(dev);
    return 0;
}
void __wrap_libusb_close(libusb_device_handle*) {}
int __wrap_libusb_claim_interface(libusb_device_handle*, int) { return 0; }
int __wrap_libusb_release_interface(libusb_device_handle*, int) { return 0; }
unsigned char* __wrap_libusb_dev_mem_alloc(libusb_device_handle*, size_t) { return nullptr; }
int __wrap_libusb_get_active_config_descriptor(libusb_device*, libusb_config_descriptor** desc)
{
    static libusb_endpoint_descriptor endpoints[2]{};
    endpoints[0].bEndpointAddress = 0x81;
    endpoints[1].bEndpointAddress = 0x01;
    for (auto& ep : endpoints)
    {
        ep.bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
        ep.wMaxPacketSize = 64;
    }
    static libusb_interface_descriptor alt{};
    alt.bNumEndpoints = 2;
    alt.endpoint = endpoints;
    static libusb_interface iface{&alt, 1};
    static libusb_config_descriptor config{};
    config.bNumInterfaces = 1;
    config.interface = &iface;
    *desc = &config;
    return 0;
}
void __wrap_libusb_free_config_descriptor(libusb_config_descriptor*) {}
int __wrap_libusb_submit_transfer(libusb_transfer* transfer)
{
    std::lock_guard lock(mutex);
    if (transfer->endpoint == 0x81)
    {
        check(pending_read == nullptr, "duplicate read");
        pending_read = transfer;
        ++reads;
        inline_reads += dispatching;
    }
    else
    {
        ++writes;
        flags = transfer->flags;
        transfer->status = LIBUSB_TRANSFER_COMPLETED;
        transfer->actual_length = transfer->length;
        ready.push_back(transfer);
    }
    changed.notify_all();
    return 0;
}
int __wrap_libusb_cancel_transfer(libusb_transfer* transfer)
{
    std::lock_guard lock(mutex);
    if (transfer != pending_read) return LIBUSB_ERROR_NOT_FOUND;
    transfer->status = LIBUSB_TRANSFER_CANCELLED;
    transfer->actual_length = 0;
    ready.push_back(std::exchange(pending_read, nullptr));
    changed.notify_all();
    return 0;
}
void __wrap_libusb_interrupt_event_handler(libusb_context*)
{
    std::lock_guard lock(mutex);
    interrupted = true;
    changed.notify_all();
}
int __wrap_libusb_handle_events_timeout_completed(libusb_context*, timeval* tv, int*)
{
    if (expect_default_timeout)
    {
        check(tv->tv_sec == 1 && tv->tv_usec == 0, "unexpected connected/drain timeout");
    }
    std::unique_lock lock(mutex);
    if (expect_default_timeout)
    {
        changed.wait(lock, [] { return interrupted || !ready.empty(); });
    }
    else if (!interrupted && ready.empty() && (tv->tv_sec > 0 || tv->tv_usec > 0))
    {
        changed.wait_for(lock,
                         std::chrono::seconds(tv->tv_sec) + std::chrono::microseconds(tv->tv_usec),
                         [] { return interrupted || !ready.empty(); });
    }
    interrupted = false;
    if (!ready.empty())
    {
        auto* transfer = ready.front();
        ready.pop_front();
        lock.unlock();
        dispatching = true;
        transfer->callback(transfer);
        dispatching = false;
    }
    return 0;
}
}

int main()
{
    UsbBulkConfig config;
    config.device.vendor_id = config.device.product_id = 1;
    config.read_queue_depth = 1;
    config.auto_detach_kernel_driver = false;
    auto device = UsbBulkDevice::open(config).value();

    std::array<uint8_t, 64> bytes{};
    unsigned returned{};
    auto start = device.start_reads_borrowed([&] { return UsbBorrowedBuffer{bytes, 17}; },
        [&](const std::error_code&, UsbBorrowedBuffer buffer, size_t)
        {
            check(buffer.token == 17, "wrong borrowed buffer");
            ++returned;
        });
    check(start.has_value(), "borrowed start failed");
    wait_reads(1);
    complete_read();
    wait_reads(2);
    check(device.stop_reads().has_value() && returned == 2 && inline_reads == 1,
          "borrowed rearm or synchronous cancellation failed");

    std::atomic<bool> available{false};
    std::promise<void> paused;
    check(device.start_reads_borrowed([&] {
        if (available.load()) return UsbBorrowedBuffer{bytes, 0};
        paused.set_value();
        return UsbBorrowedBuffer{};
    }, [](auto, auto, auto) {}).has_value(), "restart failed");
    paused.get_future().wait();
    available.store(true);
    device.resume_reads();
    wait_reads(3);
    check(device.stop_reads().has_value(), "resumed stop failed");

    // Stop while the completion is acquiring its replacement. Wait for the
    // stop interrupt before letting the provider return its second buffer.
    std::promise<void> replacing;
    unsigned acquired{}, cancelled{};
    check(device.start_reads_borrowed([&] {
        if (++acquired == 2)
        {
            std::unique_lock lock(mutex);
            interrupted = false;
            replacing.set_value();
            changed.wait(lock, [] { return interrupted; });
        }
        return UsbBorrowedBuffer{bytes, acquired};
    }, [&](auto error, auto buffer, auto) {
        if (error == UsbError::TransferCancelled && buffer.token == 2) ++cancelled;
    }).has_value(), "racing stop start failed");
    wait_reads(4);
    complete_read();
    replacing.get_future().wait();
    check(device.stop_reads().has_value() && cancelled == 1 && reads == 4,
          "stop did not return the unsubmitted replacement exactly once");

    int expected_writes = 0;
    auto write = [&](size_t size, bool zlp, uint8_t expected_flags)
    {
        std::promise<void> done;
        auto submitted = device.async_write_borrowed(std::span(bytes).first(size),
            [&](auto error, size_t sent) {
                check(!error && sent == size, "wrong write result");
                done.set_value();
            }, {.append_zero_length_packet = zlp});
        check(submitted.has_value(), "write failed");
        done.get_future().wait();
        check(flags == expected_flags && writes == ++expected_writes, "wrong ZLP submission");
    };
    write(64, true, LIBUSB_TRANSFER_ADD_ZERO_PACKET);
    write(64, false, 0);
    write(63, true, 0);
    write(0, true, 0);

    int owned{};
    check(device.start_reads({64}, [&](auto error, auto data) {
        check(!error && data.size() == 1, "bad owned completion");
        if (++owned == 2) device.close();
    }).has_value(), "owned start failed");
    wait_reads(5);
    complete_read();
    wait_reads(6);
    complete_read();
    while (device.state() != UsbState::Closed) std::this_thread::yield();
    device.close();
    check(reads == 6 && inline_reads == 2, "owned rearm or callback close failed");

    // Verify poll_events returns NotSupported when run_event_thread is active.
    {
        UsbBulkConfig threaded_cfg = config;
        auto threaded = UsbBulkDevice::open(threaded_cfg).value();
        auto polled = threaded.poll_events(std::chrono::microseconds{0});
        check(!polled && polled.error() == UsbError::NotSupported,
              "threaded device must reject poll_events");
    }

    // Verify owner-driven (run_event_thread = false) reads, pause/resume, writes, stop and close.
    {
        expect_default_timeout = false;
        UsbBulkConfig manual_cfg = config;
        manual_cfg.run_event_thread = false;
        auto manual = UsbBulkDevice::open(manual_cfg).value();

        unsigned manual_reads = 0;
        std::atomic<bool> manual_avail{true};
        check(manual.start_reads_borrowed(
                  [&] {
                      return manual_avail.load() ? UsbBorrowedBuffer{bytes, 99}
                                                 : UsbBorrowedBuffer{};
                  },
                  [&](const std::error_code& err, UsbBorrowedBuffer buf, size_t len) {
                      check(buf.token == 99, "bad manual buffer token");
                      if (err == UsbError::TransferCancelled)
                      {
                          check(len == 0, "cancelled manual read must have zero length");
                          return;
                      }
                      check(!err && len == 1, "bad manual read completion");
                      ++manual_reads;
                  })
                  .has_value(),
              "manual start_reads_borrowed failed");
        check(reads == 7, "manual start_reads_borrowed must arm immediately");

        auto idle_poll = manual.poll_events(std::chrono::microseconds{0});
        check(idle_poll.has_value() && !idle_poll.value(), "idle manual poll must return false");

        complete_read();
        auto rx_poll = manual.poll_events(std::chrono::microseconds{0});
        check(rx_poll.has_value() && rx_poll.value() && manual_reads == 1 && reads == 8 &&
                  inline_reads == 3,
              "manual poll must dispatch RX completion and rearm inline");

        // Pause on next completion, then resume inline.
        manual_avail.store(false);
        complete_read();
        auto paused_poll = manual.poll_events(std::chrono::microseconds{0});
        check(paused_poll.has_value() && paused_poll.value() && manual_reads == 2 && reads == 8,
              "paused manual RX must not arm");
        manual_avail.store(true);
        manual.resume_reads();
        check(reads == 9, "manual resume_reads must rearm immediately");

        // Manual write completion via poll_events.
        bool write_cb_done = false;
        check(manual
                  .async_write_borrowed(
                      std::span(bytes).first(32),
                      [&](const std::error_code& err, size_t n) {
                          check(!err && n == 32, "bad manual write result");
                          write_cb_done = true;
                      },
                      {.append_zero_length_packet = true})
                  .has_value(),
              "manual async_write_borrowed failed");
        auto tx_poll = manual.poll_events(std::chrono::microseconds{50});
        check(tx_poll.has_value() && tx_poll.value() && write_cb_done,
              "manual poll must dispatch write completion");

        check(manual.stop_reads().has_value(), "manual stop_reads failed");
        manual.close();
        expect_default_timeout = true;
    }
}
