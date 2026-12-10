# Astrial — Agent & Contributor Guide

Cross-platform C++20 host-side device transport library (`astrial::serial` + `astrial::usb`).

## Repository Map

| Path | Role |
| --- | --- |
| `include/astrial/` | Public headers: `astrial.hpp`, `core/state.hpp`, `serial{,.hpp,/}`, `usb{,.hpp,/}` |
| `include/astrial.hpp` | Convenience umbrella forwarding header |
| `src/serial/` | Serial implementation (ASIO + platform discovery/controls; internal headers in `detail/`) |
| `src/usb/` | USB Bulk implementation (`libusb-1.0`; internal headers in `detail/`) |
| `cmake/` | `FindLibUSB.cmake`, `UseIoUring.cmake`, `astrialConfig.cmake.in` |
| `3rdparty/` | Vendored `asio` (private) and `tl-expected` (public) |
| `examples/{serial,usb}/` | Runnable examples |
| `tests/{unit,integration,hil}/` | Software unit/integration CTest targets + opt-in HIL tools & Zephyr firmware |
| `docs/` | Detailed user guides (`serial.md`, `usb.md`, `hil-testing.md`) |

## Build & Test

```bash
# Full build (auto-detects libusb)
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DASTRIAL_IO_URING=OFF
cmake --build build --parallel
ctest --test-dir build --output-on-failure

# Strict CI-equivalent verification (USB ON + HIL + warnings as errors)
cmake -S . -B build-ci -DCMAKE_BUILD_TYPE=Release \
  -DASTRIAL_ENABLE_USB=ON -DASTRIAL_BUILD_HIL=ON -DASTRIAL_IO_URING=OFF \
  -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
cmake --build build-ci --parallel
ctest --test-dir build-ci --output-on-failure

# Serial-only build (no libusb)
cmake -S . -B build-serial -DASTRIAL_ENABLE_USB=OFF -DASTRIAL_IO_URING=OFF
cmake --build build-serial --parallel
ctest --test-dir build-serial --output-on-failure
```

## Non-Negotiable Invariants

1. **Namespaces & header hygiene**:
   - Public serial & core symbols live in `astrial::`; USB symbols live in `astrial::usb::`.
   - Never expose ASIO, libusb, `<windows.h>`, or internal `detail/` headers under `include/`.
2. **Dependency boundaries**:
   - `astrial::serial` must remain free of external runtime dependencies (never depend on `libusb`).
   - `astrial::usb` is enabled via `ASTRIAL_ENABLE_USB=AUTO|ON|OFF`; `astrial::astrial` aggregates `astrial::serial` plus `astrial::usb` when enabled.
   - Do not gate public ABI types or methods behind `#ifdef` macros (e.g., `BulkDevice::stats()` is always declared; `ASTRIAL_USB_STATS` is private to `src/usb/`).
3. **Testing policy**:
   - Default `ctest` must never require physical hardware.
   - Always use `ASTRIAL_REQUIRE` from `tests/test_assert.hpp` (never `assert()`, which compiles out under `Release`/`NDEBUG`).
   - Prefer PTY / linker `--wrap` tests for software contracts; gate hardware tools behind `ASTRIAL_BUILD_HIL=ON` (CTest HIL entries skip with exit code 77 when absent).
4. **Threading & lifecycle**:
   - Blocking `write()` / `send_break()` must reject calls from the transport's own I/O or event thread with `std::errc::resource_deadlock_would_occur`.
   - Moved-from `Serial` and `usb::BulkDevice` objects must fail safely without UB.
   - Destroying `Serial` or `usb::BulkDevice` must happen outside its own I/O or event thread.
5. **License & style**:
   - Every owned source, header, and CMake file carries `SPDX-License-Identifier: ISC`.
   - Format C/C++ with `.clang-format`; build cleanly under `-Wall -Wextra -Wpedantic` and `/W4`.
   - Keep `build*` and `cmake-build*` out of git.
