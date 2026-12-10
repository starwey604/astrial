/* SPDX-License-Identifier: ISC */

#include <astrial/usb.hpp>
#include <array>
#include <chrono>
#include <iostream>

namespace usb = astrial::usb;
using namespace std::chrono_literals;

int main()
{
    // Manual polling keeps the callbacks and consumer on the same thread.
    // One slot demonstrates backpressure while the consumer holds the echo.
    auto pool = usb::BufferPool::create(4096, 1);
    if (!pool)
    {
        std::cerr << "Create pool: " << pool.error().message() << '\n';
        return 1;
    }

    const std::array<uint8_t, 4> ping{'p', 'i', 'n', 'g'};
    usb::BorrowedBuffer echo{};
    std::size_t received{};
    bool sent{};
    std::error_code failure;
    // Destroy the device before the buffers and callback state, even on error.
    auto device = usb::BulkDevice::builder()
                      .device(0x2fe3, 0x574d)
                      .read_queue_depth(1)
                      .run_event_thread(false)
                      .open();
    if (!device)
    {
        std::cerr << "Open: " << device.error().message() << '\n';
        return 1;
    }
    auto reading = device->start_reads_borrowed(
        [&] { return pool->acquire(); },
        [&](const std::error_code& error, usb::BorrowedBuffer buffer, std::size_t size)
        {
            if (error)
            {
                pool->release(buffer);
                failure = error;
                return;
            }
            echo = buffer;
            received = size;
        });
    if (!reading)
    {
        std::cerr << "Start reads: " << reading.error().message() << '\n';
        return 1;
    }

    auto writing = device->async_write_borrowed(
        ping,
        [&](const std::error_code& error, std::size_t)
        {
            if (error)
                failure = error;
            sent = true;
        },
        usb::WriteOptions{.append_zero_length_packet = false});
    if (!writing)
    {
        std::cerr << "Submit: " << writing.error().message() << '\n';
        return 1;
    }

    const auto deadline = std::chrono::steady_clock::now() + 5s;
    while (!failure && (!sent || echo.bytes.empty()) && std::chrono::steady_clock::now() < deadline)
    {
        if (auto polled = device->poll_events(50ms); !polled)
            failure = polled.error();
    }
    if (failure || !sent || echo.bytes.empty())
    {
        std::cerr << "Echo: " << (failure ? failure.message() : "timed out") << '\n';
        return 1;
    }

    std::cout << "Echo: ";
    for (auto byte : echo.bytes.first(received))
        std::cout << static_cast<char>(byte);
    std::cout << '\n';
    pool->release(echo);
    device->resume_reads();
}
