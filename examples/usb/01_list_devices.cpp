/* SPDX-License-Identifier: ISC */

#include <astrial/astrial.hpp>
#include <iomanip>
#include <iostream>

int main()
{
    auto devices = astrial::usb::BulkDevice::list_devices();
    if (!devices)
    {
        std::cerr << "USB enumeration: " << devices.error().message() << '\n';
        return 1;
    }
    for (const auto& dev : *devices)
        std::cout << std::hex << std::setfill('0') << std::setw(4) << dev.vendor_id << ':'
                  << std::setw(4) << dev.product_id << std::dec
                  << " bus=" << unsigned(dev.bus_number) << " addr=" << unsigned(dev.device_address)
                  << " manufacturer=" << std::quoted(dev.manufacturer)
                  << " product=" << std::quoted(dev.product)
                  << " serial=" << std::quoted(dev.serial_number) << '\n';
}
