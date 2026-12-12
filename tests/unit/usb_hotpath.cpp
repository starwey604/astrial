/* SPDX-License-Identifier: ISC */
// Composite fake with bulk endpoints and a vendor interface. Completions run only when
// the test queues them; dispatching identifies submits made inside a callback.
#include "test_assert.hpp"
#include <astrial/usb.hpp>
#include <libusb.h>

#include <algorithm>
#include <array>
#include <limits>
#include <atomic>
#include <condition_variable>
#include <cstdlib>
#include <deque>
#include <future>
#include <iostream>
#include <mutex>
#include <thread>
#include <utility>

namespace usb = astrial::usb;

namespace
{
std::mutex mutex;
std::condition_variable changed;
bool interrupted{};
bool expect_default_timeout{true};
thread_local bool dispatching{};
libusb_transfer* pending_read{};
// Hold OUT transfers so tests control the instant of completion, even after cancel.
libusb_transfer* held_write{};
bool hold_writes{};
bool cancel_requested{};
std::deque<libusb_transfer*> ready;
int reads{}, inline_reads{}, writes{};
uint8_t flags{};

bool composite{};
bool config_unavailable{};
bool busy_extra{};
int auto_detaches{};
std::vector<int> claims, releases;

constexpr usb::ControlSetup read_setup{0xc1, 0x42, 0xabcd, 0x1201};
constexpr usb::ControlSetup write_setup{0x41, 0x17, 0x5678, 0x3401};
constexpr std::array<uint8_t, 4> command{0x12, 0x34, 0x56, 0x78};
using Reply = std::array<uint8_t, 258>;
std::vector<libusb_transfer*> held_controls;
bool hold_controls{};
bool fail_control_submit{};
int control_cancels{};
libusb_transfer_status next_status = LIBUSB_TRANSFER_COMPLETED;

void submit_control(libusb_transfer* transfer)
{
    ASTRIAL_REQUIRE(transfer->endpoint == 0 && transfer->timeout > 0);
    auto* packet = transfer->buffer;
    if (transfer->length == 8)
    {
        constexpr std::array<uint8_t, 8> setup{0x41, 0x17, 0x78, 0x56, 1, 0x34, 0, 0};
        ASTRIAL_REQUIRE(std::equal(setup.begin(), setup.end(), packet));
        transfer->actual_length = 0;
    }
    else if (packet[0] == 0xc1)
    {
        constexpr std::array<uint8_t, 8> setup{0xc1, 0x42, 0xcd, 0xab, 1, 0x12, 2, 1};
        ASTRIAL_REQUIRE(transfer->length == 8 + 258);
        ASTRIAL_REQUIRE(std::equal(setup.begin(), setup.end(), packet));
        // Deliberately short IN data stage.
        packet[8] = 0xa5;
        packet[9] = 0x5a;
        transfer->actual_length = 2;
    }
    else
    {
        constexpr std::array<uint8_t, 8> setup{0x41, 0x17, 0x78, 0x56, 1, 0x34, 4, 0};
        ASTRIAL_REQUIRE(transfer->length == 12);
        ASTRIAL_REQUIRE(std::equal(setup.begin(), setup.end(), packet));
        ASTRIAL_REQUIRE(std::equal(command.begin(), command.end(), packet + 8));
        transfer->actual_length = 4;
    }
    transfer->status = std::exchange(next_status, LIBUSB_TRANSFER_COMPLETED);
    if (hold_controls)
        held_controls.push_back(transfer);
    else
        ready.push_back(transfer);
}

void dispatch_last_control()
{
    ready.push_back(held_controls.back());
    held_controls.pop_back();
    changed.notify_all();
}

void wait_reads(int n)
{
    std::unique_lock lock(mutex);
    changed.wait(lock, [=] { return reads == n; });
}

void complete_read()
{
    std::lock_guard lock(mutex);
    ASTRIAL_REQUIRE_MSG(pending_read != nullptr, "no read to complete");
    pending_read->status = LIBUSB_TRANSFER_COMPLETED;
    pending_read->actual_length = 1;
    ready.push_back(std::exchange(pending_read, nullptr));
    changed.notify_one();
}
} // namespace

