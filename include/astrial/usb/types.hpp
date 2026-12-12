/* SPDX-License-Identifier: ISC */

#pragma once

#include <astrial/core/state.hpp>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <system_error>
#include <type_traits>
#include <vector>

namespace astrial::usb
{
inline constexpr std::size_t default_read_queue_depth = 8;
inline constexpr std::size_t max_read_queue_depth = 32;

enum class Error
{
    Success = 0,
    DeviceNotFound,
    PermissionDenied,
    InterfaceBusy,
    InvalidArgument,
    DeviceDisconnected,
    TransferTimeout,
    TransferCancelled,
    TransferStalled,
    TransferOverflow,
    NotSupported,
    IoError,
};

const std::error_category& get_error_category();
std::error_code make_error_code(Error error);

enum class EndpointDirection : uint8_t
{
    Out = 0,
    In = 1
};
enum class TransferType : uint8_t
{
    Control = 0,
    Isochronous = 1,
    Bulk = 2,
    Interrupt = 3
};

struct EndpointDescriptor
{
    uint8_t address{};
    EndpointDirection direction{EndpointDirection::Out};
    TransferType transfer_type{TransferType::Bulk};
    uint16_t max_packet_size{};
};

struct InterfaceInfo
{
    uint8_t interface_number{};
    uint8_t alternate_setting{};
    uint8_t interface_class{};
    uint8_t interface_subclass{};
    uint8_t interface_protocol{};
    std::vector<EndpointDescriptor> endpoints;
};

struct ControlSetup
{
    uint8_t request_type{}; // bmRequestType: bit 7 set for IN, clear for OUT
    uint8_t request{};      // bRequest
    uint16_t value{};       // wValue, host byte order
    uint16_t index{};       // wIndex, host byte order
};

struct DeviceInfo
{
    uint16_t vendor_id{};
    uint16_t product_id{};
    uint8_t bus_number{};
    uint8_t device_address{};
    std::vector<uint8_t> port_path;
    std::string manufacturer;
    std::string product;
    std::string serial_number;
    // All alternate settings in the active configuration, when available.
    std::vector<InterfaceInfo> interfaces{};
};

struct DeviceSelector
{
    uint16_t vendor_id{};
    uint16_t product_id{};
    std::string serial_number;
    std::vector<uint8_t> port_path;
};

struct BulkInterface
{
    uint8_t interface_number{};
    uint8_t endpoint_in{0x81};
    uint8_t endpoint_out{0x01};
};

struct BulkConfig
{
    DeviceSelector device;
    BulkInterface bulk_interface;
    std::size_t read_queue_depth{default_read_queue_depth};
    bool auto_detach_kernel_driver{true};
    bool auto_reconnect{true};
    std::chrono::milliseconds reconnect_interval{500};
    bool run_event_thread{true};
    std::vector<uint8_t> extra_interfaces{};
};

struct ControlConfig
{
    DeviceSelector device;
    uint8_t interface_number{};
    bool auto_detach_kernel_driver{false};
    bool auto_reconnect{false};
    std::chrono::milliseconds reconnect_interval{500};
    bool run_event_thread{true};
};

struct EndpointInfo
{
    uint16_t maximum_packet_size_in{};
    uint16_t maximum_packet_size_out{};
};

struct Stats
{
    uint64_t reads_submitted{};
    uint64_t reads_completed{};
    uint64_t bytes_received{};
    uint64_t writes_submitted{};
    uint64_t writes_completed{};
    uint64_t bytes_transmitted{};
    uint64_t cancellations{};
    uint64_t errors{};
    uint64_t reconnects{};
};

struct BorrowedBuffer
{
    std::span<uint8_t> bytes;
    std::uintptr_t token{};
};

// Configuration for the library-owned read path. Astrial allocates
// read_queue_depth buffers of buffer_size bytes each; every allocation is
// rounded up to the platform page size so DMA paths avoid a bounce buffer.
struct ReadBufferConfig
{
    std::size_t buffer_size{64 * 1024};
};

// Reports the library-owned read path. All fields are zero when reads use the
// borrowed path or have not started. `zero_copy` is true when the buffers came
// from libusb DMA memory (`libusb_dev_mem_alloc`), in which case the host
// controller writes into them directly.
struct ReadBufferInfo
{
    std::size_t buffer_size{};
    std::size_t depth{};
    bool page_aligned{};
    bool zero_copy{};
};

struct WriteOptions
{
    // Append a zero-length OUT packet when the payload ends on a USB packet
    // boundary. Enable this only when the device protocol requires a short
    // packet to end a logical message. The default sends payload only.
    bool append_zero_length_packet{};
};

using State = ConnectionState;
} // namespace astrial::usb

template <> struct std::is_error_code_enum<astrial::usb::Error> : std::true_type
{
};
