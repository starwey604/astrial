/* SPDX-License-Identifier: ISC */

#include "test_assert.hpp"
#include <astrial/serial.hpp>

#include <iostream>
#include <set>
#include <string>

int main()
{
    const auto ports = astrial::Serial::list_ports();
    std::set<std::string> names;
    for (const auto& port : ports)
    {
        ASTRIAL_REQUIRE(!port.port_name.empty());
        ASTRIAL_REQUIRE_MSG(names.insert(port.port_name).second, port.port_name);
    }
    std::cout << "astrial::Serial::list_ports() returned " << ports.size() << " port(s)\n";
    return 0;
}