extern "C"
{
    // Device discovery and events are simulated; never start the host's udev monitor.
    int __wrap_libusb_init(libusb_context** context)
    {
        static int cookie;
        *context = reinterpret_cast<libusb_context*>(&cookie);
        return LIBUSB_SUCCESS;
    }
    void __wrap_libusb_exit(libusb_context*) {}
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
    uint8_t __wrap_libusb_get_bus_number(libusb_device*) { return 3; }
    uint8_t __wrap_libusb_get_device_address(libusb_device*) { return 5; }
    int __wrap_libusb_get_port_numbers(libusb_device*, uint8_t* ports, int size)
    {
        ASTRIAL_REQUIRE(size > 0);
        ports[0] = 7;
        return 1;
    }
    int __wrap_libusb_open(libusb_device* dev, libusb_device_handle** handle)
    {
        *handle = reinterpret_cast<libusb_device_handle*>(dev);
        return 0;
    }
    void __wrap_libusb_close(libusb_device_handle*) {}
    int __wrap_libusb_set_auto_detach_kernel_driver(libusb_device_handle*, int enabled)
    {
        ASTRIAL_REQUIRE(enabled == 1);
        ++auto_detaches;
        return 0;
    }
    int __wrap_libusb_claim_interface(libusb_device_handle*, int number)
    {
        claims.push_back(number);
        return busy_extra && number == 1 ? LIBUSB_ERROR_BUSY : LIBUSB_SUCCESS;
    }
    int __wrap_libusb_release_interface(libusb_device_handle*, int number)
    {
        std::lock_guard lock(mutex);
        ASTRIAL_REQUIRE(held_controls.empty() && ready.empty() && !pending_read && !held_write);
        releases.push_back(number);
        changed.notify_all();
        return 0;
    }
    unsigned char* __wrap_libusb_dev_mem_alloc(libusb_device_handle*, size_t) { return nullptr; }
    int __wrap_libusb_get_active_config_descriptor(libusb_device*, libusb_config_descriptor** desc)
    {
        if (config_unavailable)
            return LIBUSB_ERROR_ACCESS;
        static libusb_endpoint_descriptor endpoints[2]{};
        endpoints[0].bEndpointAddress = 0x81;
        endpoints[1].bEndpointAddress = composite ? 0x02 : 0x01;
        for (auto& ep : endpoints)
        {
            ep.bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
            ep.wMaxPacketSize = 64;
        }
        static libusb_interface_descriptor alt{};
        alt.bNumEndpoints = 2;
        alt.endpoint = endpoints;
        static libusb_interface_descriptor vendor[2]{};
        vendor[0].bInterfaceNumber = 1;
        vendor[0].bInterfaceClass = 0xff;
        vendor[0].bInterfaceSubClass = 0x57;
        vendor[0].bInterfaceProtocol = 0x43;
        vendor[1] = vendor[0];
        vendor[1].bAlternateSetting = 1;
        static libusb_interface interfaces[]{{&alt, 1}, {vendor, 2}};
        static libusb_config_descriptor config{};
        config.bNumInterfaces = composite ? 2 : 1;
        config.interface = interfaces;
        *desc = &config;
        return 0;
    }
    void __wrap_libusb_free_config_descriptor(libusb_config_descriptor*) {}
    int __wrap_libusb_submit_transfer(libusb_transfer* transfer)
    {
        std::lock_guard lock(mutex);
        if (transfer->type == LIBUSB_TRANSFER_TYPE_CONTROL)
        {
            if (std::exchange(fail_control_submit, false))
                return LIBUSB_ERROR_NO_DEVICE;
            submit_control(transfer);
        }
        else if (transfer->endpoint == 0x81)
        {
            ASTRIAL_REQUIRE_MSG(pending_read == nullptr, "duplicate read");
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
            if (hold_writes)
            {
                ASTRIAL_REQUIRE(held_write == nullptr);
                held_write = transfer;
            }
            else
                ready.push_back(transfer);
        }
        changed.notify_all();
        return 0;
    }
    int __wrap_libusb_cancel_transfer(libusb_transfer* transfer)
    {
        std::lock_guard lock(mutex);
        if (std::find(held_controls.begin(), held_controls.end(), transfer) != held_controls.end())
        {
            transfer->status = LIBUSB_TRANSFER_CANCELLED;
            transfer->actual_length = 0;
            ++control_cancels;
            changed.notify_all();
            return LIBUSB_SUCCESS;
        }
        if (transfer == held_write)
        {
            transfer->status = LIBUSB_TRANSFER_CANCELLED;
            transfer->actual_length = 0;
            cancel_requested = true;
            changed.notify_all();
            return LIBUSB_SUCCESS;
        }
        if (transfer != pending_read)
            return LIBUSB_ERROR_NOT_FOUND;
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
            ASTRIAL_REQUIRE_MSG(tv->tv_sec == 1 && tv->tv_usec == 0,
                                "unexpected connected/drain timeout");
        }
        std::unique_lock lock(mutex);
        if (expect_default_timeout)
        {
            changed.wait(lock, [] { return interrupted || !ready.empty(); });
        }
        else if (!interrupted && ready.empty() && (tv->tv_sec > 0 || tv->tv_usec > 0))
        {
            changed.wait_for(
                lock, std::chrono::seconds(tv->tv_sec) + std::chrono::microseconds(tv->tv_usec),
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

namespace
{
void test_pool()
{
    auto pool = usb::BufferPool::create(64, 2).value();
    const auto a = pool.acquire();
    const auto b = pool.acquire();
    ASTRIAL_REQUIRE(!a.bytes.empty() && !b.bytes.empty() && a.token != b.token);
    pool.release({a.bytes, std::numeric_limits<std::uintptr_t>::max()});
    pool.release({b.bytes, a.token});
    ASTRIAL_REQUIRE(pool.acquire().bytes.empty());
    pool.release(b);
    pool.release(b);
    ASTRIAL_REQUIRE(pool.acquire().bytes.data() == b.bytes.data());
    ASTRIAL_REQUIRE(pool.acquire().bytes.empty());
    pool.release(a);
    pool.release(b);
}

void test_write_contract(bool threaded)
{
    using namespace std::chrono_literals;
    expect_default_timeout = threaded;
    auto opened = usb::BulkDevice::builder()
                      .device(1, 1)
                      .endpoints(0x81, 0x01)
                      .interface_number(0)
                      .read_queue_depth(1)
                      .auto_detach_kernel_driver(false)
                      .auto_reconnect(false)
                      .run_event_thread(threaded)
                      .open();
    ASTRIAL_REQUIRE(opened);
    auto& device = *opened;
    ASTRIAL_REQUIRE(device.is_open() && device.state() == astrial::ConnectionState::Connected);
    constexpr std::array<uint8_t, 4> payload{0x13, 0x27, 0x42, 0xff};
    ASTRIAL_REQUIRE(device.write(payload));

    std::promise<void> completed;
    {
        std::lock_guard lock(mutex);
        hold_writes = true;
        cancel_requested = false;
    }
    {
        std::vector<uint8_t> source(payload.begin(), payload.end());
        ASTRIAL_REQUIRE(device.async_write(
            source,
            [&](const auto& error, size_t size)
            {
                ASTRIAL_REQUIRE(!error && size == payload.size());
                auto nested = device.write(payload);
                ASTRIAL_REQUIRE(!nested &&
                                nested.error() == std::errc::resource_deadlock_would_occur);
                completed.set_value();
            }));
        std::fill(source.begin(), source.end(), 0);
        std::lock_guard lock(mutex);
        ASTRIAL_REQUIRE(held_write && held_write->buffer != source.data());
    }
    {
        std::lock_guard lock(mutex);
        ASTRIAL_REQUIRE(held_write->length == static_cast<int>(payload.size()));
        ASTRIAL_REQUIRE(std::equal(payload.begin(), payload.end(), held_write->buffer));
        ready.push_back(std::exchange(held_write, nullptr));
        changed.notify_all();
    }
    if (!threaded)
        ASTRIAL_REQUIRE(device.poll_events(0us).value());
    completed.get_future().get();

    // The deadline has elapsed when the fake receives cancel, but the caller
    // must still be blocked until we allow the cancelled transfer to complete.
    auto timed = std::async(std::launch::async, [&] { return device.write(payload, 15ms); });
    {
        std::unique_lock lock(mutex);
        ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return cancel_requested; }));
        ASTRIAL_REQUIRE(timed.wait_for(10ms) == std::future_status::timeout);
        ready.push_back(std::exchange(held_write, nullptr));
        hold_writes = false;
        changed.notify_all();
    }
    const auto result = timed.get();
    ASTRIAL_REQUIRE(!result && result.error() == usb::Error::TransferTimeout);
    ASTRIAL_REQUIRE(device.write(payload)); // slot is reusable
    device.close();
    ASTRIAL_REQUIRE(!device.is_open() && device.state() == astrial::ConnectionState::Closed);

    const auto stats = device.stats();
#ifdef ASTRIAL_TEST_EXPECT_STATS
    ASTRIAL_REQUIRE(stats.writes_submitted == 4 && stats.writes_completed == 4);
    ASTRIAL_REQUIRE(stats.bytes_transmitted == 3 * payload.size() && stats.cancellations == 1);
#else
    ASTRIAL_REQUIRE(stats.writes_submitted == 0 && stats.writes_completed == 0);
    ASTRIAL_REQUIRE(stats.bytes_transmitted == 0 && stats.cancellations == 0);
#endif
    ASTRIAL_REQUIRE(stats.reads_submitted == 0 && stats.reads_completed == 0 &&
                    stats.bytes_received == 0 && stats.errors == 0 && stats.reconnects == 0);
}

using namespace std::chrono_literals;

usb::BulkDeviceBuilder composite_builder()
{
    return usb::BulkDevice::builder()
        .device(1, 1)
        .endpoints(0x81, 0x02)
        .read_queue_depth(1)
        .extra_interfaces({0, 1})
        .extra_interface(1)
        .auto_reconnect(false);
}

void reset_claims()
{
    claims.clear();
    releases.clear();
    auto_detaches = 0;
}

void test_discovery_and_claims()
{
    composite = true;
    expect_default_timeout = false;
    reset_claims();
    const auto devices = usb::BulkDevice::list_devices();
    ASTRIAL_REQUIRE(devices && devices->size() == 1);
    const auto& info = devices->front();
    ASTRIAL_REQUIRE(info.bus_number == 3 && info.device_address == 5);
    ASTRIAL_REQUIRE(info.interfaces.size() == 3);
    const auto& bulk = info.interfaces[0];
    ASTRIAL_REQUIRE(bulk.interface_number == 0 && bulk.alternate_setting == 0);
    ASTRIAL_REQUIRE(bulk.endpoints.size() == 2);
    const auto& in = bulk.endpoints[0];
    const auto& out = bulk.endpoints[1];
    ASTRIAL_REQUIRE(in.address == 0x81 && in.direction == usb::EndpointDirection::In);
    ASTRIAL_REQUIRE(out.address == 0x02 && out.direction == usb::EndpointDirection::Out);
    for (const auto& ep : bulk.endpoints)
        ASTRIAL_REQUIRE(ep.transfer_type == usb::TransferType::Bulk && ep.max_packet_size == 64);
    const auto& vendor = info.interfaces[1];
    ASTRIAL_REQUIRE(vendor.interface_number == 1 && vendor.alternate_setting == 0);
    ASTRIAL_REQUIRE(vendor.interface_class == 0xff && vendor.interface_subclass == 0x57 &&
                    vendor.interface_protocol == 0x43 && vendor.endpoints.empty());
    ASTRIAL_REQUIRE(info.interfaces[2].alternate_setting == 1);
    config_unavailable = true;
    const auto limited = usb::ControlDevice::list_devices();
    ASTRIAL_REQUIRE(limited && limited->size() == 1 && limited->front().interfaces.empty());
    config_unavailable = false;

    auto missing = composite_builder().extra_interface(2).open();
    ASTRIAL_REQUIRE(!missing && missing.error() == usb::Error::InvalidArgument);
    usb::ControlConfig config;
    config.interface_number = 2;
    auto invalid = usb::ControlDevice::open(info, config);
    ASTRIAL_REQUIRE(!invalid && invalid.error() == usb::Error::InvalidArgument);
    ASTRIAL_REQUIRE(claims.empty());

    busy_extra = true;
    auto failed = composite_builder().open(info);
    ASTRIAL_REQUIRE(!failed && failed.error() == usb::Error::InterfaceBusy);
    ASTRIAL_REQUIRE(claims == std::vector<int>({0, 1}) && releases == std::vector<int>{0});
    busy_extra = false;
}

template <class Device> void test_control_data(Device& device)
{
    Reply reply{};
    reply.fill(0x77);
    auto received = device.control_transfer(read_setup, std::span(reply));
    ASTRIAL_REQUIRE(received && *received == 2);
    ASTRIAL_REQUIRE(reply[0] == 0xa5 && reply[1] == 0x5a && reply[2] == 0x77);
    auto sent = device.control_transfer(write_setup, command);
    ASTRIAL_REQUIRE(sent && *sent == command.size());
    ASTRIAL_REQUIRE(device.control_transfer(write_setup, std::span<const uint8_t>{}).value() == 0);
    auto writable = command;
    ASTRIAL_REQUIRE(device.control_transfer(write_setup, writable).value() == command.size());

    auto invalid = device.control_transfer(read_setup, command);
    ASTRIAL_REQUIRE(!invalid && invalid.error() == usb::Error::InvalidArgument);
    std::vector<uint8_t> oversized(65536);
    invalid = device.control_transfer(read_setup, oversized);
    ASTRIAL_REQUIRE(!invalid && invalid.error() == usb::Error::InvalidArgument);
    invalid = device.control_transfer(read_setup, reply, 0ms);
    ASTRIAL_REQUIRE(!invalid && invalid.error() == usb::Error::InvalidArgument);

    for (const auto& [status, expected] :
         {std::pair{LIBUSB_TRANSFER_STALL, usb::Error::TransferStalled},
          std::pair{LIBUSB_TRANSFER_TIMED_OUT, usb::Error::TransferTimeout},
          std::pair{LIBUSB_TRANSFER_OVERFLOW, usb::Error::TransferOverflow}})
    {
        next_status = status;
        auto result = device.control_transfer(write_setup, command);
        ASTRIAL_REQUIRE(!result && result.error() == expected);
    }

    hold_controls = true;
    control_cancels = 0;
    auto timed = std::async(std::launch::async,
                            [&] { return device.control_transfer(read_setup, reply, 15ms); });
    {
        std::unique_lock lock(mutex);
        ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return control_cancels == 1; }));
        ASTRIAL_REQUIRE(timed.wait_for(5ms) == std::future_status::timeout);
        dispatch_last_control();
    }
    auto result = timed.get();
    ASTRIAL_REQUIRE(!result && result.error() == usb::Error::TransferTimeout);
    hold_controls = false;
}

