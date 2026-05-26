# AGENTS.md

This file provides guidance to coding agents working in this repository.

## Project Context

Firmware for the MCU side of `nRF_SONYVFD` — a project driving a Sony Vacuum Fluorescent Display (VFD). The repository sibling `../pcb/` holds the KiCad hardware design (`sonyvfd.kicad_pro`); this `mcu/` directory is the Zephyr application that runs on the board.

The application is now a full IIDX-style chart player ("Quasar DPA"): on boot it brings up the VFD, the BMI270 IMU (with single/double-tap hardware triggers), and a Nordic UART Service (NUS) BLE peripheral, then scrolls a 16-track chart across the bar meters of the VFD.

## Build Environment

This is a **Zephyr / nRF Connect SDK (NCS)** application, not a freestanding CMake project. You cannot build it with `cmake` alone — it must be invoked through `west` with the NCS toolchain.

- **NCS version**: `v3.3.0` at `/home/matryoshka/ncs/v3.3.0`
- **Toolchain**: `/home/matryoshka/ncs/toolchains/7cbc0036f4` (contains `west`, `cmake`, `dtc`, gcc-arm-none-eabi, etc.)
- **Target board**: `nrf52dk/nrf52832` (Nordic nRF52DK with nRF52832 SoC)
- **Sysbuild**: enabled (build output goes through `_sysbuild/` and produces `build/merged.hex`)

To use `west` and friends in a shell, set the environment variables below:

```bash
export LD_LIBRARY_PATH="/home/matryoshka/ncs/toolchains/7cbc0036f4/usr/local/lib:$LD_LIBRARY_PATH"
export PATH="/home/matryoshka/ncs/toolchains/7cbc0036f4/usr/local/bin:$PATH"
export ZEPHYR_BASE="/home/matryoshka/ncs/v3.3.0/zephyr"
export ZEPHYR_SDK_INSTALL_DIR="/home/matryoshka/ncs/toolchains/7cbc0036f4/opt/zephyr-sdk"
```

- `LD_LIBRARY_PATH` — toolchain Python 3.12 needs this to find `libpython3.12.so.1.0`.
- `ZEPHYR_SDK_INSTALL_DIR` — required for pristine builds (CMake finds `Zephyr-sdkConfig.cmake`).

Put these in `~/.bashrc` or a project-local `env.sh` so you don't have to remember them.

## Common Commands

Run firmware commands from `/home/matryoshka/nRF_SONYVFD/mcu`.

All PC-side release assets live under the project-root sibling `../pc/`; copy
that directory when
deploying the bridge or BLE test clients to another host. `scripts/` is reserved
for firmware/repo helper scripts such as chart generation.

**Pristine build** (matches the existing `build/` configuration):

```bash
west build --build-dir build . --pristine --board nrf52dk/nrf52832 \
  -- -DCONFIG_DEBUG_THREAD_INFO=y -DCONF_FILE=prj.conf
```

**Incremental build** (after edits to `src/`, `prj.conf`, `CMakeLists.txt`):

```bash
west build --build-dir build
```

**Flash to connected nRF52DK** (uses J-Link by default on this board):

```bash
west flash --build-dir build
```

Flashing the nRF52DK requires `nrfutil` on `PATH`. If `west flash` reports `FATAL ERROR: required program nrfutil not found`, ensure the directory containing the `nrfutil` binary is in `PATH` before invoking `west flash`. The toolchain bin directory above does not ship `nrfutil` — it is installed separately by the user.

**Clean rebuild**: delete `build/` (it is fully gitignored) and rerun the pristine build.

**Regenerate the embedded chart** (after replacing `quasar_DAC00.bin`):

```bash
python3 scripts/bin2c.py
```

This rewrites `src/quasar_chart.{c,h}` in place — both files are auto-generated, do not hand-edit them.

**BLE VFD control GUI** (for testing the NUS display-control path from this PC):

```bash
python3 ../pc/ble_vfd_client.py
```

This is the preferred local client on Linux: it uses Tkinter plus BlueZ over
system D-Bus and does not require `bleak` or browser Web Bluetooth support.
The client can send both the newline-delimited text protocol and the binary
frame protocol documented below.

An optional browser client is available at `../pc/ble_vfd_client.html`.
Serve the project root from localhost before opening it in Chrome/Edge:

