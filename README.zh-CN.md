# Astrial

[English](README.md) | 简体中文

现代 C++20 跨平台主机侧设备通信库，面向与嵌入式设备的通信场景。

- **串口（`astrial::serial`）** — 基于内置独立版 ASIO 的异步/同步串口 I/O，支持跨平台端口发现（VID/PID、厂商、序列号）、运行时重配置、RS-232 控制线与 BREAK、借用式零拷贝 I/O 和断线自动重连，无外部运行时依赖。
- **USB（`astrial::usb`）** — 基于 `libusb-1.0` 的 Bulk 传输和 EP0 控制传输，提供设备、接口和端点枚举、Builder 与配置结构体双风格打开、页对齐/零拷贝 DMA 读取、借用缓冲池（`BufferPool`）与背压、同步/异步写入、显式 ZLP 控制、可选 `poll_events()` 及断线自动重连。

## 平台支持

| 能力 | Linux | macOS | Windows |
| --- | --- | --- | --- |
| 串口 I/O（`astrial::Serial`） | 支持（epoll / io_uring） | 支持 | 支持（IOCP） |
| 串口端口发现 | sysfs（`/sys/class/tty`） | IOKit（`IOSerialBSDClient`） | SetupAPI |
| RS-232 DTR/RTS、状态查询、BREAK | 支持 | 支持 | 支持 |
| Mark / Space 校验 | 支持（`CMSPAR`） | 不支持 | 支持 |
| 线路错误计数器 | 支持（`TIOCGICOUNT`） | 不支持 | 不支持 |
| USB Bulk（`astrial::usb::BulkDevice`） | 支持（`libusb-1.0`，DMA 零拷贝） | 支持（`libusb-1.0`） | 支持（`libusb-1.0`） |

需要 **C++20** 编译器（GCC、Clang 或 MSVC）与 **CMake ≥ 3.22**。独立版 ASIO 与 `tl::expected` 已内置；`libusb-1.0` 为可选系统依赖，默认自动探测（`ASTRIAL_ENABLE_USB=AUTO`）。

## 快速开始

### 串口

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

### USB 复合设备与 EP0 控制传输

`BulkDevice::list_devices()` 和 `ControlDevice::list_devices()` 通过 `DeviceInfo::interfaces` 返回当前配置中各接口的所有备用设置（包括没有端点的接口）。可先查看接口的类、子类、协议和 `endpoints`，再选择打开方式：

- **同时使用 Bulk 和控制接口**：在上面的 Bulk 构建器中添加 `.extra_interface(1)`，打开和重连时都会同时申请两个接口。Bulk 读写期间也可以调用 `device->control_transfer(setup, data)`。
- **让内核驱动继续使用接口 0**：用 `ControlDevice` 只申请接口 1。该接口无需 Bulk 端点，默认不分离内核驱动。

```cpp
auto ctrl = astrial::usb::ControlDevice::builder()
                .device(0x2fe3, 0x574d).interface_number(1).open();
if (ctrl)
{
    std::array<uint8_t, 16> reply{};
    // 向接口 1 发起厂商自定义 IN 请求，请根据固件协议填写请求码。
    auto count = ctrl->control_transfer({0xc1, 0x01, 0, 1}, reply);
    if (count)
        std::cout << *count << " bytes received\n";
}
```

OUT 请求、超时和手动轮询详见 [USB 使用指南](docs/usb.md)。

也可直接包含总头文件 `<astrial/astrial.hpp>`（或 `<astrial.hpp>`），链接 `astrial::astrial` 或 `astrial::usb` 时会自动包含 USB 接口。

## 构建与集成

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

Windows 上可通过 `vcpkg.json` 提供的 `usb` feature 启用 USB：

```powershell
cmake -S . -B build `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DVCPKG_MANIFEST_FEATURES=usb -DASTRIAL_ENABLE_USB=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

Astrial 导出三个标准 CMake 目标（支持 `find_package(astrial CONFIG REQUIRED)`、`add_subdirectory` 或 `FetchContent`）：

- `astrial::astrial` — 聚合目标（始终链接 `astrial::serial`，启用 USB 时同时链接 `astrial::usb`）
- `astrial::serial` — 纯串口传输（零外部运行时依赖）
- `astrial::usb` — USB Bulk 与控制传输（链接 `libusb-1.0`）

```cmake
include(FetchContent)
FetchContent_Declare(astrial
    GIT_REPOSITORY https://github.com/starwey604/astrial.git
    GIT_TAG        v0.2.0)
FetchContent_MakeAvailable(astrial)
target_link_libraries(my_app PRIVATE astrial::astrial)
```