template <class Device> void test_control_close(Device& device)
{
    hold_controls = true;
    control_cancels = 0;
    auto transfer = std::async(std::launch::async,
                               [&] { return device.control_transfer(write_setup, command, 5s); });
    std::unique_lock lock(mutex);
    ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return held_controls.size() == 1; }));
    auto closing = std::async(std::launch::async, [&] { device.close(); });
    ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return control_cancels == 1; }));
    ASTRIAL_REQUIRE(closing.wait_for(5ms) == std::future_status::timeout);
    ASTRIAL_REQUIRE(transfer.wait_for(0ms) == std::future_status::timeout);
    dispatch_last_control();
    lock.unlock();
    closing.get();
    auto result = transfer.get();
    ASTRIAL_REQUIRE(!result && result.error() == usb::Error::TransferCancelled);
    ASTRIAL_REQUIRE(device.state() == usb::State::Closed);
    hold_controls = false;
}

void test_bulk_control(bool threaded)
{
    reset_claims();
    auto device = composite_builder().run_event_thread(threaded).open().value();
    ASTRIAL_REQUIRE(auto_detaches == 1 && claims == std::vector<int>({0, 1}));
    std::promise<void> checked;
    ASTRIAL_REQUIRE(device.start_reads({64}, [](auto, auto) {}));
    hold_writes = true;
    ASTRIAL_REQUIRE(device.async_write(
        command,
        [&](auto error, auto)
        {
            ASTRIAL_REQUIRE(!error);
            auto nested = device.control_transfer(write_setup, command);
            ASTRIAL_REQUIRE(!nested && nested.error() == std::errc::resource_deadlock_would_occur);
            checked.set_value();
        }));
    test_control_data(device);
    {
        std::lock_guard lock(mutex);
        ASTRIAL_REQUIRE(held_write && pending_read);
        ready.push_back(std::exchange(held_write, nullptr));
        hold_writes = false;
        changed.notify_all();
    }
    if (!threaded)
        ASTRIAL_REQUIRE(device.poll_events(0us).value());
    checked.get_future().get();
    ASTRIAL_REQUIRE(device.write(command));
    test_control_close(device);
    ASTRIAL_REQUIRE(releases == std::vector<int>({1, 0}));
}