```bash
python3 -m http.server 8765 --bind 127.0.0.1 --directory ..
```

Then open `http://127.0.0.1:8765/pc/ble_vfd_client.html`. Firefox and many
Linux browser builds do not expose Web Bluetooth; use the Python client in
that case.

**PC tool dependencies** (BLE bridge + MQTT relay):

```bash
python3 -m pip install -r ../pc/requirements.txt
```

`../pc/requirements.txt` currently covers `dbus-next` for BlueZ D-Bus BLE
access and `paho-mqtt` for MQTT publisher/subscriber mode.

**Codex notification bridge** (headless Codex event -> VFD OSD):

```bash
python3 ../pc/codex_vfd_bridge.py
```

Default mode is local direct `HTTP -> BLE`: the bridge listens on
`http://127.0.0.1:8765` for `/codex` and `/codex-hook`, then connects to the
BLE device named `Quasar-DPA` through BlueZ D-Bus and sends compact binary
`NOTIFY` frames. Runtime BLE access requires `dbus-next`; the unit tests avoid
real BlueZ access and do not require a connected VFD. Do not run it on the same
port as `../pc/ble_vfd_client.html`'s local HTTP server, the older
`codex_signal_listener.py`, or the MQTT publisher service; only one listener
can own port 8765.

Preferred split MQTT deployment:

```bash
../pc/install_codex_vfd_mqtt_publisher_service.sh \
  --mqtt-url 'mqtts://USER:PASS@BROKER:8883/codex/vfd/notify'

../pc/install_codex_vfd_mqtt_subscriber_service.sh \
  --mqtt-url 'mqtts://USER:PASS@BROKER:8883/codex/vfd/notify'
```

- Publisher service: `codex-vfd-mqtt-publisher.service` receives local Codex
  HTTP events and publishes mapped notifications to MQTT. Its install script
  writes `~/.config/codex-vfd-bridge/publisher.env`, registers/restarts the
  service, disables the old `codex-vfd-bridge.service`, and updates Codex
  `notify` plus `PermissionRequest`/`Stop` hooks to call
  `../pc/codex_event_forwarder.py`.
- Subscriber service: `codex-vfd-mqtt-subscriber.service` subscribes to MQTT
  and sends received notifications to the VFD over BLE. Its install script
  writes `~/.config/codex-vfd-bridge/subscriber.env`, registers/restarts the
  service, and disables the old `codex-vfd-bridge.service`.
- MQTT payloads are JSON by default (`schema=codex-vfd-notify.v1`,
  `action=notify`, `text`, optional original Codex `event`), but the subscriber
  also accepts a plain text payload and displays it directly.

Bridge tests:

```bash
python3 -m unittest tests.test_codex_vfd_bridge
```

For firmware-affecting changes, run `west build --build-dir build` before
handing off. For bridge-only changes, run the unittest command above.

## Code Architecture

`src/` is a flat set of modules wired together by `main()`. Each module owns one hardware concern, exposes a small C API in `*.h`, and serialises hardware access through Zephyr primitives (k_timer + k_sem, system workqueue) rather than locks.

