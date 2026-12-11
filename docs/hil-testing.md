# Hardware-in-the-Loop (HIL) Testing Guide

Default `ctest` runs are strictly software-only (PTY + linker `--wrap` tests) and never require physical hardware. Physical hardware tests and benchmarks are opt-in behind `-DASTRIAL_BUILD_HIL=ON`.

## Building HIL Targets

```bash
cmake -S . -B build-hil -DCMAKE_BUILD_TYPE=Release \
  -DASTRIAL_ENABLE_USB=ON -DASTRIAL_BUILD_HIL=ON
cmake --build build-hil --parallel
```

Enabling `ASTRIAL_BUILD_HIL=ON` automatically enables `ASTRIAL_USB_STATS=ON` because the USB lifecycle tool asserts on transfer counters.

## RS-232 Loopback Test (`astrial_serial_hil`)

`astrial_serial_hil` is registered with CTest and exits with code `77` (CTest skipped) unless both environment variables are set.

1. Disconnect any MCU or external RS-232 peer.
2. Wire a physical DB9 loopback: **2–3** (TXD–RXD), **7–8** (RTS–CTS), and **4–1–6–9** (DTR–DCD–DSR–RI).
3. Run:

```bash
ASTRIAL_HIL_PORT=/dev/ttyUSB0 ASTRIAL_HIL_FIXTURE=rs232-loopback \
  ctest --test-dir build-hil -R '^astrial_serial_hil$' --output-on-failure
```

This validates binary loopback and all DTR/RTS output combinations against CTS/DSR/DCD/RI. Framing variants, hardware flow throttling, BREAK waveforms, and error injection require an independent peer fixture (see Zephyr reference firmware below).

## USB Bulk HIL Tools

USB HIL executables are **not** registered with CTest so machines without a target board stay green.

### Lifecycle & Reconnect (`astrial_usb_lifecycle_hil`)

Targets a Vendor Bulk interface (default `2fe3:574c`, interface `0`, endpoints `0x81`/`0x01`):

```bash
./build-hil/tests/astrial_usb_lifecycle_hil --vid 2fe3 --pid 574c --cycles 100
```

Each cycle exercises `open -> start_reads -> stop_reads -> restart -> close`, idempotent/duplicate calls, post-close rejection, and exact return of every borrowed RX buffer. Pass `--wait-reconnect` to verify physical disconnect/re-enumeration cycles.

### Latency & Throughput (`astrial_usb_latency_hil`, `astrial_usb_throughput_hil`, `astrial_usb_latency_raw_hil`)

Targets the bulk echo firmware (`2fe3:574d`, interface `0`, endpoints `0x81`/`0x01`):

```bash
./build-hil/tests/astrial_usb_latency_hil --size 64 --rounds 300 --warmup 20
./build-hil/tests/astrial_usb_throughput_hil --size 65536 --rounds 64 --warmup 4
./build-hil/tests/astrial_usb_throughput_hil --size 1048576 --rounds 16 --warmup 2

# Optional profiling comparison against raw libusb:
./build-hil/tests/astrial_usb_latency_hil --profile --size 64 --rounds 2000 --warmup 100
./build-hil/tests/astrial_usb_latency_raw_hil --size 64 --rounds 2000 --warmup 100
```

## Zephyr Reference Firmware

Standalone Zephyr applications for FRDM-MCXN947 live under [`tests/hil/firmware/zephyr/`](../tests/hil/firmware/zephyr/README.md) and are completely isolated from the host library build.

For cross-library performance benchmarking against `QSerialPort`, raw OS APIs, and raw `libusb-1.0`, see [starwey604/astrial-bench](https://github.com/starwey604/astrial-bench).
