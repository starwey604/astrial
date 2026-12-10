# Changelog

All notable changes to Astrial are documented in this file.

## [0.1.0] - Unreleased

### Added
- Unified `astrial::` (core + serial) and `astrial::usb::` namespaces with clean public header layout under `include/astrial/{core,serial,usb}`.
- Shared `astrial::ConnectionState` (`Disconnected`, `Connected`, `Reconnecting`, `Closed`) and `is_open()` across both `Serial` and `usb::BulkDevice`.
- First-class CMake targets `astrial::serial`, `astrial::usb`, and umbrella `astrial::astrial`, with `ASTRIAL_ENABLE_USB=AUTO|ON|OFF` and full `cmake --install` / `find_package(astrial CONFIG REQUIRED)` support.
- Ergonomic USB Bulk APIs: `BulkDevice::builder()`, owned-copy `async_write()`, synchronous `write()` with safe timeout cancellation & drain, and owner-driven `poll_events()`.
- USB Bulk examples under `examples/usb/` alongside reorganized serial examples under `examples/serial/`.
- Release-safe `ASTRIAL_REQUIRE` test assertions, ThreadSanitizer-verified concurrent serial write tests, and expanded USB unit tests.
- Modularized `src/serial/` and `src/usb/` implementations, `.clang-format`, `.editorconfig`, `CONTRIBUTING.md`, `THIRD_PARTY_NOTICES.md`, and `docs/`.

### Changed
- Unified repository licensing and SPDX headers to the ISC License.
- Replaced the single-producer serial write queue with a mutex-protected queue for multi-threaded write safety and removed the `readerwriterqueue` dependency.
- Made `usb::BulkDevice::stats()` and `usb::Stats` ABI-stable (always declared; `ASTRIAL_USB_STATS` is now a private build option).
- Consolidated HIL build flags into `ASTRIAL_BUILD_HIL` and organized tests into `tests/{unit,integration,hil}/` (with Zephyr reference firmware under `tests/hil/firmware/zephyr/`).
- Changed `ASTRIAL_IO_URING` to opt-in (`OFF` by default) so `astrial::serial` has zero external runtime dependencies out of the box and works seamlessly in restricted container/sandbox environments.

### Fixed
- `Serial::write()` deadlock detection when called from an I/O callback, moved-from safety across all `Serial` methods, and cross-thread `is_open()` race.
- Default `SerialBuilder` baud rate (`115200`) and validation against zero baud rate.
- `get_serial_category()` ODR issue and Windows `CP_UTF8` port string conversion.
- O(1) duplicate-release guard in `astrial::usb::BufferPool`.
- Release CI `usb_smoke` assertions previously compiled out by `NDEBUG`.
