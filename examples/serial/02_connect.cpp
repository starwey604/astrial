/* SPDX-License-Identifier: ISC */

#include <astrial/serial.hpp>
#include <array>
#include <chrono>
#include <iostream>
#include <thread>

int main(int argc, char** argv)
{
    if (argc > 2)
    {
        std::cerr << "Usage: serial_02_connect [PORT]\n";
        return 1;
    }

    const char* port = argc == 2 ? argv[1] : "/dev/ttyACM0";
    auto serial = astrial::Serial::builder().baud_rate(115200).open(port);
    if (!serial)
    {
        std::cerr << "Open: " << serial.error().message() << '\n';
        return 1;
    }
    serial->on_data([](std::span<const uint8_t> bytes)
                    { std::cout << "Received " << bytes.size() << " bytes\n"; });

    constexpr std::array<uint8_t, 7> message{'a', 's', 't', 'r', 'i', 'a', 'l'};
    for (int i = 0; i < 3; ++i)
    {
        if (auto result = serial->write(message); !result)
        {
            std::cerr << "Write: " << result.error().message() << '\n';
            return 1;
        }
        std::this_thread::sleep_for(std::chrono::seconds(2));
    }
}
