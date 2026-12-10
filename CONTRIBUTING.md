# Contributing to Astrial

Thank you for your interest in contributing to Astrial!

## Getting Started

1. Ensure you have a C++20 compiler and CMake ≥ 3.22.
2. Install `libusb-1.0` if you are working on `astrial::usb` (optional for serial-only changes).
3. Build and run the software test suite:

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Debug -DASTRIAL_IO_URING=OFF \
  -DCMAKE_COMPILE_WARNING_AS_ERROR=ON
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

## Guidelines

- **Formatting**: Format modified C/C++ files using the repository's `.clang-format` and `.editorconfig`.
- **Warnings**: Keep builds warning-free under `-Wall -Wextra -Wpedantic` (GCC/Clang) and `/W4` (MSVC).
- **License headers**: Add `/* SPDX-License-Identifier: ISC */` (C/C++) or `# SPDX-License-Identifier: ISC` (CMake) at the top of every new owned file.
- **Public API hygiene**:
  - Place core/serial symbols in `namespace astrial` and USB symbols in `namespace astrial::usb`.
  - Do not leak ASIO, libusb, or platform headers through `include/astrial/`.
- **Testing**:
  - Default `ctest` runs must not depend on physical hardware.
  - Use `ASTRIAL_REQUIRE` (`tests/test_assert.hpp`) instead of `assert()` so checks remain active in Release builds.
  - Verify both `-DASTRIAL_ENABLE_USB=ON` and `-DASTRIAL_ENABLE_USB=OFF` when touching CMake or shared headers.
- **Documentation**: Update `README.md`, `README.zh-CN.md`, and the relevant file under `docs/` when changing public behavior or build options.