| Module | Role | Key entry points |
| --- | --- | --- |
| `main.c` | Boot orchestrator. Calls `imu_init`, `vfd_init`, runs the VFD self-test, starts the scan thread + chart player, initializes monitor/char-test/Codex notification displays, then brings up BLE and buttons. | `main()` |
| `vfd.{c,h}` | VFD shift-register driver, 9-page framebuffer + OSD overlay (page 8), semantic API (`vfd_putc`, `vfd_bar_set`, markers, dots). Runs a cooperative scan thread released by a 500 µs `k_timer` via a semaphore. | `vfd_init`, `vfd_scan_start/stop`, `vfd_page_show`, `vfd_putc`, `vfd_bar_set`, `vfd_osd_enable`, `vfd_osd_mask_set` |
| `chart_player.{c,h}` | Scrolling 16-track playback. A `k_timer` fires per 16th-note and submits a `k_work` that calls the VFD semantic API. | `chart_player_start(page)` |
| `monitor_display.{c,h}` | Firmware-rendered clock/system monitor page. BLE sends compact `MON`/`TIME`/`STAT` state; this module owns page layout, local clock carry, bar digit animation, and status text scrolling. | `monitor_display_init`, `monitor_display_control`, `monitor_display_set_time`, `monitor_display_set_stats` |
| `char_test_display.{c,h}` | Firmware-rendered character test page. key2 opens page 2 and scrolls display bytes through the dot-matrix character region for glyph inspection. | `char_test_display_init`, `char_test_display_show` |
| `codex_notify_display.{c,h}` | Firmware-rendered notification OSD. Owns `VFD_OSD_PAGE` while a notification is active, renders 16-byte text plus animated bars/markers, and clears on BLE command, tap, or key short release. | `codex_notify_display_init`, `codex_notify_display_show`, `codex_notify_display_clear` |
| `quasar_chart.{c,h}` | **Auto-generated** chart blob (1233 × 16-bit slots from `quasar_DAC00.bin`). Regenerated by `scripts/bin2c.py`. | `quasar_chart_slots[]` |
| `imu.{c,h}` | BMI270 bring-up (200 Hz accel/gyro ODR) + native single/double-tap triggers. The optional `telemetry_work` is currently commented out. | `imu_init` |
| `ble.{c,h}` | Nordic UART Service (NUS) peripheral. Advertises as `Quasar-DPA`; RX parses text/binary display-control commands, queues them to the system workqueue, and sends error-only responses. Re-advertises on disconnect. | `ble_init`, `ble_start`, `ble_send` |
| `buttons.{c,h}` | GPIO key debounce/hold state machine. key1 toggles chart/monitor pages and key2 opens the character test page; both short releases first clear an active Codex notification OSD. | `buttons_init` |

### VFD scan + multi-page framebuffer

`vfd.c` keeps `VFD_PAGE_COUNT = 9` framebuffers. Pages 0..7 are normal switchable pages; page 8 (`VFD_OSD_PAGE`) is a reserved overlay composited on top of the displayed page. Each page has two parallel representations:

- `vfd_fb[page][grid]` (`uint64_t`) — semantic bit layout (bits 0..47 = SEG indices).
- `vfd_tx_template[page][grid]` (10 bytes) — pre-shuffled into the 80-bit serial layout the four daisy-chained driver ICs expect.

Every write API (`vfd_putc`, `vfd_bar_set`, etc.) takes an explicit `page` argument — there is no global write-page state. The active (displayed) page is swapped atomically by `vfd_page_show()`; the scan thread latches the new page only at the **GRID-0 boundary** so a frame is never split between two pages. `active_page` is an `atomic_t`. Callers are responsible for serialising their own writes (the chart player already runs on the system workqueue, so it is implicitly serialised with `main`).

When `vfd_osd_enable(true)` is active, the scan thread composites the OSD page over the displayed page using a per-SEG mask:
```
out_seg = (base_seg & ~mask_seg) | (osd_seg & mask_seg)
```
`vfd_osd_mask_set(grid, claim_bits)` and `vfd_osd_mask_release()` update the per-SEG claim mask (use `VFD_OSD_MASK_DOTS`, `VFD_OSD_MASK_BAR`, etc. for region macros). The enable flag and active page are both latched at the GRID-0 boundary for tear-free toggles.

`codex_notify_display.c` is the normal owner of `VFD_OSD_PAGE` during runtime.
When a Codex notification is active it clears page 8, claims dots/bars/markers
for all grids, renders the short message, and animates bars/markers from a
timer-submitted work item. `codex_notify_display_clear()` disables OSD,
releases all masks, and clears page 8. Do not add unrelated persistent OSD
content unless it composes through this owner or establishes a clear mask
ownership contract.

### ISR / callback safety rule (read before changing any caller)

`vfd_*` mutators are **not** ISR/callback safe — they read-modify-write `vfd_fb` and `vfd_tx_template`, which the scan thread reads on every tick. Anything that wants to call them from an ISR or driver-thread callback must defer the work first:

- `chart_player.c` does this via `k_work_submit(&tick_work)` from its timer ISR (see `chart_player.c:127-133`).
- `monitor_display.c` does this via `k_work_submit(&monitor_work)` from its display timer.
- `char_test_display.c` does this via `k_work_submit(&char_test_work)` from its scroll timer.
- `codex_notify_display.c` does this via `k_work_submit(&notify_work)` from its animation timer and callback-safe clear path.
- `ble.c`'s NUS RX runs on the BT RX thread. It may parse bytes and enqueue normalized commands, but all `vfd_*` mutations must stay behind `k_work_submit(&display_work)` / the display command queue.

