/* SPDX-License-Identifier: ISC */

#include <astrial/serial.hpp>
#include <iostream>

int main()
{
    for (const auto& port : astrial::Serial::list_ports())
        std::cout << port << '\n';
}
