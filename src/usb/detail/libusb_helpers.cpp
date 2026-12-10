/* SPDX-License-Identifier: ISC */

#include "libusb_helpers.hpp"
#include <algorithm>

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

tl::expected<EndpointInfo, std::error_code> inspect_bulk_interface(libusb_device* device,
                                                                   const BulkInterface& wanted)
{
    libusb_config_descriptor* config{};
    const int result = libusb_get_active_config_descriptor(device, &config);
    if (result != LIBUSB_SUCCESS)
    {
        return tl::make_unexpected(from_libusb_error(result));
    }

    EndpointInfo info{};
    bool interface_found = false;
    for (uint8_t index = 0; index < config->bNumInterfaces; ++index)
    {
        const auto& iface = config->interface[index];
        for (int alternate = 0; alternate < iface.num_altsetting; ++alternate)
        {
            const auto& descriptor = iface.altsetting[alternate];
            if (descriptor.bInterfaceNumber != wanted.interface_number ||
                descriptor.bAlternateSetting != 0)
            {
                continue;
            }
            interface_found = true;
            for (uint8_t endpoint = 0; endpoint < descriptor.bNumEndpoints; ++endpoint)
            {
                const auto& ep = descriptor.endpoint[endpoint];
                if ((ep.bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) != LIBUSB_TRANSFER_TYPE_BULK)
                {
                    continue;
                }
                if (ep.bEndpointAddress == wanted.endpoint_in)
                {
                    info.maximum_packet_size_in = ep.wMaxPacketSize & 0x07ffU;
                }
                else if (ep.bEndpointAddress == wanted.endpoint_out)
                {
                    info.maximum_packet_size_out = ep.wMaxPacketSize & 0x07ffU;
                }
            }
        }
    }
    libusb_free_config_descriptor(config);

    if (!interface_found || info.maximum_packet_size_in == 0 || info.maximum_packet_size_out == 0)
    {
        return tl::make_unexpected(make_error_code(Error::InvalidArgument));
    }
    return info;
}
} // namespace astrial::usb::detail
