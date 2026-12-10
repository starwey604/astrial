# Astrial

[English](README.md) | [简体中文](README.zh-CN.md)

A modern C++20 cross-platform host-side transport library for communicating with embedded devices.

Astrial provides a unified, ergonomic API across two transports:

- **Serial (`astrial::serial`)** — Asynchronous and synchronous serial port I/O built on standalone ASIO, with cross-platform port discovery (VID/PID, manufacturer, serial number), runtime reconfiguration, RS-232 modem lines & BREAK, borrowed zero-copy I/O, and automatic reconnect. Zero external runtime dependencies.
- **USB Bulk (`astrial::usb`)** — First-class libusb-backed USB Bulk transport with device discovery, fluent builder & config open, page-aligned / zero-copy DMA owned reads, borrowed buffer pools with backpressure, synchronous & asynchronous writes, explicit ZLP control, optional owner-driven `poll_events()`, and automatic reconnect.

---

## Features & Platform Support

| Capability | Linux | macOS | Windows |
| --- | --- | --- | --- |
| Serial I/O (`astrial::Serial`) | Yes (epoll / io_uring) | Yes | Yes (IOCP) |
| Serial port discovery | sysfs (`/sys/class/tty`) | IOKit (`IOSerialBSDClient`) | SetupAPI |
| RS-232 DTR/RTS, pinout, BREAK | Yes | Yes | Yes |
| Mark / Space parity | Yes (`CMSPAR`) | Unsupported | Yes |
| Line error counters | Yes (`TIOCGICOUNT`) | Unsupported | Unsupported |
| USB Bulk (`astrial::usb::BulkDevice`) | Yes (libusb 1.0, DMA zero-copy) | Yes (libusb 1.0) | Yes (libusb 1.0) |

- **Compiler**: C++20 compiler (GCC, Clang, or MSVC)
- **Build system**: CMake ≥ 3.22
- **Vendored dependencies**: standalone ASIO and `tl::expected` (no package manager needed for serial)
- **Optional USB dependency**: `libusb-1.0` (`ASTRIAL_ENABLE_USB=AUTO` detects it automatically)

---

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
                      .data_bits(astrial::DataBits::Eight)
                      .parity(astrial::Parity::None)
                      .stop_bits(astrial::StopBits::One)
                      .flow_control(astrial::FlowControl::None)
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

Or include the umbrella header `<astrial/astrial.hpp>` (or `<astrial.hpp>`), which exposes Serial and automatically includes USB when linked against `astrial::astrial` or `astrial::usb`.

---

## Building & Integrating

### Standalone Build

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

By default, `ASTRIAL_ENABLE_USB=AUTO` enables `astrial::usb` whenever `libusb-1.0` is available and falls back cleanly to serial-only otherwise.

On Windows with vcpkg (pinned in `vcpkg.json`):

```powershell
cmake -S . -B build `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DVCPKG_MANIFEST_FEATURES=usb `
  -DASTRIAL_ENABLE_USB=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### CMake Integration (`add_subdirectory` / `FetchContent` / `find_package`)

Astrial exports three CMake targets:

| Target | Contents |
| --- | --- |
| `astrial::astrial` | Umbrella target: links `astrial::serial` and, when enabled, `astrial::usb` |
| `astrial::serial` | Serial transport only (zero external runtime dependencies) |
| `astrial::usb` | USB Bulk transport (available when USB is enabled; links `libusb-1.0`) |

**With `find_package` after `cmake --install`:**

```cmake
find_package(astrial CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE astrial::astrial)
# Or pick individual transports:
# target_link_libraries(my_app PRIVATE astrial::serial)
# target_link_libraries(my_app PRIVATE astrial::usb)
```

**With `FetchContent`:**

```cmake
include(FetchContent)
FetchContent_Declare(astrial
    GIT_REPOSITORY https://github.com/Windewey/astrial.git
    GIT_TAG        v0.1.0)
FetchContent_MakeAvailable(astrial)
target_link_libraries(my_app PRIVATE astrial::astrial)
```

### CMake Options

| Option | Default | Description |
| --- | --- | --- |
| `ASTRIAL_ENABLE_USB` | `AUTO` | USB Bulk transport mode: `AUTO`, `ON`, or `OFF` |
| `ASTRIAL_BUILD_EXAMPLES` | `ON` (top-level) | Build example executables under `examples/` |
| `ASTRIAL_BUILD_TESTS` | `ON` (top-level) | Build and register software tests with CTest |
| `ASTRIAL_BUILD_HIL` | `OFF` | Build hardware-in-the-loop tests and tools |
| `ASTRIAL_USB_STATS` | `OFF` | Collect USB transfer statistics counters (`BulkDevice::stats()`) |
| `ASTRIAL_IO_URING` | `OFF` | Opt-in `liburing` backend on Linux kernel ≥ 5.15 for ASIO |
| `ASTRIAL_ENABLE_IPO` | `ON` | Enable IPO/LTO for optimized build configurations |
| `ASTRIAL_READ_BUFFER_SIZE` | `4096` | Internal serial receive buffer size in bytes |
| `ASTRIAL_INSTALL` | `ON` (top-level) | Generate `cmake --install` and package config rules |

---

## Documentation & Examples

- [Serial Guide](docs/serial.md) — Configuration, RS-232 control lines, BREAK, pinout polling, borrowed zero-copy I/O, and threading rules
- [USB Bulk Guide](docs/usb.md) — Owned DMA reads, borrowed `BufferPool`, backpressure, sync/async writes, ZLP, `poll_events()`, and statistics
- [HIL Testing Guide](docs/hil-testing.md) — Physical RS-232 loopback, USB lifecycle/performance benchmarks, and Zephyr reference firmware
- [Examples](examples/) — Runnable programs for both `serial` and `usb`
- [Contributing](CONTRIBUTING.md) · [Changelog](CHANGELOG.md) · [Third-Party Notices](THIRD_PARTY_NOTICES.md)

## License

Astrial is licensed under the [ISC License](LICENSE). See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) for vendored dependency licenses.
