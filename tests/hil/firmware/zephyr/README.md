# Astrial Zephyr HIL Reference Firmware

Standalone Zephyr applications used as hardware-in-the-loop (HIL) peers for Astrial USB High-Speed Bulk and RS-232 tests.

These applications are **excluded from the host CMake build and CI** — they require a local Zephyr `west` workspace and Zephyr SDK. `rs232_fixture/tests` additionally provides a standalone host-side pure-software CTest suite that does not require Zephyr or hardware.

## Applications

| Directory | Default VID:PID / Interface | Purpose |
| --- | --- | --- |
| `usb_enum/` | `2fe3:574c`, IF 0, Bulk `0x01`/`0x81` | High-Speed Vendor Bulk enumeration & lifecycle target (`astrial_usb_lifecycle_hil`) |
| `usb_perf/` | `2fe3:574d`, IF 0, Bulk `0x01`/`0x81` | Block-by-block (4096 B) Bulk echo peer with optional 32 B profiling header (`astrial_usb_latency_hil`, `astrial_usb_throughput_hil`) |
| [`rs232_fixture/`](rs232_fixture/README.md) | Dual UART + 6-line GPIO | Controllable RS-232 peer fixture (V1 ASCII control protocol + data UART) |

## Prerequisites (USB Applications)

- A configured Zephyr `west` workspace (`$ZEPHYR_WORKSPACE`) and installed Zephyr SDK
- Target board: NXP `frdm_mcxn947/mcxn947/cpu0` (adapt board/overlay for other Zephyr USB HS boards)
- Two USB-C data cables on FRDM-MCXN947:
  - **J17** (MCU-Link): power, flashing, and console UART (`115200 8N1`)
  - **J11** (USB HS device port): target USB Bulk enumeration

## Building & Flashing USB Firmware

### Enumeration / Lifecycle Target (`usb_enum`)

```bash
west build -p -b frdm_mcxn947/mcxn947/cpu0 \
  -d build/astrial-usb-enum \
  "$ASTRIAL_DIR/tests/hil/firmware/zephyr/usb_enum"
west flash -d build/astrial-usb-enum
```

Verify High-Speed enumeration on Linux:

```bash
lsusb -d 2fe3:574c
lsusb -v -d 2fe3:574c 2>/dev/null | grep -E 'Negotiated speed|bInterfaceClass|bEndpointAddress|wMaxPacketSize|bmAttributes'
# Expected: High Speed (480Mbps), interface 0 Vendor Specific,
#           EP 0x01 Bulk OUT and EP 0x81 Bulk IN, wMaxPacketSize 512.
```

Then run `astrial_usb_lifecycle_hil` (see [docs/hil-testing.md](../../../../docs/hil-testing.md)).

### Bulk Echo Performance Target (`usb_perf`)

```bash
west build -p -b frdm_mcxn947/mcxn947/cpu0 \
  -d build/astrial-usb-perf \
  "$ASTRIAL_DIR/tests/hil/firmware/zephyr/usb_perf"
west flash -d build/astrial-usb-perf
```

`usb_perf` echoes each OUT block (4096 B internal chunk size) back on the Bulk IN endpoint. When the host passes `--profile`, a 32-byte diagnostic header carries device-side cycle timestamps for OUT completion and IN submission. Pass `--zlp` on the host tool when testing payloads that require a short-packet terminator (e.g., 512 B into a 4096 B buffer).

## Troubleshooting

| Symptom | Likely Cause / Action |
| --- | --- |
| `lsusb` does not show `2fe3:574c` / `2fe3:574d` | Verify J11 (not only J17) is connected and check J17 serial logs |
| Enumerates as Full-Speed instead of High-Speed | Check USB cable/hub and board `usbphy1` configuration |
| Host reports `permission denied` | Grant read/write permissions (or add a udev rule) for the device's `/dev/bus/usb/BBB/DDD` node |
| `west flash` fails with default runner | Try `west flash -r jlink` or `west flash -r pyocd`, or flash `zephyr.bin` via ISP (`blhost`) |
