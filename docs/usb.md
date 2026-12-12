# USB Guide: Bulk and EP0 control transfers

Include `<astrial/usb.hpp>` (or `<astrial/astrial.hpp>` when USB is enabled) and link `astrial::usb` (or `astrial::astrial`). All USB symbols live in `namespace astrial::usb` and share `astrial::ConnectionState`.

Choose `BulkDevice` if you need a bulk IN/OUT pair, with optional control requests on the same handle. Choose `ControlDevice` if you only need EP0. Both are move-only and share the same event loop, cancellation, and reconnect rules.

## Device Discovery & Opening

```cpp
auto devices = astrial::usb::BulkDevice::list_devices();
if (devices)
{
    for (const auto& dev : *devices)
    {
        std::cout << std::hex << dev.vendor_id << ':' << dev.product_id << std::dec
                  << " (" << dev.product << ", SN=" << dev.serial_number << ")\n";
        for (const auto& iface : dev.interfaces)
        {
            std::cout << "  interface " << +iface.interface_number
                      << ", alt " << +iface.alternate_setting << '\n';
            for (const auto& ep : iface.endpoints)
                std::cout << "    0x" << std::hex << +ep.address << std::dec
                          << ", max packet " << ep.max_packet_size << " bytes\n";
        }
    }
}
```

Both `list_devices()` methods return one `InterfaceInfo` per **alternate setting** in the active configuration. Match by `interface_number` and `alternate_setting`, not vector position. Each entry includes `interface_class`, `interface_subclass`, `interface_protocol` and a vector of `EndpointDescriptor` values. Endpoint addresses include the direction bit; `direction` is `EndpointDirection::In` or `Out`, and `transfer_type` is `TransferType::Control`, `Isochronous`, `Bulk` or `Interrupt`. A zero-endpoint interface has an empty endpoint list: EP0 belongs to the device and is not listed. If the active configuration cannot be read, the device still appears with an empty `interfaces` vector.

Open the bulk pair using either the fluent builder or a `BulkConfig` struct:

```cpp
auto device = astrial::usb::BulkDevice::builder()
                  .device(0x2fe3, 0x574d)
                  .serial_number("0001")          // optional
                  .interface_number(0)
                  .endpoints(0x81, 0x01)          // IN, OUT
                  .read_queue_depth(8)            // 1..32, default 8
                  .auto_detach_kernel_driver(true)
                  .auto_reconnect(true, std::chrono::milliseconds(500))
                  .open();
```

You can also open a previously enumerated `DeviceInfo` directly via `BulkDevice::open(info, config)` or `builder.open(info)`. Astrial rechecks the active configuration on open and reconnect. The primary bulk interface must expose the requested Bulk IN/OUT pair on alternate setting 0. Discovery does not select a different alternate setting.

## Composite devices: which interfaces should Astrial claim?

Suppose interface 0 has bulk endpoints `0x81` and `0x02`, and interface 1 is a vendor control interface with class/subclass/protocol `FF/57/43` and zero endpoints.

**If your application owns both interfaces**, use one handle:

```cpp
namespace usb = astrial::usb;
auto both = usb::BulkDevice::builder()
                .device(0x2fe3, 0x574d)
                .interface_number(0).endpoints(0x81, 0x02)
                .extra_interface(1)
                .open();
```

`extra_interface(n)` appends a number; `extra_interfaces({1, 2})` replaces the list (`BulkConfig::extra_interfaces`). Astrial validates all numbers before claiming any, ignores duplicates including the primary, and imposes no endpoint requirements on extras. The primary is claimed first. The bulk default, `auto_detach_kernel_driver(true)`, applies to every requested interface. A failed claim rolls back earlier claims in reverse order and returns the mapped error. Close and disconnect release all claims after transfers drain; reconnect repeats validation and claiming.

**If a driver such as Linux `gs_usb` owns interface 0**, leave it alone and claim only interface 1:

```cpp
auto ctrl = usb::ControlDevice::builder()
                .device(0x2fe3, 0x574d)
                .interface_number(1)
                .open();
```

`ControlDevice` needs no bulk endpoints. Its builder supports the same VID/PID, serial number and port path filters, or `builder.open(info)`. You can also use `ControlDevice::open(config)` or `ControlDevice::open(info, config)`. A default `ControlConfig` selects interface 0, leaves kernel drivers attached, disables auto-reconnect (interval 500 ms if enabled), and runs a background event thread.

## EP0 control transfers

The following examples use illustrative vendor requests to interface 1. Substitute the request codes and field values from your firmware protocol. Use `both` instead of `ctrl` for the same requests alongside active bulk I/O.

```cpp
if (ctrl)
{
    // bmRequestType, bRequest, wValue, wIndex
    const usb::ControlSetup read_status{0xc1, 0x01, 0, 1};
    std::array<uint8_t, 16> reply{};
    auto received = ctrl->control_transfer(read_status, reply);
    if (received)
        consume(std::span(reply).first(*received)); // IN can return a short reply

    const usb::ControlSetup configure{0x41, 0x02, 0, 1};
    constexpr std::array<uint8_t, 2> command{0x12, 0x34};
    auto sent = ctrl->control_transfer(configure, command, std::chrono::milliseconds{250});
    if (!sent)
        std::cerr << sent.error().message() << '\n';
}
```

