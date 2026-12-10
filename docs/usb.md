# USB Bulk Guide (`astrial::usb::BulkDevice`)

Include `<astrial/usb.hpp>` (or `<astrial/astrial.hpp>` when USB is enabled) and link `astrial::usb` (or `astrial::astrial`). All USB symbols live in `namespace astrial::usb` and share `astrial::ConnectionState`.

## Device Discovery & Opening

```cpp
auto devices = astrial::usb::BulkDevice::list_devices();
if (devices)
{
    for (const auto& dev : *devices)
    {
        std::cout << std::hex << dev.vendor_id << ':' << dev.product_id << std::dec
                  << " (" << dev.product << ", SN=" << dev.serial_number << ")\n";
    }
}
```

Open using either the fluent builder or a `BulkConfig` struct:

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

You can also open a previously enumerated `DeviceInfo` directly via `BulkDevice::open(info, config)` or `builder.open(info)`. Before claiming an interface, Astrial validates that the selected interface exposes the requested Bulk IN/OUT endpoints.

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
- **Owner-driven polling (`run_event_thread = false`)**: no background thread is spawned. Drive event processing on your own thread with `poll_events(timeout)` (returns `true` if a transfer completed, `false` on timeout/idle). Calling `poll_events()` when `run_event_thread == true` returns `Error::NotSupported`.

## Diagnostics, Reconnect & Lifecycle

- `endpoint_info()` returns negotiated `maximum_packet_size_in` and `maximum_packet_size_out`.
- `stats()` returns `astrial::usb::Stats`. It is always ABI-available; configure with `-DASTRIAL_USB_STATS=ON` to collect live counters (otherwise it returns zeros with zero hot-path overhead).
- `on_disconnect(cb)` and `on_reconnect(cb)` report connection transitions; `state()` and `is_open()` mirror `astrial::Serial`.
- `close()` may be called from a callback, but the `BulkDevice` object must be destroyed from another thread so its event thread can join cleanly.
