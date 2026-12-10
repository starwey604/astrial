/* SPDX-License-Identifier: ISC */

#include <astrial/serial.hpp>
#include <array>
#include <chrono>
#include <future>
#include <iostream>

int main(int argc, char** argv)
{
    if (argc > 2)
    {
        std::cerr << "Usage: serial_04_async_write [PORT]\n";
        return 1;
    }

    std::promise<std::error_code> done;
    const char* port = argc == 2 ? argv[1] : "/dev/ttyACM0";
    auto serial = astrial::Serial::builder().open(port);
    if (!serial)
    {
        std::cerr << "Open: " << serial.error().message() << '\n';
        return 1;
    }
    constexpr std::array<uint8_t, 7> message{'a', 's', 't', 'r', 'i', 'a', 'l'};
    const auto start = std::chrono::steady_clock::now();
    serial->async_write(
        message,
        [&](const std::error_code& error, std::size_t written)
        {
            const auto elapsed = std::chrono::steady_clock::now() - start;
            std::cout << written << " bytes in "
                      << std::chrono::duration_cast<std::chrono::microseconds>(elapsed).count()
                      << " us\n";
            done.set_value(error);
        });
    if (auto error = done.get_future().get())
    {
        std::cerr << "Write: " << error.message() << '\n';
        return 1;
    }
}
