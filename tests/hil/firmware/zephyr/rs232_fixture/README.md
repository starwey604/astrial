# RS-232 Reference Fixture (FRDM-MCXN947)

Standalone Zephyr application turning an `frdm_mcxn947/mcxn947/cpu0` board (paired with an external 3.3 V RS-232 transceiver such as MAX3237) into a controllable RS-232 peer for Astrial HIL validation.

## Dual-Channel Architecture

- **Control channel**: Host → J17 MCU-Link VCOM → `LPUART4` (`P1_8` RX / `P1_9` TX), fixed `115200 8N1`, no flow control, no log banner. Remains responsive even when the data channel is paused by XOFF or RTS gating.
- **Data channel**: Host USB-RS232 adapter → DB9 → 3.3 V RS-232 transceiver → `LPUART6` + 6 handshake GPIOs.

## Logic-Side Wiring (3.3 V Only)

> **Warning**: Connect only the 3.3 V logic side of an RS-232 transceiver to MCU pins — never apply RS-232 DB9 voltages directly to MCU GPIOs.

| Transceiver Signal | FRDM-MCXN947 Pin | MCU Direction | Host (DTE) Signal |
| --- | --- | --- | --- |
| `MCU_TXD` | `J6.4` / `P3_21` (`LPUART6 TX`) | Output | PC `RXD` |
| `MCU_RXD` | `J6.6` / `P3_20` (`LPUART6 RX`) | Input | PC `TXD` |
| `MCU_RTS` | `J6.3` / `P3_23` | Output | PC `CTS` |
| `MCU_CTS` | `J6.5` / `P3_22` | Input | PC `RTS` |
| `MCU_DSR` | `J1.6` / `P0_29` | Output | PC `DSR` |
| `MCU_DCD` | `J1.8` / `P1_23` | Output | PC `DCD` |
| `MCU_RI` | `J1.10` / `P0_30` | Output | PC `RI` |
| `MCU_DTR` | `J1.16` / `P0_31` | Input | PC `DTR` |
| `GND` | `J6.8` (`GND`) | Common | Ground reference |

The devicetree overlay configures the six handshake GPIOs as `GPIO_ACTIVE_LOW` (matching inverting RS-232 transceivers) so protocol value `1` always means **asserted** on the host side.

## Building

### Zephyr Firmware

```bash
west build -b frdm_mcxn947/mcxn947/cpu0 \
  -d build/astrial-rs232-fixture \
  "$ASTRIAL_DIR/tests/hil/firmware/zephyr/rs232_fixture"
```

### Pure-Software State-Machine Unit Tests (Host)

The protocol parser and job state machine (`src/fixture.c`) are Zephyr-independent and include a standalone CTest suite:

```bash
cmake -S tests/hil/firmware/zephyr/rs232_fixture/tests -B build-rs232-fixture-tests \
  -DCMAKE_BUILD_TYPE=Debug -DFIXTURE_SANITIZERS=ON
cmake --build build-rs232-fixture-tests
ctest --test-dir build-rs232-fixture-tests --output-on-failure
```

## Control Protocol V1

Case-sensitive ASCII lines terminated by `LF` (accepts `CRLF`), max 511 bytes per line (excluding `LF`), space-delimited:

```text
V1 <seq> <COMMAND> [arguments...]
V1 <seq> OK [fields...]
V1 <seq> ERR <reason>
V1 0 DONE job=<seq> kind=TX|RX|ECHO result=... count=... mismatches=... first_bad=...
```

- `seq`: `1..4294967295` for host commands (`0` is reserved for asynchronous `DONE` notifications and unassociated parse errors).
- `OK` on data jobs (`TX_PATTERN`, `RX_VERIFY`, `ECHO`) acknowledges job start; wait for `DONE` for completion.

| Command | Arguments | Description |
| --- | --- | --- |
| `CAPS` | — | Report protocol version and supported capabilities |
| `CONFIG` | `baud bits parity stops flow` | Reconfigure data UART (`1200..230400`, `7|8`, `N|O|E`, `1|2`, `NONE|XONXOFF|RTS_GATE`) |
| `SET_LINES` | `cts dsr dcd ri` | Set output handshake lines (`0` or `1`); allowed while a job is active |
| `GET_LINES` | — | Read last set output states and sampled host `RTS`/`DTR` |
| `TX_PATTERN` | `count seed timeout_ms` | Transmit deterministic pattern (`count`: `1..16777216`, `seed`: `0..255`) |
| `RX_VERIFY` | `count seed timeout_ms` | Verify incoming payload against the deterministic pattern |
| `ECHO` | `count timeout_ms` | Echo `count` payload bytes back to host |
| `STATUS` | — | Query active config, job progress, cumulative counters, fault flag, and last result |
| `STOP` | — | Abort active job, flush data buffers, restore config, deassert outputs |

### Pattern & Flow-Control Notes

- **Normal (`NONE` / `RTS_GATE`)**: byte `i` is `(seed + i) % (1 << bits)`.
- **`XONXOFF`**: alphabet excludes `0x11` (XON) and `0x13` (XOFF) so payload never collides with software flow control; host-sent `0x13`/`0x11` pause/resume firmware TX.
- **`RTS_GATE`**: software-gated TX based on sampled host `RTS` (not MCU hardware auto-RTS/CTS); `CTS` remains controlled independently via `SET_LINES`.
- V1 reports `break=0 mark_space=0 native_rtscts=0` in `CAPS`.
