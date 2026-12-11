# Astrial

[English](README.md) | 简体中文

一个现代 C++20 跨平台主机侧设备通信库，面向与嵌入式设备的通信场景。

Astrial 在统一、现代的 API 之下提供两种传输能力：

- **串口（`astrial::serial`）** — 基于独立版 ASIO 的异步/同步串口 I/O，支持跨平台端口发现（VID/PID、厂商、序列号）、运行时重配置、RS-232 控制线与 BREAK、借用式零拷贝 I/O 和断线自动重连。无任何外部运行时依赖。
- **USB Bulk（`astrial::usb`）** — 基于 `libusb-1.0` 的原生 USB Bulk 传输，提供设备枚举、Builder 与配置结构体双风格打开、页对齐/零拷贝 DMA 自有缓冲读取、借用缓冲池（`BufferPool`）与背压、同步/异步写入、显式 ZLP 控制、可选调用方驱动的 `poll_events()` 以及断线自动重连。

---

## 特性与平台支持

| 能力 | Linux | macOS | Windows |
| --- | --- | --- | --- |
| 串口 I/O（`astrial::Serial`） | 支持（epoll / io_uring） | 支持 | 支持（IOCP） |
| 串口端口发现 | sysfs（`/sys/class/tty`） | IOKit（`IOSerialBSDClient`） | SetupAPI |
| RS-232 DTR/RTS、状态查询、BREAK | 支持 | 支持 | 支持 |
| Mark / Space 校验 | 支持（`CMSPAR`） | 不支持 | 支持 |
| 线路错误计数器 | 支持（`TIOCGICOUNT`） | 不支持 | 不支持 |
| USB Bulk（`astrial::usb::BulkDevice`） | 支持（libusb 1.0，支持 DMA 零拷贝） | 支持（libusb 1.0） | 支持（libusb 1.0） |

- **编译器**：支持 C++20（GCC、Clang 或 MSVC）
- **构建系统**：CMake ≥ 3.22
- **内置依赖**：独立版 ASIO 与 `tl::expected`（仅使用串口时无需任何包管理器）
- **可选 USB 依赖**：`libusb-1.0`（默认 `ASTRIAL_ENABLE_USB=AUTO` 自动探测）

---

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

也可以直接包含总头文件 `<astrial/astrial.hpp>`（或 `<astrial.hpp>`），链接 `astrial::astrial` 或 `astrial::usb` 时会自动暴露 USB 接口。

---

## 构建与集成

### 独立构建

```bash
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel
ctest --test-dir build --output-on-failure
```

默认配置 `ASTRIAL_ENABLE_USB=AUTO` 会在检测到 `libusb-1.0` 时自动启用 `astrial::usb`，未安装时则平滑回退为纯串口构建。

在 Windows 上可通过仓库自带的 `vcpkg.json` 启用 `usb` feature：

```powershell
cmake -S . -B build `
  -DCMAKE_TOOLCHAIN_FILE="$env:VCPKG_ROOT\scripts\buildsystems\vcpkg.cmake" `
  -DVCPKG_TARGET_TRIPLET=x64-windows `
  -DVCPKG_MANIFEST_FEATURES=usb `
  -DASTRIAL_ENABLE_USB=ON
cmake --build build --config Release --parallel
ctest --test-dir build -C Release --output-on-failure
```

### CMake 集成（`add_subdirectory` / `FetchContent` / `find_package`）

Astrial 导出三个标准 CMake 目标：

| 目标 | 说明 |
| --- | --- |
| `astrial::astrial` | 聚合目标：始终链接 `astrial::serial`，启用 USB 时同时链接 `astrial::usb` |
| `astrial::serial` | 纯串口传输（零外部运行时依赖） |
| `astrial::usb` | USB Bulk 传输（启用 USB 时可用，链接 `libusb-1.0`） |

**安装后通过 `find_package` 使用：**

```cmake
find_package(astrial CONFIG REQUIRED)
target_link_libraries(my_app PRIVATE astrial::astrial)
# 也可按需单独链接：
# target_link_libraries(my_app PRIVATE astrial::serial)
# target_link_libraries(my_app PRIVATE astrial::usb)
```

**通过 `FetchContent` 使用：**

```cmake
include(FetchContent)
FetchContent_Declare(astrial
    GIT_REPOSITORY https://github.com/starwey604/astrial.git
    GIT_TAG        v0.1.0)
FetchContent_MakeAvailable(astrial)
target_link_libraries(my_app PRIVATE astrial::astrial)
```

### CMake 构建选项

