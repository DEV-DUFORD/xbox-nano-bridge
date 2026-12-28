# Xbox Nano Bridge (`nice!nano v2.0` + optional `nice!view`)

[![Build Firmware & Release](https://github.com/DEV-DUFORD/xbox-nano-bridge/actions/workflows/build.yml/badge.svg)](https://github.com/DEV-DUFORD/xbox-nano-bridge/actions/workflows/build.yml)

Turn a **$20 `nice!nano v2.0`** (nRF52840)—and an optional **`nice!view`** display—into a compact, low-latency **1-to-4 player wireless USB-C XInput dongle** built primarily to bring Microsoft's **Xbox Nano Controller** (`045E:0B4F`) to legacy hardware—while also supporting **Xbox Series X|S**, **Xbox One S BLE**, **Xbox Elite Series 2 BLE**, and **Xbox Adaptive BLE** controllers simultaneously as native **Wired Xbox 360 Controllers (`045E:028E`, XInput)**.

<p align="center">
  <img src="docs/images/multiport.jpg" alt="Xbox Nano Bridge running 4-player mode with Xbox One S, Xbox Nano, and Xbox Series X|S connected simultaneously" width="66%" />
</p>
<p align="center">
  <img src="docs/images/connected.jpg" alt="Xbox Nano Controller connected to Xbox Nano Bridge showing live input and battery" width="49%" />
  <img src="docs/images/scanning.jpg" alt="Xbox Nano Bridge scanning for paired controller" width="49%" />
</p>

## Why?
Unlike standard wired Xbox One / Series controllers (`045E:0B12`), Microsoft's 2026 **Xbox Nano Controller** exposes only a raw USB HID interface (`045E:0B4E`, no USB GIP) and a Bluetooth LE HID descriptor (`045E:0B4F`) with trigger/button quirks that older PCs, consoles, tablets, Linux/retro boxes, and USB adapters don't recognize.

**Xbox Nano Bridge** solves that cleanly in hardware—and scales up to **4 simultaneous Xbox BLE controllers on a single dongle**:
- **Supported BLE Controllers (`VID 0x045E`):**
  - **Xbox Nano Controller (2026)** (`0x0B4F`) — *verified on hardware*
  - **Xbox Series X|S Wireless** (`0x0B13`) — *verified on hardware, with rumble*
  - **Xbox One S Wireless (BLE 3.x–5.x)** (`0x0B20` / `0x02FD` / `0x02E0`) — *verified on hardware, with rumble*
  - **Xbox Elite Wireless Series 2 (BLE)** (`0x0B22` / `0x0B05`) — *with rumble*
  - **Xbox Adaptive Controller (BLE)** (`0x0B21` / `0x0B0C`) — *with rumble*
- **Up to 4 Simultaneous Controllers, Zero Ghost Ports:** Dynamically exposes **only** the USB XInput interfaces for currently connected controllers (`0` controllers = USB detached / zero ghost controllers; `1` controller = pure single-interface Wired Xbox 360 `045E:028E`; `2–4` controllers = composite `045E:028E` with `2–4 × FF/5D/01` interfaces).
- **Universal Host Compatibility:** Works plug-and-play (including multi-controller!) on **Windows, macOS, iPadOS/iOS, Linux (`xpad`), SteamOS, Raspberry Pi, MiSTer**, and legacy USB adapters.
- **Controller Side:** Dedicated nRF52840 Bluetooth LE radio (`7.5–15 ms`, `latency = 0`) with up to 8 saved controller bonds and XInput rumble forwarding (`Report 0x03`).
- **Latency:** Only **`~2 ms` average added bridge overhead** (`< 0.05 ms` CPU translation + `~2 ms` avg USB 250 Hz poll wait).
- **Zero-Solder Option:** Works straight out of the box on a bare `nice!nano v2.0` (with an ultra-slim 3D-printable case!), or solder 5 wires to add a **`nice!view`** live status/battery/input & 4-port screen.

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
4. Drag and drop your chosen `.uf2` file onto **`NICENANO`**. It will flash and reboot automatically. Release firmware appears as `Microsoft Corporation — Controller (045E:028E)` **only after a controller connects**.

### 2. Pair Your Controller(s)
1. Plug the bridge into your target machine (or computer). While 0 controllers are connected, release builds keep USB detached (`USB:IDLE`) so no ghost controller is reported to the host.
2. Hold the **Pair** button on your Xbox Nano (or Series X|S / One S / Elite 2 / Adaptive) controller until the Xbox logo flashes rapidly.
3. The bridge scans automatically on boot, pairs and bonds over BLE, and immediately enumerates as a Wired Xbox 360 Controller (`045E:028E`)!
4. To add a **2nd, 3rd, or 4th controller**, simply power it on (or hold **Pair** for a new controller). The bridge keeps scanning in the background whenever fewer than 4 ports are occupied and automatically scales USB to match the exact number of connected controllers (`USB:2P`, `USB:3P`, `USB:4P`).

### Multi-Controller Mode (Up to 4 Players) & Live Port Swapping
- **Single-controller view (`1P`):** When 1 controller is connected, the dongle presents an authentic single-interface Wired Xbox 360 Controller (`045E:028E`, `FF/FF/FF`), and the `nice!view` displays the full live stick, trigger, and button visualizer.
- **Multi-controller view (`2P–4P`):** When 2 to 4 controllers are connected simultaneously, the dongle automatically switches to a multi-interface `045E:028E` composite device (one `FF/5D/01` interface per active controller, with no shared `iSerialNumber` so Apple `GameController.framework` on macOS & iPadOS registers each gamepad independently alongside Windows, Linux, SteamOS, Raspberry Pi, and MiSTer). The `nice!view` switches to the **4-Port Overview** showing each port's badge, D-pad swap arrow (`↑ → ↓ ←`), controller model (`NANO`, `XBSX`, `XB1S`, `ELIT`, `ADPT`), battery %, RSSI, and live input indicator.
- **Live Port Swapping (Zero USB Drop):** Hold **`Back + LB + RB + D-Pad`** on any connected controller to move or swap it to any port in place without disconnecting USB:
  - **`Back + LB + RB + D-Pad Up (↑)`** → **Port 1 (`P1`)**
  - **`Back + LB + RB + D-Pad Right (→)`** → **Port 2 (`P2`)**
  - **`Back + LB + RB + D-Pad Down (↓)`** → **Port 3 (`P3`)**
  - **`Back + LB + RB + D-Pad Left (←)`** → **Port 4 (`P4`)**
  *(The combo inputs are suppressed from reaching the host, and a brief toast banner confirms the swap on the `nice!view`.)*
- **Consistent Host Player Order:** Whenever the host sends XInput Player LED assignments (`0x02–0x09`), the bridge automatically aligns `P1–P4` to the host's Player 1–4 interfaces, and staggers initial HID reports so first-arrival hosts preserve ascending port order.
- **No Ghost Controllers:** When a controller turns off, its USB interface is cleanly removed after a 2-second debounce (so brief reconnects don't flicker USB).

### Pairing Multiple or Reset Controllers
- Stores up to **8 bonded controllers** (`CONFIG_BT_MAX_PAIRED=8`) and overwrites the oldest slot automatically. Whenever fewer than 4 controllers are connected, the bridge accepts bonded controllers or any new Xbox BLE controller in pairing mode.
- **Reconnecting:** Power on the controller normally. The bridge tries its saved key immediately, even if the controller advertises the HID service. A timeout or a failed HID read doesn't erase the bond.
- **Known limitation:** A Series controller can still miss a reconnect, especially with other players active. If it keeps blinking, power it off and try again before re-pairing. See the [reconnection experiments and results](docs/ble-reconnection.md).
- **Switching hosts:** If a controller requests high latency, keeps advertising for a connection and sends no input after HID setup, the bridge retries once without deleting its bond. If that happens again, it waits for **Pair** or a 15-second gap in that controller's advertisements. A quiet controller alone won't trigger a retry, and other players have independent retry limits.
- **If the controller is still blinking or was reset:** Hold **Pair** until the logo flashes rapidly. A HID service advertisement can override the pause once per advertising burst. If the controller reports a missing key, the bridge forgets only that bond and scans for a new pairing.
- **Manual bond clear:** Short **`022` (`D4`) → `GND`** for **3 seconds** (or run `bridge clear` in a `debug` build).

### Onboard Blue LED Patterns (No Screen Needed)
- **Fast blink (200 ms):** Scanning / waiting for Xbox Nano Controller.
- **Double blink:** Connecting, pairing, discovering GATT HID service, or checking the connection for input.
- **Solid ON:** Controller connected and USB ready. A healthy idle controller may not send its first report until you move a stick or press a button.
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

The `nice!view` automatically identifies the connected controller (`NANO>360`, `XBSX>360`, `XB1S>360`, `ELIT>360`, `ADPT>360`) and displays live BLE status, battery percentage, RSSI, USB host status, player indicator (`P1–P4`), dual analog sticks (with `L3`/`R3` click highlight), `LT`/`RT` trigger bars, and inverted badges for every button (`A B X Y LB RB BK GD ST L3 R3` + D-Pad `U D L R`).

*(Need the screen rotated 180°? Toggle `CONFIG_BRIDGE_DISPLAY_ROTATE_180` in `Kconfig` and rebuild.)*

---

## 3D-Printable Snap-Fit Enclosures (`enclosure/`)

Both cases print **100% support-free** (`0.4 mm` nozzle, `0.2 mm` layer height, 3 walls, PLA or PETG) and include ready-to-slice `.stl` files plus parametric OpenSCAD (`.scad`) and Python (`manifold3d`) sources.

### 1. Stacked `nice!nano` + `nice!view` Case (`enclosure/`)
- **Dimensions:** `42.6 × 24.6 × 17.2 mm`
- **Files:** [`enclosure/xbox_nano_bridge_bottom.stl`](enclosure/xbox_nano_bridge_bottom.stl) (prints upright) and [`enclosure/xbox_nano_bridge_top.stl`](enclosure/xbox_nano_bridge_top.stl) (prints bezel-down).
- **Features:** `8.2 mm` internal wire cavity, `1.3 mm` PCB standoffs (fits `nice!nano` mounted component-side down), 4 integral top-lid PCB hold-down legs (prevents PCB pivot when unplugging USB-C), tailored `10.0 × 4.2 mm` USB-C cutout, 45° chamfered `nice!view` bezel, flush 4-tab snap fit, and rear pry notch.

<p align="center">
  <img src="enclosure/enclosure_preview.png" alt="nice!view stacked enclosure preview" width="85%" />
</p>

### 2. Ultra-Slim Screenless Dongle (`enclosure/slim/`) — *Zero Soldering*
- **Dimensions:** `41.0 × 24.6 × 10.6 mm`
- **Files:** [`enclosure/slim/xbox_nano_bridge_slim_bottom.stl`](enclosure/slim/xbox_nano_bridge_slim_bottom.stl) (prints upright, includes the chamfered LED viewport aligned over the face-down `nice!nano` blue LED) and [`enclosure/slim/xbox_nano_bridge_slim_top.stl`](enclosure/slim/xbox_nano_bridge_slim_top.stl) (prints flat, smooth snap-on cover with 4 PCB hold-down posts).
- **Features:** Fits a completely unmodified `nice!nano v2.0` mounted component-side down (`1.3 mm` standoffs + 4 integral hold-down posts), tailored `10.0 × 4.2 mm` USB-C cutout, precision-aligned chamfered blue status-LED viewport, and rear pry notch.

<p align="center">
  <img src="docs/images/slim.jpg" alt="Printed ultra-slim screenless Xbox Nano Bridge next to Xbox Nano Controller" width="49%" />
  <img src="enclosure/slim/slim_enclosure_preview.png" alt="Ultra-slim screenless enclosure CAD preview" width="49%" />
</p>

---

## Debugging Over USB Serial (`debug` Builds)

Connect to the USB CDC ACM serial port (`screen /dev/cu.usbmodem* 115200` on macOS, or PuTTY / `tio` on Windows/Linux) for live BLE/HID logs and interactive shell commands:
- `bridge status` — active USB XInput interface count, BLE state, and per-port details (`P1–P4`: model, peer address, RSSI, battery %, host LED, packet count, and live buttons).
- `bridge scan` — disconnect all controllers and restart BLE scanning.
- `bridge clear` — clear all saved BLE bonds and re-pair.
- `bridge swap <1..4> <1..4>` — swap or move controllers between ports live.
- `bridge mode [0..4|auto]` — inspect or force the number of exposed `045E:028E` USB XInput interfaces (`auto` matches connected controllers).
- `bridge probe [1..4]` — log a direct GATT read of HID Report `0x01` on the chosen port.
- `bridge test [1..4]` — send a 250 ms synthetic Xbox 360 **A** button press on the chosen port to verify USB XInput on the host.
- `bridge bootloader` — reboot straight into the `NICENANO` UF2 bootloader without tapping `RST`.

### BLE controller profiles

`./build.sh` uses Zephyr's software Link Layer with direct reconnects for all four variants. The SDK marks this Link Layer experimental. The bridge requests 7.5–15 ms intervals with zero peripheral latency; the 1.5 ms preferred radio spacing is **not** the gameplay interval.

To compare Nordic's SoftDevice Controller (SDC) without replacing the default artifacts:

```bash
BRIDGE_CONTROLLER=sdc ./build.sh niceview_debug      # artifacts/sdc/ (direct)
BRIDGE_CONTROLLER=sdc_fal ./build.sh niceview_debug  # artifacts/sdc_fal/ (experimental)
```

`sdc_fal` enables `CONFIG_BRIDGE_BONDED_AUTO_CONNECT`. The Filter Accept List arms the radio for disconnected saved controllers without reserving a player slot. Ordinary scanning handles new controllers and host-switch retries. Look for `Auto-connect armed` and `bonded auto-connect` in the debug log. The optional SDC-only `CONFIG_BRIDGE_MULTILINK_TIMING_TEST=y` in `conf/debug.conf` changes direct initiation to a 2.5 ms window every 7.5 ms when links are active.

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

# Run host unit tests for inactive-host detection and bonded retry limits
cc -Wall -Wextra -Werror -Isrc tests/test_reconnect.c -o /tmp/test_reconnect && /tmp/test_reconnect
```

---

## License & Commercial Builds

- **Firmware, code, and build scripts:** [MIT License](LICENSE)
- **3D-printable enclosures (`enclosure/`):** [Creative Commons Attribution 4.0 International (CC BY 4.0)](enclosure/LICENSE)

Modifications, remixes, and commercial builds (including selling pre-flashed dongles or 3D-printed cases on Etsy/eBay) are welcome—just link back to this repository (`https://github.com/DEV-DUFORD/xbox-nano-bridge`) for credit!