**Exception:** `vfd_osd_enable(bool)` is an atomic store and **is** safe from any context. It can be toggled directly from a callback. However, `vfd_osd_mask_set`, `vfd_osd_mask_release`, and `vfd_osd_mask_clear_all` are **not** callback-safe (they read-modify-write `vfd_osd_mask` and its pre-shuffled template); call those via `k_work_submit` if triggered from an ISR or driver thread. `codex_notify_display_clear()` is callback-safe because it atomically marks the notification inactive and defers the actual VFD/OSD mutations.

### BLE display-control protocol

The NUS RX characteristic accepts two protocols in the same byte stream:

- **Text commands** are ASCII and newline-delimited (`\n` or `\r\n`):
  - `SHOW <page>` — atomically display page `0..8`.
  - `CLR <page>` — clear page `0..8`.
  - `TEXT <page> <grid> <text...>` — write single-byte extended-ASCII display bytes starting at GRID `0..15`; spaces inside text are preserved and overflow past GRID 15 is ignored. Text-mode payload accepts bytes `0x20..0xFF`; binary `TEXT` can also carry symbol bytes `0x01..0x1F`.
  - `BAR <page> <grid> <mask>` — set an 11-bit bar mask; decimal and `0x` hex masks are accepted.
  - `MON ON [page]` — enable firmware-rendered monitor mode; default/current page is page 1.
  - `MON OFF` — stop monitor rendering, leaving the page contents as-is.
  - `MON SHOW` — atomically display the current monitor page.
  - `TIME HH:MM[:SS]` — set the firmware's local monitor clock.
  - `STAT <cpu> <mem> <gpu> <rx_bps> <tx_bps>` — update monitor status values. Percent fields accept `0..100` or `255` for unavailable; rate fields accept `0..4294967294` or `4294967295` for unavailable.
  - `NOTIFY <text...>` — show a 16-byte notification OSD on page 8 without changing the active page. Text is truncated at 16 display bytes.
  - `NOTIFY CLR` — clear the notification OSD, release its mask claims, and disable OSD compositing.
- **Binary frames** start with `0xA5` and use `A5 LEN OP PAYLOAD... XOR`.
  `LEN` counts `OP + PAYLOAD`; `XOR` covers `LEN`, `OP`, and payload.
  Supported opcodes are `0x01 SHOW [page]`, `0x02 CLR [page]`,
  `0x03 TEXT [page, grid, bytes...]`, and
  `0x04 BAR [page, grid, mask_lsb, mask_msb]`,
  plus monitor opcodes `0x10 MON_CTRL [flags, page]`
  (`flags bit0=enabled`, `bit1=show_now`),
  `0x11 MON_TIME [hour, minute, second]`,
  `0x12 MON_STATS [cpu, mem, gpu, rx_u32_le, tx_u32_le]`,
  `0x20 NOTIFY [bytes...]`, and
  `0x21 NOTIFY_CLEAR []`.
- Responses are error-only. Success is silent; failures return
  `ERR <code> <reason>\n` over NUS TX when a central is connected.

`CONFIG_BT_MAX_CONN=1`, so a connected phone stops another central from
discovering/connecting until it disconnects. Page 0 is still owned by the
chart player; BLE writes to page 0 are allowed but may be overwritten by the
next chart tick. Monitor mode defaults to page 1, the key2 character test
uses page 2, and page 8 is `VFD_OSD_PAGE`. A displayed Codex notification can
be cleared by `NOTIFY CLR`, binary `0x21`, single tap, double tap, key1 short
release, or key2 short release. If no notification is active, key1/key2 keep
their normal page behavior and taps keep their printk diagnostics.

### Codex notification bridge

`../pc/codex_vfd_bridge.py` is the PC-side bridge for the Codex local event
hooks. In HTTP-source mode it accepts the same JSON POSTs as
`codex_signal_listener.py`:

- `/codex` — Codex `notify` payloads.
- `/codex-hook` — hook payloads forwarded by `../pc/codex_event_forwarder.py`.