void test_control_device(bool threaded)
{
    reset_claims();
    auto devices = usb::ControlDevice::list_devices().value();
    auto opened = usb::ControlDevice::builder().interface_number(1).run_event_thread(threaded).open(
        devices.front());
    ASTRIAL_REQUIRE(opened && auto_detaches == 0 && claims == std::vector<int>{1});
    auto device = std::move(*opened);
    ASTRIAL_REQUIRE(!opened->is_open() && opened->state() == usb::State::Closed);
    auto moved = opened->control_transfer(write_setup, command);
    ASTRIAL_REQUIRE(!moved && moved.error() == usb::Error::DeviceDisconnected);
    ASTRIAL_REQUIRE(opened->poll_events(0us).error() == usb::Error::DeviceDisconnected);
    opened->close();
    ASTRIAL_REQUIRE(device.is_open());
    test_control_data(device);
    test_control_close(device);
    ASTRIAL_REQUIRE(releases == std::vector<int>{1});
}

void test_control_disconnect(bool threaded)
{
    reset_claims();
    auto device = usb::ControlDevice::builder()
                      .vendor_id(1)
                      .product_id(1)
                      .port_path({7})
                      .interface_number(1)
                      .run_event_thread(threaded)
                      .auto_reconnect(!threaded, 0ms)
                      .open()
                      .value();
    std::promise<void> disconnected;
    device.on_disconnect(
        [&](auto error)
        {
            ASTRIAL_REQUIRE(error == usb::Error::DeviceDisconnected);
            auto nested = device.control_transfer(write_setup, command);
            ASTRIAL_REQUIRE(!nested && nested.error() == std::errc::resource_deadlock_would_occur);
            disconnected.set_value();
        });
    fail_control_submit = true;
    auto result = device.control_transfer(write_setup, command);
    ASTRIAL_REQUIRE(!result && result.error() == usb::Error::DeviceDisconnected);
    ASTRIAL_REQUIRE(disconnected.get_future().wait_for(2s) == std::future_status::ready);
    if (threaded)
    {
        ASTRIAL_REQUIRE(device.state() == usb::State::Disconnected);
        std::unique_lock lock(mutex);
        ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return releases.size() == 1; }));
    }
    else
    {
        ASTRIAL_REQUIRE(device.state() == usb::State::Reconnecting);
        bool reconnected = false;
        device.on_reconnect([&] { reconnected = true; });
        ASTRIAL_REQUIRE(device.poll_events(0us));
        ASTRIAL_REQUIRE(reconnected && device.is_open());
        ASTRIAL_REQUIRE(claims == std::vector<int>({1, 1}));
        ASTRIAL_REQUIRE(device.control_transfer(write_setup, command));
    }
    device.close();
    ASTRIAL_REQUIRE(claims == releases);
}