- `ControlSetup::request_type` bit 7 chooses IN (set) or OUT (clear). Pass `value` and `index` in host byte order. Astrial encodes them little-endian and sets `wLength` from the span size. For interface recipients, set `index` yourself; claiming an interface does not rewrite the setup packet.
- `std::span<uint8_t>` supports both directions. `std::span<const uint8_t>` is OUT-only; use `std::span<const uint8_t>{}` for a request without a data stage. A const IN buffer, more than 65,535 bytes or an invalid timeout returns `Error::InvalidArgument`.
- The result is `tl::expected<std::size_t, std::error_code>`. Success counts data bytes only. Each request has its own transfer and buffer, independent of the bulk write slot. Concurrent callers are supported. The timeout defaults to 1,000 ms and must be a positive millisecond count that fits in an unsigned int.
- A deadline triggers cancellation **and drain** before `Error::TransferTimeout` returns, so cleanup can extend past the deadline. Other completion errors include `TransferStalled`, `TransferOverflow`, `TransferCancelled` and `DeviceDisconnected`. A disconnect cancels outstanding requests; reconnect does not replay them.
- Do not call blocking `control_transfer()` or `write()` from a callback on the same device. Both return `std::errc::resource_deadlock_would_occur`.

The next two sections cover `BulkDevice` only.

## Reading Data

### Owned Mode (Page-Aligned / Zero-Copy DMA)

```cpp
device->start_reads({.buffer_size = 64 * 1024},
                    [](const std::error_code& error, std::span<const uint8_t> data) {
                        if (!error)
                            consume(data); // valid until callback returns
                    });
```

Astrial allocates `read_queue_depth` page-aligned buffers automatically. Where the platform/kernel supports usbfs DMA memory (`libusb_dev_mem_alloc`), Astrial allocates directly from DMA memory (zero-copy) and reallocates across reconnects. Call `read_buffer_info()` to inspect `buffer_size`, `depth`, `page_aligned`, and `zero_copy`.

### Borrowed Mode & `BufferPool`

For zero-copy delivery into caller-managed memory with backpressure:

```cpp
auto pool = astrial::usb::BufferPool::create(64 * 1024, 8).value();

device->start_reads_borrowed(
    [&] { return pool.acquire(); },
    [&](const std::error_code& error, astrial::usb::BorrowedBuffer buf, std::size_t n) {
        if (!error)
            consume(buf.bytes.first(n));
        pool.release(buf);
        device->resume_reads(); // wake if pool was previously exhausted
    });
```

- Returning an empty `BorrowedBuffer` pauses read submission until `resume_reads()` is called.
- `stop_reads()` cancels active IN transfers and synchronously returns every outstanding borrowed buffer (must not be called from a USB callback).
- `BufferPool` allocates reusable page-aligned buffers that survive device reconnects, with O(1) acquire/release and duplicate-release protection.

## Writing Data

Only one OUT write may be in flight at a time (`Error::InterfaceBusy` is returned if a write is already active):

- **Synchronous `write(data, timeout, options)`**: blocks the caller up to `timeout` (default `5000 ms`). On timeout, Astrial cancels and drains the transfer before returning `Error::TransferTimeout` so caller memory is never touched after return. Calling `write()` from the device's event thread returns `std::errc::resource_deadlock_would_occur`.
- **Owned asynchronous `async_write(data, callback, options)`**: copies `data` internally and submits immediately; the caller may reuse or destroy `data` right away.
- **Borrowed asynchronous `async_write_borrowed(data, callback, options)`**: zero-copy submit; the caller must keep `data` alive and unchanged until `callback` executes.

### Zero-Length Packets (ZLP)

USB bulk transfers have no inherent message framing. By default, Astrial sends only the exact payload. If your device protocol requires a short packet to delimit messages whose length is an exact multiple of `maximum_packet_size_out`, opt in explicitly:

```cpp
device->write(payload, std::chrono::milliseconds(5000),
              {.append_zero_length_packet = true});
```

On Linux this uses `LIBUSB_TRANSFER_ADD_ZERO_PACKET`; on macOS and Windows Astrial submits an explicit follow-up zero-length transfer.

## Event Loop Modes

- **Background event thread (default, `run_event_thread = true`)**: Astrial runs a dedicated libusb event thread; callbacks execute on that thread.
- **Owner-driven polling (`run_event_thread = false`)**: no background thread is spawned. Drive event processing on your own thread with `poll_events(timeout)` (returns `true` if a transfer completed, `false` on timeout/idle). Blocking `control_transfer()` drives events itself under the manual event lock; no separate polling thread is needed. Other callbacks can run on the calling thread. Manual control requests serialize, and time waiting for the lock counts toward the timeout. Keep polling between operations for asynchronous bulk I/O and reconnect. Calling `poll_events()` when `run_event_thread == true` returns `Error::NotSupported`.

## Diagnostics, Reconnect & Lifecycle

- `BulkDevice::endpoint_info()` returns negotiated `maximum_packet_size_in` and `maximum_packet_size_out`.
- `BulkDevice::stats()` returns `astrial::usb::Stats`. It is always ABI-available; configure with `-DASTRIAL_USB_STATS=ON` to collect live counters (otherwise it returns zeros with zero hot-path overhead).
- `on_disconnect(cb)` and `on_reconnect(cb)` report connection transitions; `state()` and `is_open()` mirror `astrial::Serial`.
- `close()` may be called from a callback, but final cleanup is deferred. Call `close()` again or destroy the device outside its event thread. Keep either device object alive until all calling threads have returned. Moved-from objects report `Closed`; transfers return `Error::DeviceDisconnected`.
