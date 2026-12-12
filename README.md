# Astrial

[English](README.md) | [简体中文](README.zh-CN.md)

Modern C++20 cross-platform host-side transport library for embedded devices.

- **Serial (`astrial::serial`)** — Async/sync serial I/O on vendored standalone ASIO, cross-platform port discovery (VID/PID, manufacturer, serial number), runtime reconfiguration, RS-232 modem lines & BREAK, borrowed zero-copy I/O, and auto-reconnect. Zero external runtime dependencies.
- **USB (`astrial::usb`)** — `libusb-1.0`-backed bulk and EP0 control transfers with interface and endpoint discovery, builder & config open, page-aligned / zero-copy DMA reads, borrowed `BufferPool` with backpressure, sync/async writes, explicit ZLP control, optional `poll_events()`, and auto-reconnect.

## Platform Support

| Capability | Linux | macOS | Windows |
| --- | --- | --- | --- |
| Serial I/O (`astrial::Serial`) | Yes (epoll / io_uring) | Yes | Yes (IOCP) |
| Serial port discovery | sysfs (`/sys/class/tty`) | IOKit (`IOSerialBSDClient`) | SetupAPI |
| RS-232 DTR/RTS, pinout, BREAK | Yes | Yes | Yes |
| Mark / Space parity | Yes (`CMSPAR`) | Unsupported | Yes |
| Line error counters | Yes (`TIOCGICOUNT`) | Unsupported | Unsupported |
| USB Bulk (`astrial::usb::BulkDevice`) | Yes (`libusb-1.0`, DMA zero-copy) | Yes (`libusb-1.0`) | Yes (`libusb-1.0`) |

Requires a **C++20** compiler (GCC, Clang, or MSVC) and **CMake ≥ 3.22**. Standalone ASIO and `tl::expected` are vendored; `libusb-1.0` is optional and auto-detected (`ASTRIAL_ENABLE_USB=AUTO`).

## Quick Start

### Serial

```cpp
#include <astrial/serial.hpp>
#include <array>
#include <iostream>

int main()
{
    for (const auto& port : astrial::Serial::list_ports())
        std::cout << port << '\n';

    auto serial = astrial::Serial::builder()
                      .baud_rate(115200)
                      .auto_reconnect(true)
                      .open("/dev/ttyACM0");
    if (!serial)
    {
        std::cerr << "Open failed: " << serial.error().message() << '\n';
        return 1;
    }

    serial->on_data([](std::span<const uint8_t> data) {
        std::cout << "Received " << data.size() << " bytes\n";
    });

    constexpr std::array<uint8_t, 7> payload{'a', 's', 't', 'r', 'i', 'a', 'l'};
    if (auto res = serial->write(payload); !res)
        std::cerr << "Write failed: " << res.error().message() << '\n';
}
```

### USB Bulk

```cpp
#include <astrial/usb.hpp>
#include <array>
#include <iostream>

int main()
{
    auto device = astrial::usb::BulkDevice::builder()
                      .device(0x2fe3, 0x574d)
                      .interface_number(0)
                      .endpoints(0x81, 0x01)
                      .open();
    if (!device)
    {
        std::cerr << "Open failed: " << device.error().message() << '\n';
        return 1;
    }

    device->start_reads({.buffer_size = 64 * 1024},
                        [](const std::error_code& error, std::span<const uint8_t> data) {
                            if (!error)
                                std::cout << "Received " << data.size() << " bytes\n";
                        });

    constexpr std::array<uint8_t, 4> ping{'p', 'i', 'n', 'g'};
    if (auto res = device->write(ping); !res)
        std::cerr << "Write failed: " << res.error().message() << '\n';
}
```

### Composite USB and EP0 control

`BulkDevice::list_devices()` and `ControlDevice::list_devices()` report every alternate setting in `DeviceInfo::interfaces`, including interfaces with no endpoints. Inspect each interface’s class, subclass, protocol and `endpoints` before choosing how to open it:

- **Use bulk and control together:** add `.extra_interface(1)` to the bulk builder above. Both interfaces are claimed on open and reconnect. Call `device->control_transfer(setup, data)` alongside bulk reads and writes.
- **Leave interface 0 with its kernel driver:** open only interface 1 with `ControlDevice`. It requires no bulk endpoints and defaults to keeping kernel drivers attached.

```cpp
auto ctrl = astrial::usb::ControlDevice::builder()
                .device(0x2fe3, 0x574d).interface_number(1).open();
if (ctrl)
{
    std::array<uint8_t, 16> reply{};
    // Example vendor IN request to interface 1; use your firmware's request code.
    auto count = ctrl->control_transfer({0xc1, 0x01, 0, 1}, reply);
    if (count)
        std::cout << *count << " bytes received\n";
}
```

See the [USB guide](docs/usb.md) for OUT requests, timeouts and manual polling.

You can also include `<astrial/astrial.hpp>` (or `<astrial.hpp>`), which exposes Serial and includes USB whenever `astrial::astrial` or `astrial::usb` is linked.

## Building & Integrating

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

On Windows with vcpkg (`vcpkg.json` provides the `usb` feature):

```powershell
cmake -S . -B build `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DVCPKG_MANIFEST_FEATURES=usb -DASTRIAL_ENABLE_USB=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Astrial exports three CMake targets (`find_package(astrial CONFIG REQUIRED)`, `add_subdirectory`, or `FetchContent`):

