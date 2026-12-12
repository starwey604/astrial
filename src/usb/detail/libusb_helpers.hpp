/* SPDX-License-Identifier: ISC */

#pragma once

#include <astrial/usb/types.hpp>
#include <tl/expected.hpp>
#ifdef _WIN32
#include <winsock2.h>
#endif
#include <libusb.h>

namespace astrial::usb::detail
{
std::error_code from_libusb_error(int value);
std::error_code from_transfer_status(libusb_transfer_status status);
std::string read_string(libusb_device_handle* handle, uint8_t index);
bool valid_config(const BulkConfig& config);
bool matches_port_path(libusb_device* device, const std::vector<uint8_t>& expected);
tl::expected<std::vector<InterfaceInfo>, std::error_code> read_interfaces(libusb_device* device);
tl::expected<EndpointInfo, std::error_code> inspect_interfaces(libusb_device* device,
                                                               std::span<const uint8_t> numbers,
                                                               const BulkInterface* bulk);
} // namespace astrial::usb::detail
