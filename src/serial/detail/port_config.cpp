/* SPDX-License-Identifier: ISC */

#include <fstream>
#include "port_config.hpp"
#include "serial_control.hpp"

#include <asio.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <cerrno>
#include <termios.h>
#ifdef __linux__
#include <sys/ioctl.h>
#include <linux/serial.h>
#endif
#endif

namespace fs = std::filesystem;

namespace astrial::detail
{
#if defined(__linux__) || defined(__APPLE__)
std::string read_sys_file(const fs::path& path)
{
    if (!fs::exists(path))
        return "";
    std::ifstream file(path);
    std::string value;
    if (std::getline(file, value))
    {
        return value;
    }
    return "";
}

tl::expected<uint16_t, SerialError> parse_hex(const std::string& str)
{
    if (str.empty())
        return tl::make_unexpected(SerialError::ParseError);
    try
    {
        auto value = std::stoul(str, nullptr, 16);
        if (value > UINT16_MAX)
            return tl::make_unexpected(SerialError::ValueOutOfRange);
        return static_cast<uint16_t>(value);
    }
    catch (const std::invalid_argument&)
    {
        return tl::make_unexpected(SerialError::ParseError);
    }
    catch (const std::out_of_range&)
    {
        return tl::make_unexpected(SerialError::ValueOutOfRange);
    }
}
#endif

tl::expected<void, std::error_code> try_open(asio::serial_port& port, std::string_view name)
{
    asio::error_code ec;
    port.open(std::string(name), ec);
    if (ec)
        return tl::make_unexpected(ec);

    // try optimizing performance
#ifdef _WIN32
    ::SetupComm(port.native_handle(), 65536, 65536);
    // Asio defaults ReadIntervalTimeout to 1 ms, stalling partial ReadFile()
    // completions until a system timer tick (~32 ms). Return immediately once
    // at least one byte arrives, matching POSIX non-canonical VMIN=1 reads.
    ::COMMTIMEOUTS timeouts{};
    timeouts.ReadIntervalTimeout = MAXDWORD;
    timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
    timeouts.ReadTotalTimeoutConstant = MAXDWORD - 1;
    ::SetCommTimeouts(port.native_handle(), &timeouts);
#elif defined(__linux__)
    int fd = port.native_handle();
    serial_struct serial_opts{};
    if (::ioctl(fd, TIOCGSERIAL, &serial_opts) == 0)
    {
        serial_opts.flags |= ASYNC_LOW_LATENCY;
        ::ioctl(fd, TIOCSSERIAL, &serial_opts);
    }
#endif

    return {};
}

tl::expected<void, std::error_code> set_baud_rate(asio::serial_port& port, uint32_t rate)
{
    asio::error_code ec;
    port.set_option(asio::serial_port_base::baud_rate(rate), ec);
    if (ec)
        return tl::make_unexpected(ec);
    return {};
}

tl::expected<void, std::error_code> set_parity(asio::serial_port& port, Parity parity)
{
    return set_native_parity(port, parity);
}

tl::expected<void, std::error_code> set_stop_bits(asio::serial_port& port, StopBits stop_bits)
{
    asio::serial_port_base::stop_bits::type asio_stop;
    switch (stop_bits)
    {
    case StopBits::OnePointFive:
        asio_stop = asio::serial_port_base::stop_bits::onepointfive;
        break;
    case StopBits::Two:
        asio_stop = asio::serial_port_base::stop_bits::two;
        break;
    default:
        asio_stop = asio::serial_port_base::stop_bits::one;
        break;
    }

    asio::error_code ec;
    port.set_option(asio::serial_port_base::stop_bits(asio_stop), ec);
    if (ec)
        return tl::make_unexpected(ec);
    return {};
}

tl::expected<void, std::error_code> set_data_bits(asio::serial_port& port, DataBits data_bits)
{
    asio::error_code ec;
    port.set_option(asio::serial_port_base::character_size(static_cast<unsigned int>(data_bits)),
                    ec);
    if (ec)
        return tl::make_unexpected(ec);
    return {};
}

tl::expected<void, std::error_code>
set_flow_control(asio::serial_port& port, FlowControl flow_control, std::optional<bool> manual_rts)
{
#ifdef _WIN32
    DCB state{};
    state.DCBlength = sizeof(state);
    if (!::GetCommState(port.native_handle(), &state))
        return tl::make_unexpected(
            std::error_code(static_cast<int>(::GetLastError()), std::system_category()));
    state.fOutxCtsFlow = flow_control == FlowControl::Hardware;
    state.fInX = state.fOutX = flow_control == FlowControl::Software;
    if (flow_control == FlowControl::Hardware)
        state.fRtsControl = RTS_CONTROL_HANDSHAKE;
    else
        state.fRtsControl = manual_rts.value_or(true) ? RTS_CONTROL_ENABLE : RTS_CONTROL_DISABLE;
    if (!::SetCommState(port.native_handle(), &state))
        return tl::make_unexpected(
            std::error_code(static_cast<int>(::GetLastError()), std::system_category()));
    return {};
#else
    (void)manual_rts; // TCSANOW does not explicitly write the modem outputs.
    termios state{};
    const auto fd = port.native_handle();
    if (::tcgetattr(fd, &state) < 0)
        return tl::make_unexpected(std::error_code(errno, std::generic_category()));

#if defined(CRTSCTS)
    constexpr tcflag_t hardware = CRTSCTS;
#elif defined(CCTS_OFLOW) && defined(CRTS_IFLOW)
    constexpr tcflag_t hardware = CCTS_OFLOW | CRTS_IFLOW;
#elif defined(__QNXNTO__)
    constexpr tcflag_t hardware = IHFLOW | OHFLOW;
#else
    constexpr tcflag_t hardware = 0;
#endif
    state.c_iflag &= ~(IXON | IXOFF);
    state.c_cflag &= ~hardware;
    if (flow_control == FlowControl::Software)
        state.c_iflag |= IXON | IXOFF;
    else if (flow_control == FlowControl::Hardware)
    {
        if (hardware == 0)
            return tl::make_unexpected(make_error_code(SerialError::UnsupportedOperation));
        state.c_cflag |= hardware;
    }

    if (::tcsetattr(fd, TCSANOW, &state) < 0)
        return tl::make_unexpected(std::error_code(errno, std::generic_category()));
    return {};
#endif
}

tl::expected<void, std::error_code> try_configure_port(asio::serial_port& port,
                                                       std::string_view name, uint32_t rate,
                                                       Parity parity, StopBits stop_bits,
                                                       DataBits data_bits, FlowControl flow_control)
{
    auto result = try_open(port, name)
                      .and_then([&] { return set_baud_rate(port, rate); })
                      .and_then([&] { return set_parity(port, parity); })
                      .and_then([&] { return set_stop_bits(port, stop_bits); })
                      .and_then([&] { return set_data_bits(port, data_bits); })
                      .and_then([&] { return set_flow_control(port, flow_control); });
    if (!result && port.is_open())
    {
        asio::error_code ignored;
        port.close(ignored);
    }
    return result;
}
} // namespace astrial::detail
