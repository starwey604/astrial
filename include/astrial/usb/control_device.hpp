/* SPDX-License-Identifier: ISC */

#pragma once

#include "bulk_device.hpp"

namespace astrial::usb
{
class ControlDeviceBuilder;

// Claims only the selected interface. No nonzero endpoints are required.
class ControlDevice
{
  public:
    static ControlDeviceBuilder builder();
    static tl::expected<std::vector<DeviceInfo>, std::error_code> list_devices();
    static tl::expected<ControlDevice, std::error_code> open(const ControlConfig& config);
    static tl::expected<ControlDevice, std::error_code> open(const DeviceInfo& device,
                                                             ControlConfig config = {});

    ~ControlDevice() = default;
    ControlDevice(const ControlDevice&) = delete;
    ControlDevice& operator=(const ControlDevice&) = delete;
    ControlDevice(ControlDevice&&) noexcept = default;
    ControlDevice& operator=(ControlDevice&&) noexcept = default;

    // EP0: data.size() supplies wLength. IN requires writable storage.
    // Returns the data-stage byte count, excluding the setup packet.
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, std::span<uint8_t> data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, std::span<const uint8_t> data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000});

    // Mutable arrays, vectors and fixed-extent spans convert to both overloads.
    template <typename Buffer>
        requires std::is_convertible_v<Buffer, std::span<uint8_t>>
    tl::expected<std::size_t, std::error_code>
    control_transfer(const ControlSetup& setup, Buffer&& data,
                     std::chrono::milliseconds timeout = std::chrono::milliseconds{1000})
    {
        return control_transfer(setup, std::span<uint8_t>(data), timeout);
    }

    void on_disconnect(std::function<void(const std::error_code&)> callback);
    void on_reconnect(std::function<void()> callback);
    [[nodiscard]] bool is_open() const noexcept;
    [[nodiscard]] ConnectionState state() const noexcept;
    void close();
    tl::expected<bool, std::error_code> poll_events(std::chrono::microseconds timeout);

  private:
    explicit ControlDevice(BulkDevice session);
    BulkDevice m_session;
};

class ControlDeviceBuilder
{
  public:
    ControlDeviceBuilder& vendor_id(uint16_t vid);
    ControlDeviceBuilder& product_id(uint16_t pid);
    ControlDeviceBuilder& device(uint16_t vid, uint16_t pid);
    ControlDeviceBuilder& serial_number(std::string serial);
    ControlDeviceBuilder& port_path(std::vector<uint8_t> path);
    ControlDeviceBuilder& interface_number(uint8_t number);
    ControlDeviceBuilder& auto_detach_kernel_driver(bool enable);
    ControlDeviceBuilder&
    auto_reconnect(bool enable,
                   std::chrono::milliseconds interval = std::chrono::milliseconds{500});
    ControlDeviceBuilder& run_event_thread(bool enable);

    tl::expected<ControlDevice, std::error_code> open() const;
    tl::expected<ControlDevice, std::error_code> open(const DeviceInfo& device) const;

  private:
    ControlConfig m_config{};
};
} // namespace astrial::usb