| CMake 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `ASTRIAL_ENABLE_USB` | `AUTO` | USB 传输开关：`AUTO`、`ON` 或 `OFF` |
| `ASTRIAL_BUILD_EXAMPLES` | `ON`（顶层项目） | 构建 `examples/` 下的示例程序 |
| `ASTRIAL_BUILD_TESTS` | `ON`（顶层项目） | 构建并注册纯软件 CTest 目标 |
| `ASTRIAL_BUILD_HIL` | `OFF` | 构建硬件在环（HIL）测试与工具 |
| `ASTRIAL_USB_STATS` | `OFF` | 启用 USB 传输统计计数器（`BulkDevice::stats()`） |
| `ASTRIAL_IO_URING` | `OFF` | 在 Linux 内核 ≥ 5.15 上按需启用 `liburing` 后端 |
| `ASTRIAL_ENABLE_IPO` | `ON` | 为优化构建配置开启 IPO/LTO |
| `ASTRIAL_READ_BUFFER_SIZE` | `4096` | 串口内部接收缓冲区大小（字节） |
| `ASTRIAL_INSTALL` | `ON`（顶层项目） | 生成安装与 `find_package` 导出规则 |

## 性能基准

以下数据来自 **NXP FRDM-MCXN947**（USB 2.0 High-Speed）在 **Linux** 与 **Windows** 双平台的真机实测，横向对比 `astrial::Serial`、`Qt6::SerialPort`（`QSerialPort` 主线程与独立 `QThread`）及原生系统调用（`epoll` / `OVERLAPPED`），以及 `astrial::usb::BulkDevice` 与裸 `libusb-1.0`：

![Astrial vs QSerialPort 性能基准对比](docs/assets/benchmark-summary.svg)

| 测试项（FRDM-MCXN947 USB HS） | Linux（`Astrial` vs 对照组） | Windows（`Astrial` vs 对照组） |
| --- | --- | --- |
| **串口 64 B 回显** | **118.9 µs** / **3.9% CPU**（Raw OS 121.6 µs / 3.7%；`QSerialPort` 123.5 µs / **9.9% CPU**） | **124.6 µs** / **9.3% CPU**（Raw OS 124.7 µs / 11.8%；`QSerialPort` 157 µs / **57–63% CPU**） |
| **串口 64 B 回显（UI 负载 8 ms / 16 ms）** | **p99 129.9 µs**，**0.53 MiB/s**（`QSerialPort` 主线程 **8,138 µs**，0.25 MiB/s） | **p99 166.1 µs**，**0.48 MiB/s**（`QSerialPort` 主线程 **8,184 µs**，0.18 MiB/s） |
| **串口 4 KiB 单向 RX 流** | **7.97 MiB/s**，**3.4% CPU**，0 堆分配（`QSerialPort` 4.3–4.4% CPU） | **8.11 MiB/s**，**1.6% CPU**，0 堆分配（`QSerialPort` **17.2–20.3% CPU**） |
| **USB Bulk 64 B 回显** | **79.1–80.0 µs**（裸 `libusb-1.0`：79.0 µs） | **95.0–98.7 µs**（裸 `libusb-1.0`：95.5 µs） |
| **USB Bulk 4 KiB RX / TX 流** | **38.40 / 21.92 MiB/s**，0 堆分配（贴平裸 `libusb-1.0`） | **31.9–32.5 / 21.87 MiB/s**，0 堆分配（贴平裸 `libusb-1.0`：32.9 / 21.9 MiB/s） |

完整可复现的基准源码、Zephyr 固件、Linux PTY（含 `epoll` vs `io_uring`）结果、原始 JSON 数据与全部图表见：**[starwey604/astrial-bench](https://github.com/starwey604/astrial-bench)**。

## 文档

- [串口使用指南](docs/serial.md) — 串口配置、RS-232 控制线、BREAK、状态轮询、借用式零拷贝 I/O 与线程约束
- [USB 使用指南](docs/usb.md) — 描述符枚举、复合设备接口、EP0 控制传输、自有 DMA 读取、借用缓冲池 `BufferPool`、背压、同步/异步写入、ZLP、`poll_events()` 与统计计数
- [示例代码](examples/) — 串口与 USB Bulk 完整示例

## 许可证

Astrial 采用 [ISC 许可证](LICENSE)。

第三方依赖许可：
- **独立版 ASIO**（`3rdparty/asio`，`astrial::serial` 私有依赖）— Boost Software License 1.0（`BSL-1.0`，[许可文本](3rdparty/asio/LICENSE_1_0.txt)）
- **`tl::expected`**（`3rdparty/tl-expected`，公共头文件）— Creative Commons Zero v1.0（`CC0-1.0`）
- **`libusb-1.0`**（`astrial::usb` 可选系统依赖，未内置）— `LGPL-2.1-or-later`