Default event mapping:

- `agent-turn-complete` / `stop` -> `CODEX DONE`
- `permission` / `PermissionRequest` -> `APPROVAL NEEDED`
- event types containing `input` or `prompt` -> `INPUT NEEDED`
- other events are ignored unless `--show-all-events` is passed.

It supports three useful topologies:

- Local direct bridge: default `HTTP -> BLE`, started by
  `python3 ../pc/codex_vfd_bridge.py`.
- Publisher: `HTTP -> MQTT`, started with `--event-sink mqtt --no-monitor`
  or by `codex-vfd-mqtt-publisher.service`.
- Subscriber: `MQTT -> BLE`, started with
  `--event-source mqtt --event-sink ble` or by
  `codex-vfd-mqtt-subscriber.service`.

MQTT configuration can be passed as `--mqtt-url` or through
`CODEX_VFD_MQTT_URL`; authenticated TLS URLs such as
`mqtts://USER:PASS@BROKER:8883/codex/vfd/notify` are supported through
`paho-mqtt`. The bridge refuses `MQTT -> MQTT` mode because it would only relay
the same message class without touching Codex or the VFD.

The bridge keeps BLE connection/retry work off the HTTP request thread and the
MQTT callback thread. If the device is disconnected when an event arrives, the
request still returns quickly; the latest queued notification is sent after
reconnect. It uses the NUS UUIDs, binary frame format, and 20-byte write
chunking used by `../pc/ble_vfd_client.py`.

### Devicetree + Kconfig layout

- `prj.conf` (project) enables the subsystems the app uses (SPI, sensor + `BMI270` + global-thread triggers, FLASH/SPI_NOR, GPIO, LOG + RTT console, BLE peripheral + NUS, heap pool size).
- `boards/nrf52dk_nrf52832.overlay` is the **authoritative** pinmap: SPI0 = VFD, SPI1 = SPI-NOR flash (`gd25d10ct`), SPI2 = BMI270 IMU (INT1 P0.19, INT2 P0.20). It also disables I2C0/I2C1 so SPI0/SPI1 can claim those instances and disables NFC so P0.09/P0.10 are usable as GPIO.
- `boards/nrf52dk_nrf52832.conf` is auto-merged on top of `prj.conf` by Zephyr's board-Kconfig mechanism — it enables peripherals (UART, I2S, PWM, ADC, GPIO, etc.) and sets `CONFIG_NFCT_PINS_AS_GPIOS=y`. Two of its lines are historical/inconsistent and should be ignored when reading: `CONFIG_BMI160=y` (we actually use BMI270 — enabled in `prj.conf`) and the SPI block (already enabled in `prj.conf`). Treat `prj.conf` as the source of truth for sensor/SPI; only add board-specific Kconfig here.

### Documentation trail

The `docs/` folder carries the load-bearing notes for the parts that are easy to break:

- `docs/vfd-driver.md` — IC chain, 80-bit bit layout, pin map.
- `docs/vfd-implementation.md` — framebuffer + scan-thread implementation, optimisations.
- `docs/bmi270-spi-driver-bug.md` — the local NCS patch (see "SPI driver bug" below).
- `docs/bmi270-tap-driver-extension.md` — how the legacy-config tap detector was wired into the Zephyr BMI270 driver. Read this **before** changing anything in the BMI270 driver under NCS.

`BMI270_SensorAPI/` is the upstream Bosch sensor API checked in for reference only — it is **not** compiled into the image and not listed in `CMakeLists.txt`. Use it to look up firmware-blob layouts, register meanings, and feature-page offsets when extending the Zephyr driver.

## Architecture Notes

- The `domains.yaml` produced by sysbuild lists a single image `mcu`; if a bootloader (e.g. MCUboot) or network core image is added later, sysbuild will manage it and produce additional sub-images under `build/<image>/`.
- The build is already configured with `CONFIG_DEBUG_THREAD_INFO=y` (preserved across pristine rebuilds via the command above) — keep this flag when changing the build invocation unless intentionally dropping debug visibility.

## BMI270 Driver Notes

### Devicetree compatible trap

The Zephyr BMI270 driver selects a firmware feature config based on the **first** entry in `compatible`. Three configs ship with NCS v3.3.0:

