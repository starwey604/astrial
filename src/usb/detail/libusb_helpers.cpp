/* SPDX-License-Identifier: ISC */

#include "libusb_helpers.hpp"
#include <algorithm>
#include <memory>

namespace astrial::usb::detail
{
std::error_code from_libusb_error(int value)
{
    switch (value)
    {
    case LIBUSB_SUCCESS:
        return {};
    case LIBUSB_ERROR_ACCESS:
        return Error::PermissionDenied;
    case LIBUSB_ERROR_BUSY:
        return Error::InterfaceBusy;
    case LIBUSB_ERROR_INVALID_PARAM:
        return Error::InvalidArgument;
    case LIBUSB_ERROR_NO_DEVICE:
        return Error::DeviceDisconnected;
    case LIBUSB_ERROR_NOT_FOUND:
        return Error::DeviceNotFound;
    case LIBUSB_ERROR_TIMEOUT:
        return Error::TransferTimeout;
    case LIBUSB_ERROR_INTERRUPTED:
        return Error::TransferCancelled;
    case LIBUSB_ERROR_PIPE:
        return Error::TransferStalled;
    case LIBUSB_ERROR_OVERFLOW:
        return Error::TransferOverflow;
    case LIBUSB_ERROR_NOT_SUPPORTED:
        return Error::NotSupported;
    default:
        return Error::IoError;
    }
}

std::error_code from_transfer_status(libusb_transfer_status status)
{
    switch (status)
    {
    case LIBUSB_TRANSFER_COMPLETED:
        return {};
    case LIBUSB_TRANSFER_ERROR:
        return Error::IoError;
    case LIBUSB_TRANSFER_TIMED_OUT:
        return Error::TransferTimeout;
    case LIBUSB_TRANSFER_CANCELLED:
        return Error::TransferCancelled;
    case LIBUSB_TRANSFER_STALL:
        return Error::TransferStalled;
    case LIBUSB_TRANSFER_NO_DEVICE:
        return Error::DeviceDisconnected;
    case LIBUSB_TRANSFER_OVERFLOW:
        return Error::TransferOverflow;
    }
    return Error::IoError;
}

std::string read_string(libusb_device_handle* handle, uint8_t index)
{
    if (handle == nullptr || index == 0)
        return {};

    unsigned char value[256]{};
    const int size = libusb_get_string_descriptor_ascii(handle, index, value, sizeof(value));
    if (size <= 0)
        return {};
    return {reinterpret_cast<const char*>(value), static_cast<std::size_t>(size)};
}

bool valid_config(const BulkConfig& config)
{
    return config.device.vendor_id != 0 && config.device.product_id != 0 &&
           (config.bulk_interface.endpoint_in & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN &&
           (config.bulk_interface.endpoint_out & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_OUT &&
           config.read_queue_depth > 0 && config.read_queue_depth <= max_read_queue_depth &&
           config.reconnect_interval.count() >= 0;
}

bool matches_port_path(libusb_device* device, const std::vector<uint8_t>& expected)
{
    if (expected.empty())
        return true;
    uint8_t actual[8]{};
    const int count = libusb_get_port_numbers(device, actual, static_cast<int>(std::size(actual)));
    return count >= 0 && expected.size() == static_cast<std::size_t>(count) &&
           std::equal(expected.begin(), expected.end(), actual);
}

tl::expected<std::vector<InterfaceInfo>, std::error_code> read_interfaces(libusb_device* device)
{
    libusb_config_descriptor* config{};
    const int result = libusb_get_active_config_descriptor(device, &config);
    if (result != LIBUSB_SUCCESS)
        return tl::make_unexpected(from_libusb_error(result));

    std::unique_ptr<libusb_config_descriptor, decltype(&libusb_free_config_descriptor)> guard(
        config, libusb_free_config_descriptor);
    std::vector<InterfaceInfo> interfaces;
    interfaces.reserve(config->bNumInterfaces);
    for (int index = 0; index < config->bNumInterfaces; ++index)
    {
        const auto& iface = config->interface[index];
        for (int alternate = 0; alternate < iface.num_altsetting; ++alternate)
        {
            const auto& descriptor = iface.altsetting[alternate];
            auto& info = interfaces.emplace_back();
            info.interface_number = descriptor.bInterfaceNumber;
            info.alternate_setting = descriptor.bAlternateSetting;
            info.interface_class = descriptor.bInterfaceClass;
            info.interface_subclass = descriptor.bInterfaceSubClass;
            info.interface_protocol = descriptor.bInterfaceProtocol;
            info.endpoints.reserve(descriptor.bNumEndpoints);
            for (int endpoint = 0; endpoint < descriptor.bNumEndpoints; ++endpoint)
            {
                const auto& ep = descriptor.endpoint[endpoint];
                info.endpoints.push_back(
                    {ep.bEndpointAddress,
                     (ep.bEndpointAddress & LIBUSB_ENDPOINT_DIR_MASK) == LIBUSB_ENDPOINT_IN
                         ? EndpointDirection::In
                         : EndpointDirection::Out,
                     static_cast<TransferType>(ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK),
                     static_cast<uint16_t>(ep.wMaxPacketSize & 0x07ffU)});
            }
        }
    }
    return interfaces;
}

tl::expected<EndpointInfo, std::error_code> inspect_interfaces(libusb_device* device,
                                                               std::span<const uint8_t> numbers,
                                                               const BulkInterface* bulk)
{
    auto interfaces = read_interfaces(device);
    if (!interfaces)
        return tl::make_unexpected(interfaces.error());

    EndpointInfo info{};
    for (auto number : numbers)
    {
        const bool primary_bulk = bulk && number == bulk->interface_number;
        const auto found = std::find_if(interfaces->begin(), interfaces->end(),
                                        [number, primary_bulk](const InterfaceInfo& iface)
                                        {
                                            return iface.interface_number == number &&
                                                   (!primary_bulk || iface.alternate_setting == 0);
                                        });
        if (found == interfaces->end())
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));
        if (!primary_bulk)
            continue;
        for (const auto& ep : found->endpoints)
        {
            if (ep.transfer_type != TransferType::Bulk)
                continue;
            if (ep.address == bulk->endpoint_in)
                info.maximum_packet_size_in = ep.max_packet_size;
            else if (ep.address == bulk->endpoint_out)
                info.maximum_packet_size_out = ep.max_packet_size;
        }
        if (!info.maximum_packet_size_in || !info.maximum_packet_size_out)
            return tl::make_unexpected(make_error_code(Error::InvalidArgument));
    }
    return info;
}
} // namespace astrial::usb::detail
