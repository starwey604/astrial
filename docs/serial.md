# Serial Guide (`astrial::Serial`)

Include `<astrial/serial.hpp>` (or `<astrial/astrial.hpp>`) and link `astrial::serial` (or `astrial::astrial`). All serial symbols live in `namespace astrial`.

## Port Discovery

```cpp
for (const auto& port : astrial::Serial::list_ports())
{
    std::cout << port.port_name << " (" << port.description << ")"
              << " VID=0x" << std::hex << port.vendor_id
              << " PID=0x" << port.product_id << std::dec
              << " SN=" << port.serial_number << '\n';
}
```

- **Linux**: walks `/sys/class/tty` and resolves parent USB metadata (VID/PID, manufacturer, serial number).
- **macOS**: queries IOKit `IOSerialBSDClient` callout paths and resolves USB metadata from the parent registry chain.
- **Windows**: enumerates present COM ports via SetupAPI / CfgMgr32 with UTF-8 string conversion.

## Opening & Runtime Reconfiguration

`Serial::builder()` defaults to `115200 8N1`, `FlowControl::None`, and `auto_reconnect(true, 2s)`:

```cpp
auto serial = astrial::Serial::builder()
                  .baud_rate(115200)
                  .data_bits(astrial::DataBits::Eight)
                  .parity(astrial::Parity::None)
                  .stop_bits(astrial::StopBits::One)
                  .flow_control(astrial::FlowControl::Hardware)
                  .auto_reconnect(true, std::chrono::seconds(1))
                  .open("/dev/ttyACM0")
                  .value();

serial.set_baud_rate(921600).value();
serial.set_flow_control(astrial::FlowControl::None).value();
```

- Runtime setters (`set_baud_rate`, `set_parity`, `set_stop_bits`, `set_data_bits`, `set_flow_control`) execute on the I/O thread and update the stored settings so automatic reconnect reopens with the latest parameters.
- `state()` returns `astrial::ConnectionState` (`Connected`, `Disconnected`, `Reconnecting`, `Closed`); `is_open()` is true only when `Connected`.

## Reading & Writing

### Owned Buffers (Default)

- `on_data(callback)`: delivers received chunks (`std::span<const uint8_t>`) on the I/O thread.
- `write(data)` / `write(data, timeout)`: thread-safe synchronous write returning `tl::expected<void, std::error_code>`. Calling `write()` from inside an I/O callback returns `std::errc::resource_deadlock_would_occur`.
- `async_write(data, callback)`: thread-safe asynchronous write that copies `data` internally and invokes `callback(ec, bytes_written)` on the I/O thread.

### Borrowed Zero-Copy I/O

For integrations that manage their own stable buffers:

```cpp
std::array<uint8_t, 1024> rx{};
bool rx_free = true;

serial.on_data_borrowed(
    [&]() -> std::span<uint8_t> {
        if (!rx_free) return {};
        rx_free = false;
        return rx;
    },
    [&](const std::error_code& ec, std::size_t n) {
        if (!ec) consume(rx.data(), n);
        rx_free = true;
    });

serial.async_write_borrowed(tx_span, [](const std::error_code& ec, std::size_t n) {
    // tx_span may be reused once this callback runs.
});
```

- Returning an empty span from the read provider pauses reads (backpressure); call `resume_read()` once storage is available.
- Every non-empty span handed to `on_data_borrowed` is returned through its completion callback, including on close, cancellation, or disconnect.
- `async_write_borrowed` requires the caller to keep the span alive and unmodified until the completion callback runs.

## RS-232 Control Lines & BREAK

RS-232 controls follow logical signal semantics (`true` means asserted, not TTL-high):

```cpp
serial.set_data_terminal_ready(true).value();
serial.set_request_to_send(false).value(); // requires non-hardware flow control

auto pins = serial.pinout_signals().value();
bool cts = astrial::has_signal(pins, astrial::PinoutSignals::ClearToSend);
```

- `is_data_terminal_ready()` / `is_request_to_send()` / `pinout_signals()` query the driver and return `tl::expected<..., std::error_code>`. Unsupported driver operations return `SerialError::UnsupportedOperation`.
- Optional builder settings `.data_terminal_ready(bool)` and `.request_to_send(bool)` apply immediately after open; successfully set explicit outputs are restored before reconnect callbacks.
- Hardware flow control (`FlowControl::Hardware`) owns RTS: manual RTS writes fail with `UnsupportedOperation`, and switching to hardware flow control discards saved manual RTS state. DTR stays independent.
- **Persistent BREAK**: `set_break_enabled(true/false)` and `is_break_enabled()` (local state; cleared on close/disconnect and never replayed on reconnect).
- **Timed BREAK**: `async_send_break(duration, callback)` (non-blocking) and `send_break(duration)` (blocking caller; rejected on the I/O thread with `resource_deadlock_would_occur`). Overlapping BREAK requests fail with `std::errc::operation_in_progress`.
- **Pinout polling (opt-in)**: `on_pinout_changed(callback, interval)` samples modem lines periodically (default `20 ms`, not edge capture). Pass an empty callback `{}` to stop polling.
- **Line error counters (Linux only)**: `line_error_counters()` queries `TIOCGICOUNT`; returns `UnsupportedOperation` on macOS, Windows, or unsupported Linux drivers.
- **Parity**: `Parity::Mark` and `Parity::Space` are supported on Windows and Linux (`CMSPAR`); macOS returns `UnsupportedOperation`.

## Threading & Lifecycle

- `Serial` is move-only. Moved-from instances safely return `SerialError::DeviceDisconnected` / `ConnectionState::Closed`.
- `on_data`, `on_data_borrowed`, `on_pinout_changed`, `on_disconnect`, `on_reconnect`, and async completion callbacks execute on Astrial's I/O thread.
- `close()` may be called from callbacks or any thread, but the `Serial` object itself must be destroyed outside its I/O thread.
- On macOS, `close()` discards unsent output from the TTY queue so a stalled peer does not hold up shutdown. A successful write means the driver accepted the bytes; it does not confirm peer delivery.
- Automatic reconnect detects device loss through active read/write I/O.