| 选项 | 默认值 | 说明 |
| --- | --- | --- |
| `ASTRIAL_ENABLE_USB` | `AUTO` | USB Bulk 传输开关：`AUTO`、`ON` 或 `OFF` |
| `ASTRIAL_BUILD_EXAMPLES` | `ON`（顶层项目） | 构建 `examples/` 下的示例程序 |
| `ASTRIAL_BUILD_TESTS` | `ON`（顶层项目） | 构建并向 CTest 注册纯软件测试 |
| `ASTRIAL_BUILD_HIL` | `OFF` | 构建硬件在环（HIL）测试与基准工具 |
| `ASTRIAL_USB_STATS` | `OFF` | 启用 USB 传输统计计数器（`BulkDevice::stats()`） |
| `ASTRIAL_IO_URING` | `OFF` | 在 Linux 内核 ≥ 5.15 上按需启用 `liburing` 后端 |
| `ASTRIAL_ENABLE_IPO` | `ON` | 仅为优化构建配置开启 IPO/LTO |
| `ASTRIAL_READ_BUFFER_SIZE` | `4096` | 串口内部接收缓冲区大小（字节） |
| `ASTRIAL_INSTALL` | `ON`（顶层项目） | 生成安装与 `find_package` 导出规则 |

---

## 性能基准

以下数据来自 **NXP FRDM-MCXN947**（USB 2.0 High-Speed，480 Mbps）在 **Linux** 与 **Windows** 双平台的真机实测，横向对比了 `astrial::Serial`、`Qt6::SerialPort`（`QSerialPort` 主线程与独立 `QThread`）及原生系统调用（`epoll` / `OVERLAPPED`），以及 `astrial::usb::BulkDevice` 与裸 `libusb-1.0`：

![Astrial 硬件基准对比汇总](docs/assets/benchmark-summary.svg)

| 测试项（FRDM-MCXN947 USB HS） | Linux（`Astrial` vs 对照组） | Windows（`Astrial` vs 对照组） |
| --- | --- | --- |
| **串口 64 B 回显** | **118.9 µs** / **3.9% CPU**（Raw OS 121.6 µs / 3.7%；`QSerialPort` 123.5 µs / **9.9% CPU**） | **124.6 µs** / **9.3% CPU**（Raw OS 124.7 µs / 11.8%；`QSerialPort` 157 µs / **57–63% CPU**） |
| **串口 64 B 回显（模拟 UI 负载 8 ms / 16 ms）** | **p99 129.9 µs**，0.53 MiB/s（`QSerialPort` 主线程 **p99 8,138 µs**，0.25 MiB/s） | **p99 166.1 µs**，0.48 MiB/s（`QSerialPort` 主线程 **p99 8,184 µs**，0.18 MiB/s） |
| **串口 4 KiB 单向 RX 流** | **7.97 MiB/s**，**3.4% CPU**，0 堆分配（`QSerialPort` 4.3–4.4% CPU） | **8.11 MiB/s**，**1.6% CPU**，0 堆分配（`QSerialPort` **17.2–20.3% CPU**） |
| **USB Bulk 64 B 回显** | **79.1–80.0 µs**（裸 `libusb-1.0`：79.0 µs） | **95.0–98.7 µs**（裸 `libusb-1.0`：95.5 µs） |
| **USB Bulk 4 KiB RX / TX 流** | **38.40 / 21.92 MiB/s**，**3.8% / 2.7% CPU**，0 堆分配（贴平裸 `libusb-1.0`） | **31.9–32.5 / 21.87 MiB/s**，0 堆分配（贴平裸 `libusb-1.0`：32.9 / 21.9 MiB/s） |

完整可复现的基准源码、Zephyr 固件、Linux PTY（含 `epoll` vs `io_uring`）对比、原始 JSON 数据与全部图表见独立基准仓库：**[starwey604/astrial-bench](https://github.com/starwey604/astrial-bench)**。

---

## 文档与示例

- [串口使用指南](docs/serial.md) — 串口配置、RS-232 控制线、BREAK、状态轮询、借用式零拷贝 I/O 与线程约束
- [USB Bulk 使用指南](docs/usb.md) — 自有 DMA 读取、借用缓冲池 `BufferPool`、背压、同步/异步写入、ZLP、`poll_events()` 与统计计数
- [硬件在环（HIL）测试指南](docs/hil-testing.md) — 物理 RS-232 回环、USB 生命周期/延迟/吞吐基准与 Zephyr 参考固件
- [示例代码](examples/) — 包含串口与 USB Bulk 完整示例
- [贡献指南](CONTRIBUTING.md) · [变更日志](CHANGELOG.md) · [第三方许可说明](THIRD_PARTY_NOTICES.md)

## 许可证

Astrial 采用 [ISC 许可证](LICENSE)。内置第三方库许可详见 [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)。
