/* SPDX-License-Identifier: ISC */

#include <astrial/usb/bulk_device.hpp>
#include "detail/libusb_helpers.hpp"

namespace astrial::usb
{
tl::expected<std::vector<DeviceInfo>, std::error_code> BulkDevice::list_devices()
{
    libusb_context* context{};
    const int init_result = libusb_init(&context);
    if (init_result != LIBUSB_SUCCESS)
    {
        return tl::make_unexpected(detail::from_libusb_error(init_result));
    }

    libusb_device** devices{};
    const ssize_t count = libusb_get_device_list(context, &devices);
    if (count < 0)
    {
        libusb_exit(context);
        return tl::make_unexpected(detail::from_libusb_error(static_cast<int>(count)));
    }

    std::vector<DeviceInfo> result;
    result.reserve(static_cast<std::size_t>(count));
    for (ssize_t index = 0; index < count; ++index)
    {
        libusb_device_descriptor descriptor{};
        if (libusb_get_device_descriptor(devices[index], &descriptor) != LIBUSB_SUCCESS)
        {
            continue;
        }

        DeviceInfo info;
        info.vendor_id = descriptor.idVendor;
        info.product_id = descriptor.idProduct;
        info.bus_number = libusb_get_bus_number(devices[index]);
        info.device_address = libusb_get_device_address(devices[index]);
        uint8_t ports[8]{};
        const int port_count =
            libusb_get_port_numbers(devices[index], ports, static_cast<int>(std::size(ports)));
        if (port_count > 0)
            info.port_path.assign(ports, ports + port_count);

        if (auto interfaces = detail::read_interfaces(devices[index]))
            info.interfaces = std::move(*interfaces);

        libusb_device_handle* handle{};
        if (libusb_open(devices[index], &handle) == LIBUSB_SUCCESS)
        {
            info.manufacturer = detail::read_string(handle, descriptor.iManufacturer);
            info.product = detail::read_string(handle, descriptor.iProduct);
            info.serial_number = detail::read_string(handle, descriptor.iSerialNumber);
            libusb_close(handle);
        }
        result.push_back(std::move(info));
    }

    libusb_free_device_list(devices, 1);
    libusb_exit(context);
    return result;
}
} // namespace astrial::usb
