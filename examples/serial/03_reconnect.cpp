/* SPDX-License-Identifier: ISC */

#include <astrial/serial.hpp>
#include <array>
#include <chrono>
#include <thread>
#include <iostream>

int main(int argc, char** argv)
{
    if (argc > 2)
    {
        std::cerr << "Usage: serial_03_reconnect [PORT]\n";
        return 1;
    }

    const char* port = argc == 2 ? argv[1] : "/dev/ttyACM0";
    auto serial =
        astrial::Serial::builder().auto_reconnect(true, std::chrono::seconds(2)).open(port);
    if (!serial)
    {
        std::cerr << "Open: " << serial.error().message() << '\n';
        return 1;
    }
    serial->on_disconnect(
        [](const std::error_code& error)
        { std::cout << "Disconnected: " << error.message() << ". Retrying every 2 seconds.\n"; });
    serial->on_reconnect([] { std::cout << "Reconnected\n"; });
    serial->on_data([](std::span<const uint8_t> bytes)
                    { std::cout << "Received " << bytes.size() << " bytes\n"; });
    constexpr std::array<uint8_t, 7> message{'a', 's', 't', 'r', 'i', 'a', 'l'};
    std::cout << "Writing once a second. Unplug and reconnect the device to see recovery.\n";
    for (int i = 0; i < 30; ++i)
    {
        if (auto result = serial->write(message); !result)
            std::cout << "Write: " << result.error().message() << '\n';
        else
            std::cout << "Sent " << message.size() << " bytes\n";
        std::this_thread::sleep_for(std::chrono::seconds(1));
    }
}