- `astrial::astrial` — Umbrella target (`astrial::serial` + `astrial::usb` when enabled)
- `astrial::serial` — Serial transport only (zero external runtime dependencies)
- `astrial::usb` — USB bulk and control transfers (`libusb-1.0`)

```cmake
include(FetchContent)
FetchContent_Declare(astrial
    GIT_REPOSITORY https://github.com/starwey604/astrial.git
    GIT_TAG        v0.2.0)
FetchContent_MakeAvailable(astrial)
target_link_libraries(my_app PRIVATE astrial::astrial)
```

| CMake Option | Default | Description |
| --- | --- | --- |
| `ASTRIAL_ENABLE_USB` | `AUTO` | USB transport: `AUTO`, `ON`, or `OFF` |
| `ASTRIAL_BUILD_EXAMPLES` | `ON` (top-level) | Build executables under `examples/` |
| `ASTRIAL_BUILD_TESTS` | `ON` (top-level) | Build and register software CTest targets |
| `ASTRIAL_BUILD_HIL` | `OFF` | Build hardware-in-the-loop tests and tools |
| `ASTRIAL_USB_STATS` | `OFF` | Enable USB transfer counters (`BulkDevice::stats()`) |
| `ASTRIAL_IO_URING` | `OFF` | Opt-in `liburing` backend on Linux kernel ≥ 5.15 |
| `ASTRIAL_ENABLE_IPO` | `ON` | Enable IPO/LTO for optimized builds |
| `ASTRIAL_READ_BUFFER_SIZE` | `4096` | Internal serial receive buffer size in bytes |
| `ASTRIAL_INSTALL` | `ON` (top-level) | Generate `cmake --install` and package config rules |

## Benchmarks

Real-hardware measurements on an **NXP FRDM-MCXN947** (USB 2.0 High-Speed) across **Linux** and **Windows**, comparing `astrial::Serial` against `Qt6::SerialPort` (`QSerialPort`, main thread and worker `QThread`) and native OS APIs (`epoll` / `OVERLAPPED`), plus `astrial::usb::BulkDevice` against raw `libusb-1.0`:

![Astrial vs QSerialPort Benchmark Summary](docs/assets/benchmark-summary.svg)

| Workload (FRDM-MCXN947 USB HS) | Linux (`Astrial` vs baseline) | Windows (`Astrial` vs baseline) |
| --- | --- | --- |
| **Serial 64 B echo** | **118.9 µs** / **3.9% CPU** (Raw OS 121.6 µs / 3.7%; `QSerialPort` 123.5 µs / **9.9% CPU**) | **124.6 µs** / **9.3% CPU** (Raw OS 124.7 µs / 11.8%; `QSerialPort` 157 µs / **57–63% CPU**) |
| **Serial 64 B echo (UI load 8 ms / 16 ms)** | **p99 129.9 µs**, **0.53 MiB/s** (`QSerialPort` main: **8,138 µs**, 0.25 MiB/s) | **p99 166.1 µs**, **0.48 MiB/s** (`QSerialPort` main: **8,184 µs**, 0.18 MiB/s) |
| **Serial 4 KiB RX stream** | **7.97 MiB/s**, **3.4% CPU**, 0 allocs (`QSerialPort` 4.3–4.4% CPU) | **8.11 MiB/s**, **1.6% CPU**, 0 allocs (`QSerialPort` **17.2–20.3% CPU**) |
| **USB Bulk 64 B echo** | **79.1–80.0 µs** (Raw `libusb-1.0`: 79.0 µs) | **95.0–98.7 µs** (Raw `libusb-1.0`: 95.5 µs) |
| **USB Bulk 4 KiB RX / TX stream** | **38.40 / 21.92 MiB/s**, 0 allocs (matches Raw `libusb-1.0`) | **31.9–32.5 / 21.87 MiB/s**, 0 allocs (matches Raw `libusb-1.0`: 32.9 / 21.9 MiB/s) |

Full reproducible benchmark source, Zephyr firmwares, Linux PTY (`epoll` vs `io_uring`) results, raw JSON datasets, and charts: **[starwey604/astrial-bench](https://github.com/starwey604/astrial-bench)**.

## Documentation

- [Serial Guide](docs/serial.md) — Configuration, RS-232 controls, BREAK, pinout polling, borrowed zero-copy I/O, and threading rules
- [USB Guide](docs/usb.md) — Discovery, composite interfaces, EP0 control transfers, owned DMA reads, borrowed `BufferPool`, backpressure, sync/async writes, ZLP, `poll_events()`, and stats
- [Examples](examples/) — Runnable `serial` and `usb` examples

## License

Astrial is licensed under the [ISC License](LICENSE).

Third-party dependencies:
- **Standalone ASIO** (`3rdparty/asio`, private to `astrial::serial`) — Boost Software License 1.0 (`BSL-1.0`, [license](3rdparty/asio/LICENSE_1_0.txt))
- **`tl::expected`** (`3rdparty/tl-expected`, public header) — Creative Commons Zero v1.0 (`CC0-1.0`)
- **`libusb-1.0`** (optional system dependency for `astrial::usb`, not vendored) — `LGPL-2.1-or-later`
