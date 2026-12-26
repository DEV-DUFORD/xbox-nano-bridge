# Xbox Nano Bridge (`nice!nano v2.0` + optional `nice!view`)

[![Build Firmware & Release](https://github.com/DEV-DUFORD/xbox-nano-bridge/actions/workflows/build.yml/badge.svg)](https://github.com/DEV-DUFORD/xbox-nano-bridge/actions/workflows/build.yml)

Turn a **$20 `nice!nano v2.0`** (nRF52840)—and an optional **`nice!view`** display—into a compact, low-latency wireless USB-C dongle that makes Microsoft's **Xbox Nano Controller** (`045E:0B4F`) appear to any host as a **standard Wired Xbox 360 Controller (`045E:028E`, XInput)**.

<p align="center">
  <img src="docs/images/connected.jpg" alt="Xbox Nano Controller connected to Xbox Nano Bridge showing live input and battery" width="49%" />
  <img src="docs/images/scanning.jpg" alt="Xbox Nano Bridge scanning for paired controller" width="49%" />
</p>

## Why?
Unlike standard wired Xbox One / Series controllers (`045E:0B12`), Microsoft's 2026 **Xbox Nano Controller** exposes only a raw USB HID interface (`045E:0B4E`, no USB GIP) and a Bluetooth LE HID descriptor (`045E:0B4F`) with trigger/button quirks that older PCs, consoles, tablets, Linux/retro boxes, and USB adapters don't recognize.

**Xbox Nano Bridge** solves that cleanly in hardware:
- **Controller side:** Pairs wirelessly over Bluetooth LE (dedicated nRF52840 radio at `7.5–15 ms`, `latency = 0`).
- **Host side:** Presents a genuine single-interface **Wired Xbox 360 Controller (`045E:028E`)** over USB-C—plug-and-play on Windows, macOS, iPadOS/iOS, Linux (`xpad`), SteamOS, Raspberry Pi, MiSTer, and older USB adapters.
- **Latency:** Only **`~2 ms` average added bridge overhead** (`< 0.05 ms` CPU translation + `~2 ms` avg USB 250 Hz poll wait).
- **Zero-solder option:** Works straight out of the box on a bare `nice!nano v2.0` (with an ultra-slim 3D-printable case!), or solder 5 wires to add a **`nice!view`** live status/battery/input screen.

---

## Hardware Needed
- **Required:** 1× [`nice!nano v2.0`](https://nicekeyboards.com/nice-nano/) (nRF52840 with Adafruit UF2 bootloader)
- **Optional:** 1× [`nice!view`](https://nicekeyboards.com/nice-view/) (160×68 Sharp Memory LCD) + 5 short hookup wires

---

## Quick Start (No Compiling Required)

Grab the pre-built `.uf2` firmware (and `.stl` enclosure files) from the [**Releases**](https://github.com/DEV-DUFORD/xbox-nano-bridge/releases) page!

| Firmware File | `nice!view` Screen | USB Serial Debug | Best For |
|---|---|---|---|
| `xbox_nano_bridge_release.uf2` | Off | Off (pure XInput) | Bare `nice!nano v2.0` daily use (zero soldering!) |
| `xbox_nano_bridge_niceview.uf2` | **On** | Off (pure XInput) | `nice!nano v2.0` + `nice!view` daily use |
| `xbox_nano_bridge_debug.uf2` | Off | **On** (CDC ACM + shell) | Debugging BLE/USB over serial without a screen |
| `xbox_nano_bridge_niceview_debug.uf2` | **On** | **On** | Debugging with a `nice!view` attached |

### 1. Flash the `.uf2`
1. Plug the `nice!nano v2.0` into your computer via USB-C.
2. Briefly short **`RST` → `GND` twice** (within ~0.5 s) with tweezers or a jumper wire.
3. A USB drive named **`NICENANO`** will mount.
4. Drag and drop your chosen `.uf2` file onto **`NICENANO`**. It will flash and reboot automatically as `Microsoft Corporation — Controller (045E:028E)`.

### 2. Pair Your Xbox Nano Controller
1. Plug the bridge into your target machine (or computer).
2. Hold the **Pair** button on your Xbox Nano Controller until the Xbox logo flashes rapidly.
3. The bridge scans automatically on boot, pairs and bonds over BLE, and immediately starts streaming XInput!

### Pairing Multiple or Reset Controllers
- Stores up to **4 bonded controllers** (`CONFIG_BT_MAX_PAIRED=4`) and overwrites the oldest slot automatically. Whenever no controller is connected, the bridge accepts either a bonded controller or any new Xbox Nano Controller in pairing mode.
- **Switching between multiple hosts/dongles or after resetting a controller:** Hold **Pair** on the Xbox Nano Controller—the bridge detects Pairing Mode (`BT_UUID_HIDS`), clears any stale bond automatically, and pairs fresh in under a second (and runs a passive check to drop inactive-host connections cleanly).
- **Manual bond clear:** Short **`022` (`D4`) → `GND`** for **3 seconds** (or run `bridge clear` in a `debug` build).

### Onboard Blue LED Patterns (No Screen Needed)
- **Fast blink (200 ms):** Scanning / waiting for Xbox Nano Controller.
- **Double blink:** Connecting, pairing, or discovering GATT HID service.
- **Solid ON:** Connected and streaming XInput over USB.
- **Slow blink (500 ms):** Connected to controller, waiting for USB host enumeration.

---

## Optional `nice!view` Wiring (5 Wires)

*(Watch the silkscreen labels on the `nice!view` PCB: SPI MOSI is labeled **`SDA`** and SPI SCK is labeled **`SCL`**!)*

| `nice!view` PCB Label | Signal | `nice!nano v2.0` PCB Label | Pro Micro Pin | Notes |
|---|---|---|---|---|
| **`CS`** | Chip Select (active high) | **`006`** (`P0.06`) | `D1` | Top-left next to USB-C |
| **`SDA`** | SPI MOSI | **`017`** (`P0.17`) | `D2` | Left side, below `GND` |
| **`SCL`** | SPI SCK | **`020`** (`P0.20`) | `D3` | Left side, below `017` |
| **`VCC`** | 3.3 V Power | **`VCC`** | `VCC` | **Do NOT use `RAW` (5 V)!** |
| **`GND`** | Ground | **`GND`** | `GND` | Any `GND` pin |

The `nice!view` displays live BLE status, battery percentage, RSSI, USB host status, player indicator (`P1–P4`), dual analog sticks (with `L3`/`R3` click highlight), `LT`/`RT` trigger bars, and inverted badges for every button (`A B X Y LB RB BK GD ST L3 R3` + D-Pad `U D L R`).

*(Need the screen rotated 180°? Toggle `CONFIG_BRIDGE_DISPLAY_ROTATE_180` in `Kconfig` and rebuild.)*

---

## 3D-Printable Snap-Fit Enclosures (`enclosure/`)

Both cases print **100% support-free** (`0.4 mm` nozzle, `0.2 mm` layer height, 3 walls, PLA or PETG) and include ready-to-slice `.stl` files plus parametric OpenSCAD (`.scad`) and Python (`manifold3d`) sources.

### 1. Stacked `nice!nano` + `nice!view` Case (`enclosure/`)
- **Dimensions:** `42.6 × 24.6 × 17.2 mm`
- **Files:** [`enclosure/xbox_nano_bridge_bottom.stl`](enclosure/xbox_nano_bridge_bottom.stl) (prints upright) and [`enclosure/xbox_nano_bridge_top.stl`](enclosure/xbox_nano_bridge_top.stl) (prints bezel-down).
- **Features:** `8.2 mm` internal wire cavity, `1.3 mm` PCB standoffs (clears SMD components in either orientation), 4 integral top-lid PCB hold-down legs (prevents PCB pivot when unplugging USB-C), tailored `10.0 × 4.2 mm` USB-C cutout, 45° chamfered `nice!view` bezel, flush 4-tab snap fit, and rear pry notch.

<p align="center">
  <img src="enclosure/enclosure_preview.png" alt="nice!view stacked enclosure preview" width="85%" />
</p>

### 2. Ultra-Slim Screenless Dongle (`enclosure/slim/`) — *Zero Soldering*
- **Dimensions:** `41.0 × 24.6 × 10.6 mm`
- **Files:** [`enclosure/slim/xbox_nano_bridge_slim_bottom.stl`](enclosure/slim/xbox_nano_bridge_slim_bottom.stl) (prints upright) and [`enclosure/slim/xbox_nano_bridge_slim_top.stl`](enclosure/slim/xbox_nano_bridge_slim_top.stl) (prints top-face down).
- **Features:** Fits a completely unmodified `nice!nano v2.0` (`1.3 mm` standoffs + 4 integral top-lid clamping posts), tailored `10.0 × 4.2 mm` USB-C cutout, chamfered top viewport for the onboard blue status LED, and rear pry notch.

<p align="center">
  <img src="docs/images/slim.jpg" alt="Printed ultra-slim screenless Xbox Nano Bridge next to Xbox Nano Controller" width="49%" />
  <img src="enclosure/slim/slim_enclosure_preview.png" alt="Ultra-slim screenless enclosure CAD preview" width="49%" />
</p>

---

## Debugging Over USB Serial (`debug` Builds)

Connect to the USB CDC ACM serial port (`screen /dev/cu.usbmodem* 115200` on macOS, or PuTTY / `tio` on Windows/Linux) for live BLE/HID logs and interactive shell commands:
- `bridge status` — BLE state, peer address/RSSI, battery %, USB XInput state, and live sticks/triggers/buttons.
- `bridge scan` — disconnect and restart BLE scanning.
- `bridge clear` — clear all saved BLE bonds and re-pair.
- `bridge probe` — trigger an on-demand GATT read of HID Report `0x01`.
- `bridge test` — send a 250 ms synthetic Xbox 360 **A** button press to verify USB XInput on the host.
- `bridge bootloader` — reboot straight into the `NICENANO` UF2 bootloader without tapping `RST`.

---

## Building From Source

Firmware is built with **Nordic nRF Connect SDK `v3.4.2`** (lean manifest in [`west.yml`](west.yml)) and **Zephyr SDK `1.0.1`** (`arm-zephyr-eabi`). See [`.github/workflows/build.yml`](.github/workflows/build.yml) for the exact reproducible Linux build steps.

Once `sdk/` and `toolchain/zephyr-sdk-1.0.1/` are initialized:
```bash
# Build all 4 UF2 variants into artifacts/
./build.sh

# Or build specific variants
./build.sh release niceview

# Run host unit tests for the Xbox Nano HID -> XInput parser
cc -Wall -Wextra -Werror -Isrc src/nano_hid.c tests/test_nano_hid.c -o /tmp/test_nano_hid && /tmp/test_nano_hid
```

---

## License & Commercial Builds

- **Firmware, code, and build scripts:** [MIT License](LICENSE)
- **3D-printable enclosures (`enclosure/`):** [Creative Commons Attribution 4.0 International (CC BY 4.0)](enclosure/LICENSE)

Modifications, remixes, and commercial builds (including selling pre-flashed dongles or 3D-printed cases on Etsy/eBay) are welcome—just link back to this repository (`https://github.com/DEV-DUFORD/xbox-nano-bridge`) for credit!
