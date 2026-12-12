/* SPDX-License-Identifier: ISC */

#include <astrial/usb/control_device.hpp>
#include <utility>

namespace astrial::usb
{
ControlDevice::ControlDevice(BulkDevice session) : m_session(std::move(session)) {}

ControlDeviceBuilder ControlDevice::builder() { return {}; }

tl::expected<std::vector<DeviceInfo>, std::error_code> ControlDevice::list_devices()
{
    return BulkDevice::list_devices();
}

tl::expected<ControlDevice, std::error_code> ControlDevice::open(const ControlConfig& config)
{
    BulkConfig session;
    session.device = config.device;
    session.bulk_interface.interface_number = config.interface_number;
    session.auto_detach_kernel_driver = config.auto_detach_kernel_driver;
    session.auto_reconnect = config.auto_reconnect;
    session.reconnect_interval = config.reconnect_interval;
    session.run_event_thread = config.run_event_thread;

    auto opened = BulkDevice::open_session(session, true);
    if (!opened)
        return tl::make_unexpected(opened.error());
    return ControlDevice(std::move(*opened));
}

tl::expected<ControlDevice, std::error_code> ControlDevice::open(const DeviceInfo& device,
                                                                 ControlConfig config)
{
    config.device = {device.vendor_id, device.product_id, device.serial_number, device.port_path};
    return open(config);
}

tl::expected<std::size_t, std::error_code>
ControlDevice::control_transfer(const ControlSetup& setup, std::span<uint8_t> data,
                                std::chrono::milliseconds timeout)
{
    return m_session.control_transfer(setup, data, timeout);
}

tl::expected<std::size_t, std::error_code>
ControlDevice::control_transfer(const ControlSetup& setup, std::span<const uint8_t> data,
                                std::chrono::milliseconds timeout)
{
    return m_session.control_transfer(setup, data, timeout);
}

void ControlDevice::on_disconnect(std::function<void(const std::error_code&)> callback)
{
    m_session.on_disconnect(std::move(callback));
}

void ControlDevice::on_reconnect(std::function<void()> callback)
{
    m_session.on_reconnect(std::move(callback));
}

bool ControlDevice::is_open() const noexcept { return m_session.is_open(); }
State ControlDevice::state() const noexcept { return m_session.state(); }
void ControlDevice::close() { m_session.close(); }

tl::expected<bool, std::error_code> ControlDevice::poll_events(std::chrono::microseconds timeout)
{
    return m_session.poll_events(timeout);
}

tl::expected<ControlDevice, std::error_code> ControlDeviceBuilder::open() const
{
    return ControlDevice::open(m_config);
}
tl::expected<ControlDevice, std::error_code>
ControlDeviceBuilder::open(const DeviceInfo& device) const
{
    return ControlDevice::open(device, m_config);
}

ControlDeviceBuilder& ControlDeviceBuilder::vendor_id(uint16_t vid)
{
    m_config.device.vendor_id = vid;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::product_id(uint16_t pid)
{
    m_config.device.product_id = pid;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::device(uint16_t vid, uint16_t pid)
{
    m_config.device.vendor_id = vid;
    m_config.device.product_id = pid;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::serial_number(std::string serial)
{
    m_config.device.serial_number = std::move(serial);
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::port_path(std::vector<uint8_t> path)
{
    m_config.device.port_path = std::move(path);
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::interface_number(uint8_t number)
{
    m_config.interface_number = number;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::auto_detach_kernel_driver(bool enable)
{
    m_config.auto_detach_kernel_driver = enable;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::auto_reconnect(bool enable,
                                                           std::chrono::milliseconds interval)
{
    m_config.auto_reconnect = enable;
    m_config.reconnect_interval = interval;
    return *this;
}

ControlDeviceBuilder& ControlDeviceBuilder::run_event_thread(bool enable)
{
    m_config.run_event_thread = enable;
    return *this;
}
} // namespace astrial::usb
