/* SPDX-License-Identifier: ISC */

#include <astrial/serial/builder.hpp>
#include <astrial/serial/serial.hpp>

namespace astrial
{
SerialBuilder& SerialBuilder::baud_rate(const uint32_t rate)
{
    m_rate = rate;
    return *this;
}

SerialBuilder& SerialBuilder::parity(const Parity parity)
{
    m_parity = parity;
    return *this;
}

SerialBuilder& SerialBuilder::stop_bits(const StopBits stop_bits)
{
    m_stop_bits = stop_bits;
    return *this;
}

SerialBuilder& SerialBuilder::data_bits(const DataBits data_bits)
{
    m_data_bits = data_bits;
    return *this;
}

SerialBuilder& SerialBuilder::flow_control(const FlowControl flow_control)
{
    m_flow_control = flow_control;
    return *this;
}

SerialBuilder& SerialBuilder::auto_reconnect(const bool enable, std::chrono::milliseconds interval)
{
    m_auto_reconnect = enable;
    m_reconnect_interval = interval;
    return *this;
}

SerialBuilder& SerialBuilder::data_terminal_ready(bool asserted)
{
    m_dtr = asserted;
    return *this;
}

SerialBuilder& SerialBuilder::request_to_send(bool asserted)
{
    m_rts = asserted;
    return *this;
}

tl::expected<Serial, std::error_code> SerialBuilder::open(const std::string_view name) const
{
    if (m_rate == 0)
        return tl::make_unexpected(make_error_code(SerialError::InvalidArgument));
    if (m_rts && m_flow_control == FlowControl::Hardware)
        return tl::make_unexpected(make_error_code(SerialError::UnsupportedOperation));
    return open_configured(name);
}

tl::expected<Serial, std::error_code> SerialBuilder::open(const SerialInfo& info) const
{
    return open(info.port_name);
}

SerialBuilder Serial::builder() { return SerialBuilder{}; }

} // namespace astrial