void test_concurrent_controls(bool disconnect)
{
    reset_claims();
    auto device = composite_builder().auto_reconnect(true, 0ms).open().value();
    std::promise<void> reconnected;
    device.on_reconnect([&] { reconnected.set_value(); });
    device.on_disconnect(
        [&](auto error)
        {
            ASTRIAL_REQUIRE(error == usb::Error::DeviceDisconnected);
            ASTRIAL_REQUIRE(device.state() == usb::State::Reconnecting);
        });
    hold_controls = true;
    control_cancels = 0;
    Reply reply{};
    auto first = std::async(std::launch::async,
                            [&] { return device.control_transfer(read_setup, reply, 5s); });
    std::unique_lock lock(mutex);
    ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return held_controls.size() == 1; }));
    auto second = std::async(std::launch::async,
                             [&] { return device.control_transfer(write_setup, command, 5s); });
    ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return held_controls.size() == 2; }));
    // Complete in reverse order. A disconnect must drain the first before reclaim.
    if (disconnect)
        held_controls.back()->status = LIBUSB_TRANSFER_NO_DEVICE;
    dispatch_last_control();
    if (disconnect)
    {
        ASTRIAL_REQUIRE(changed.wait_for(lock, 2s, [] { return control_cancels == 1; }));
        ASTRIAL_REQUIRE(releases.empty());
    }
    dispatch_last_control();
    lock.unlock();
    auto a = first.get();
    auto b = second.get();
    hold_controls = false;
    if (disconnect)
    {
        ASTRIAL_REQUIRE(!a && a.error() == usb::Error::TransferCancelled);
        ASTRIAL_REQUIRE(!b && b.error() == usb::Error::DeviceDisconnected);
        ASTRIAL_REQUIRE(reconnected.get_future().wait_for(2s) == std::future_status::ready);
        ASTRIAL_REQUIRE(claims == std::vector<int>({0, 1, 0, 1}));
        ASTRIAL_REQUIRE(releases == std::vector<int>({1, 0}) && auto_detaches == 2);
        ASTRIAL_REQUIRE(device.control_transfer(write_setup, command));
    }
    else
    {
        ASTRIAL_REQUIRE(a && *a == 2 && reply[0] == 0xa5);
        ASTRIAL_REQUIRE(b && *b == 4);
    }
    device.close();
    ASTRIAL_REQUIRE(claims.size() == releases.size());
}
} // namespace