| Compatible (first) | Feature config | `anymo_1/2` | `tap_1/2` (after local patch) |
|---|---|---|---|
| `bosch,bmi270` | `max_fifo` | **NULL** | NULL |
| `bosch,bmi270_base` | `base` | page 1, 0x3C / 0x3E | NULL |
| `bosch,bmi270_legacy` | `legacy` | page 1, 0x06 / 0x0A | page 5/6, 0x30 |

With `max_fifo`, the driver silently dereferences NULL when configuring any-motion. On Cortex-M address 0 is readable (vector table), so it does **not** Hard Fault — it just writes garbage to a random register. The interrupt mapping (`INT1_MAP_FEAT`) still succeeds because it is a normal register, giving the illusion that everything is fine.

**This project uses `bosch,bmi270_legacy`** because it is the only firmware blob that includes the tap detector (see `docs/bmi270-tap-driver-extension.md`). Keep the dual compatible so Zephyr still resolves the upstream binding:

```dts
compatible = "bosch,bmi270_legacy", "bosch,bmi270";
```

If you switch back to `base` (for any-motion-only builds), update the rest of the trigger code to match — the feature pages and status masks differ.

### Tap detector requires 200 Hz accel ODR

`imu_init()` sets `SENSOR_ATTR_SAMPLING_FREQUENCY = 200` on both accel and gyro **before** registering the tap triggers. Drop below 200 Hz and the firmware blob silently stops detecting taps even though `sensor_trigger_set` still returns success. The full tap-detector wiring (feature pages, status masks, dispatch) is documented in `docs/bmi270-tap-driver-extension.md` — that doc is the source of truth for any extension (triple tap, step counter, wrist gesture).

### Any-motion: set threshold and duration before registering the trigger

(Kept for the day someone wires any-motion back up alongside tap.) The driver's default `data->anymo_1/2 = 0` mean `duration = 0`, `axis = none`, `threshold = 0` — a threshold of 0 with no axis selected never triggers. Always call `sensor_attr_set` **before** `sensor_trigger_set`:

```c
struct sensor_value th  = { .val1 = 0, .val2 = 200000 }; /* 0.2 g */
sensor_attr_set(bmi, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SLOPE_TH, &th);

struct sensor_value dur = { .val1 = 20, .val2 = 0 };      /* 20 ms */
sensor_attr_set(bmi, SENSOR_CHAN_ACCEL_XYZ, SENSOR_ATTR_SLOPE_DUR, &dur);

sensor_trigger_set(bmi, &motion_trig, handler);
```

### Debug checklist if motion/tap still does not fire

1. **Enable driver debug logging** (`prj.conf` already has this on):
   ```
   CONFIG_SENSOR_LOG_LEVEL_DBG=y
   ```
   Watch for `feature reg[0x..]@<page> = 0x????` lines in RTT output.

2. **Verify the interrupt pin electrically**:
   - INT1 is P0.19, active-low push-pull (driver sets `INT1_IO_CTRL = 0x08`).
   - Probe with a scope / logic analyzer while tapping the board. You should see a ~ms-long low pulse.

3. **Add an early printk in the handler** to distinguish "interrupt never fires" from "interrupt fires but is misclassified":
   ```c
   static void imu_tap_handler(const struct device *dev,
                               const struct sensor_trigger *trig)
   {
       printk("[IMU] tap irq fired\n");
   }
   ```

4. **Check `sensor_trigger_set` return value**:
   - `-ENOTSUP` → `irq-gpios` not wired in devicetree or `CONFIG_BMI270_TRIGGER_*` disabled.

### SPI driver bug (NCS v3.3.0)

`bmi270_spi.c:44` has `rx_buf[0].len = 2` which should be `1`. Without the fix the chip-ID reads as `0x00` and init fails. Patch already applied locally; see `docs/bmi270-spi-driver-bug.md`.

## Git Conventions

Follow Conventional Commits (`feat:`, `fix:`, `chore:`, etc.) with scopes when useful (`feat(vfd): ...`, `fix(spi): ...`, `feat(imu): ...`, `feat(ble): ...`). The current branch is `master`. Existing commits already follow this style (`feat(imu): add BMI270 any-motion tap detection`, `added ble support`, etc.) — match the tone of the recent history rather than the original `Initial commit`.
