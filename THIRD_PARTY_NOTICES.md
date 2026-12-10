# Third-Party Notices

Astrial bundles the following third-party libraries under `3rdparty/`:

## Standalone ASIO (`3rdparty/asio`)

- **License**: Boost Software License 1.0 (`BSL-1.0`)
- **Usage**: Private implementation dependency of `astrial::serial`
- **License text**: See [3rdparty/asio/LICENSE_1_0.txt](3rdparty/asio/LICENSE_1_0.txt)

## `tl::expected` (`3rdparty/tl-expected`)

- **Author**: Sy Brand (TartanLlama)
- **License**: Creative Commons Zero v1.0 Universal (`CC0-1.0`)
- **Usage**: Public header dependency exposed through `astrial::core`

---

## Optional System Dependency

### libusb 1.0

- **License**: GNU Lesser General Public License v2.1 or later (`LGPL-2.1-or-later`)
- **Usage**: Optional dependency linked by `astrial::usb` when `ASTRIAL_ENABLE_USB` is enabled. Not vendored in this repository; supplied by the system package manager or vcpkg.