int main()
{
    usb::BulkConfig config;
    config.device.vendor_id = config.device.product_id = 1;
    config.read_queue_depth = 1;
    config.auto_detach_kernel_driver = false;
    auto device = usb::BulkDevice::open(config).value();

    std::array<uint8_t, 64> bytes{};
    unsigned returned{};
    auto start = device.start_reads_borrowed(
        [&] { return usb::BorrowedBuffer{bytes, 17}; },
        [&](const std::error_code&, usb::BorrowedBuffer buffer, size_t)
        {
            ASTRIAL_REQUIRE_MSG(buffer.token == 17, "wrong borrowed buffer");
            ++returned;
        });
    ASTRIAL_REQUIRE_MSG(start.has_value(), "borrowed start failed");
    wait_reads(1);
    complete_read();
    wait_reads(2);
    ASTRIAL_REQUIRE_MSG(device.stop_reads().has_value() && returned == 2 && inline_reads == 1,
                        "borrowed rearm or synchronous cancellation failed");

    std::atomic<bool> available{false};
    std::promise<void> paused;
    ASTRIAL_REQUIRE_MSG(device
                            .start_reads_borrowed(
                                [&]
                                {
                                    if (available.load())
                                        return usb::BorrowedBuffer{bytes, 0};
                                    paused.set_value();
                                    return usb::BorrowedBuffer{};
                                },
                                [](auto, auto, auto) {})
                            .has_value(),
                        "restart failed");
    paused.get_future().wait();
    available.store(true);
    device.resume_reads();
    wait_reads(3);
    ASTRIAL_REQUIRE_MSG(device.stop_reads().has_value(), "resumed stop failed");

    // Stop while the completion is acquiring its replacement. Wait for the
    // stop interrupt before letting the provider return its second buffer.
    std::promise<void> replacing;
    unsigned acquired{}, cancelled{};
    ASTRIAL_REQUIRE_MSG(device
                            .start_reads_borrowed(
                                [&]
                                {
                                    if (++acquired == 2)
                                    {
                                        std::unique_lock lock(mutex);
                                        interrupted = false;
                                        replacing.set_value();
                                        changed.wait(lock, [] { return interrupted; });
                                    }
                                    return usb::BorrowedBuffer{bytes, acquired};
                                },
                                [&](auto error, auto buffer, auto)
                                {
                                    if (error == usb::Error::TransferCancelled && buffer.token == 2)
                                        ++cancelled;
                                })
                            .has_value(),
                        "racing stop start failed");
    wait_reads(4);
    complete_read();
    replacing.get_future().wait();
    ASTRIAL_REQUIRE_MSG(device.stop_reads().has_value() && cancelled == 1 && reads == 4,
                        "stop did not return the unsubmitted replacement exactly once");

    int expected_writes = 0;
    auto write = [&](size_t size, bool zlp, uint8_t expected_flags)
    {
        std::promise<void> done;
        auto submitted = device.async_write_borrowed(std::span(bytes).first(size),
                                                     [&](auto error, size_t sent)
                                                     {
                                                         ASTRIAL_REQUIRE_MSG(!error && sent == size,
                                                                             "wrong write result");
                                                         done.set_value();
                                                     },
                                                     {.append_zero_length_packet = zlp});
        ASTRIAL_REQUIRE_MSG(submitted.has_value(), "write failed");
        done.get_future().wait();
        ASTRIAL_REQUIRE_MSG(flags == expected_flags && writes == ++expected_writes,
                            "wrong ZLP submission");
    };
    write(64, true, LIBUSB_TRANSFER_ADD_ZERO_PACKET);
    write(64, false, 0);
    write(63, true, 0);
    write(0, true, 0);

    int owned{};
    ASTRIAL_REQUIRE_MSG(device
                            .start_reads({64},
                                         [&](auto error, auto data)
                                         {
                                             ASTRIAL_REQUIRE_MSG(!error && data.size() == 1,
                                                                 "bad owned completion");
                                             if (++owned == 2)
                                                 device.close();
                                         })
                            .has_value(),
                        "owned start failed");
    wait_reads(5);
    complete_read();
    wait_reads(6);
    complete_read();
    while (device.state() != astrial::ConnectionState::Closed)
        std::this_thread::yield();
    device.close();
    ASTRIAL_REQUIRE_MSG(reads == 6 && inline_reads == 2, "owned rearm or callback close failed");

    // Verify poll_events returns NotSupported when run_event_thread is active.
    {
        usb::BulkConfig threaded_cfg = config;
        auto threaded = usb::BulkDevice::open(threaded_cfg).value();
        auto polled = threaded.poll_events(std::chrono::microseconds{0});
        ASTRIAL_REQUIRE_MSG(!polled && polled.error() == usb::Error::NotSupported,
                            "threaded device must reject poll_events");
    }

    // Verify owner-driven (run_event_thread = false) reads, pause/resume, writes, stop and close.
    {
        expect_default_timeout = false;
        usb::BulkConfig manual_cfg = config;
        manual_cfg.run_event_thread = false;
        auto manual = usb::BulkDevice::open(manual_cfg).value();

        unsigned manual_reads = 0;
        std::atomic<bool> manual_avail{true};
        ASTRIAL_REQUIRE_MSG(
            manual
                .start_reads_borrowed(
                    [&]
                    {
                        return manual_avail.load() ? usb::BorrowedBuffer{bytes, 99}
                                                   : usb::BorrowedBuffer{};
                    },
                    [&](const std::error_code& err, usb::BorrowedBuffer buf, size_t len)
                    {
                        ASTRIAL_REQUIRE_MSG(buf.token == 99, "bad manual buffer token");
                        if (err == usb::Error::TransferCancelled)
                        {
                            ASTRIAL_REQUIRE_MSG(len == 0,
                                                "cancelled manual read must have zero length");
                            return;
                        }
                        ASTRIAL_REQUIRE_MSG(!err && len == 1, "bad manual read completion");
                        ++manual_reads;
                    })
                .has_value(),
            "manual start_reads_borrowed failed");
        ASTRIAL_REQUIRE_MSG(reads == 7, "manual start_reads_borrowed must arm immediately");

        auto idle_poll = manual.poll_events(std::chrono::microseconds{0});
        ASTRIAL_REQUIRE_MSG(idle_poll.has_value() && !idle_poll.value(),
                            "idle manual poll must return false");

        complete_read();
        auto rx_poll = manual.poll_events(std::chrono::microseconds{0});
        ASTRIAL_REQUIRE_MSG(rx_poll.has_value() && rx_poll.value() && manual_reads == 1 &&
                                reads == 8 && inline_reads == 3,
                            "manual poll must dispatch RX completion and rearm inline");

        // Pause on next completion, then resume inline.
        manual_avail.store(false);
        complete_read();
        auto paused_poll = manual.poll_events(std::chrono::microseconds{0});
        ASTRIAL_REQUIRE_MSG(paused_poll.has_value() && paused_poll.value() && manual_reads == 2 &&
                                reads == 8,
                            "paused manual RX must not arm");
        manual_avail.store(true);
        manual.resume_reads();
        ASTRIAL_REQUIRE_MSG(reads == 9, "manual resume_reads must rearm immediately");

        // Manual write completion via poll_events.
        bool write_cb_done = false;
        ASTRIAL_REQUIRE_MSG(manual
                                .async_write_borrowed(std::span(bytes).first(32),
                                                      [&](const std::error_code& err, size_t n)
                                                      {
                                                          ASTRIAL_REQUIRE_MSG(
                                                              !err && n == 32,
                                                              "bad manual write result");
                                                          write_cb_done = true;
                                                      },
                                                      {.append_zero_length_packet = true})
                                .has_value(),
                            "manual async_write_borrowed failed");
        auto tx_poll = manual.poll_events(std::chrono::microseconds{50});
        ASTRIAL_REQUIRE_MSG(tx_poll.has_value() && tx_poll.value() && write_cb_done,
                            "manual poll must dispatch write completion");

        ASTRIAL_REQUIRE_MSG(manual.stop_reads().has_value(), "manual stop_reads failed");
        manual.close();
        expect_default_timeout = true;
    }
    test_pool();
    test_write_contract(true);
    test_write_contract(false);
    test_discovery_and_claims();
    for (bool threaded : {true, false})
    {
        test_bulk_control(threaded);
        test_control_device(threaded);
        test_control_disconnect(threaded);
    }
    test_concurrent_controls(false);
    test_concurrent_controls(true);
}
