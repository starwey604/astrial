/* SPDX-License-Identifier: ISC */

#include <astrial/usb.hpp>
#include <array>
#include <chrono>
#include <future>
#include <iostream>

int main()
{
    // VID:PID of the Zephyr bulk echo fixture.
    std::promise<std::error_code> done;
    auto device = astrial::usb::BulkDevice::builder().device(0x2fe3, 0x574d).open();
    if (!device)
    {
        std::cerr << "Open: " << device.error().message() << '\n';
        return 1;
    }
    auto reading =
        device->start_reads({.buffer_size = 4096},
                            [](const std::error_code& error, std::span<const uint8_t> bytes)
                            {
                                if (!error)
                                    std::cout << "Received " << bytes.size() << " bytes\n";
                            });
    if (!reading)
    {
        std::cerr << "Start reads: " << reading.error().message() << '\n';
        return 1;
    }

    constexpr std::array<uint8_t, 4> ping{'p', 'i', 'n', 'g'};
    if (auto result = device->write(ping); !result)
    {
        std::cerr << "Write: " << result.error().message() << '\n';
        return 1;
    }
    auto submitted = device->async_write(ping,
                                         [&](const std::error_code& error, std::size_t sent)
                                         {
                                             std::cout << "Async write: " << sent << " bytes\n";
                                             done.set_value(error);
                                         });
    if (!submitted)
    {
        std::cerr << "Submit: " << submitted.error().message() << '\n';
        return 1;
    }

    auto completion = done.get_future();
    if (completion.wait_for(std::chrono::seconds(5)) != std::future_status::ready)
    {
        std::cerr << "Write did not complete within 5 seconds\n";
        return 1;
    }
    if (auto error = completion.get())
    {
        std::cerr << "Completion: " << error.message() << '\n';
        return 1;
    }
}
