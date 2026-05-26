# Sony VFD Display Driver Architecture

## Overview

The VFD display is driven by a daisy-chain of **four 20-bit shift-register/latch driver ICs**.
Data is shifted serially from the MCU into the chain, then latched to the outputs.
The display is refreshed by multiplexing (scanning) across 16 GRID lines.

---

## Driver IC Structure

Each driver IC contains:

- **20-bit Shift Register**: Serial data is clocked in via `DATA IN` + `CLK`.
- **20-bit Latch**: On the rising edge of `STROBE`, the shift-register contents
  are transferred to the output latch.
- **Blanking Control (`BL`)**: Active-low. When `BL` = 0, all outputs are forced
  off (blanking). When `BL` = 1, outputs follow the latched data.
- **DATA OUT**: Serial output for cascading to the next IC.

```
        MCU
         │
    ┌────┴────┐     ┌─────────┐     ┌─────────┐     ┌─────────┐
    │  DATA   ├────→│DATA IN  │     │         │     │         │
    │  CLK    ├────→│CLK      ├──→─│DATA IN  │     │         │
    │  STROBE ├────→│STROBE   ├──→─│STROBE   ├──→─│...      │
    │  BL     ├────→│BL       ├──→─│BL       ├──→─│...      │
    └─────────┘     │DATA OUT ├──→─│DATA OUT ├──→─│...      │
                    └─────────┘     └─────────┘     └─────────┘
                      IC #1           IC #2           IC #4
```

All four ICs share `CLK`, `STROBE`, and `BL`. Only `DATA` is chained.

---

## Pin Mapping

The `vfd.csv` file defines the mapping from each IC output to the VFD tube pins.

| IC # | out1 ~ out8 | out9 ~ out12 | out13 ~ out20 |
|:----:|:-----------:|:------------:|:-------------:|
| 1 (closest to MCU) | SEG_40 ~ SEG_47 | `null` | GRID_15 ~ GRID_08 |
| 2 | SEG_32 ~ SEG_39 | `null` | GRID_07 ~ GRID_00 |
| 3 | SEG_24 ~ SEG_31 | `null` | SEG_00 ~ SEG_07 |
| 4 (farthest from MCU) | SEG_16 ~ SEG_23 | `null` | SEG_08 ~ SEG_15 |

### Signal Summary

| Signal | Count | Description |
|--------|:-----:|:------------|
| **SEG** | 48 | Segment drive lines (SEG_00 ~ SEG_47). Active-high turns the segment on. |
| **GRID** | 16 | Grid (digit) scan lines (GRID_00 ~ GRID_15). Active-high selects the digit. |
| **null** | 16 | Unused outputs (4 per IC, out9~out12). Always driven low. |

---

## Serial Data Timing

The four 20-bit shift registers form an **80-bit cascaded chain**.

### Shift Direction

Data enters at IC #1 and propagates toward IC #4 with each `CLK` edge.
After 80 clock cycles:

- The **first** 20 bits shifted in end up in **IC #4**.
- The **last** 20 bits shifted in remain in **IC #1**.

Therefore, the MCU must transmit in **farthest-first** order:

```
[ IC #4 data (20 bits) ] → [ IC #3 data (20 bits) ] → [ IC #2 data (20 bits) ] → [ IC #1 data (20 bits) ]
```

### Frame Timing

1. **Blank**: Set `BL` = 0 (turn display off during update).
2. **Shift**: Send 80 bits on `DATA` / `CLK` (MSB first or LSB first depending on IC datasheet).
3. **Latch**: Pulse `STROBE` high to transfer shift registers to output latches.
4. **Un-blank**: Set `BL` = 1 (turn display on with new data).

---

## VFD Multiplexing (Scanning)

The VFD is a **16-digit × 48-segment matrix**.
Only one `GRID` line is active at any given time, and the `SEG` lines
control which segments of that digit are illuminated.

### Refresh Cycle

To display a stable image, the firmware must continuously scan through
the 16 GRID positions:

```
Frame = 16 slots
Slot 0: GRID_00 active → SEG lines show digit-0 pattern
Slot 1: GRID_01 active → SEG lines show digit-1 pattern
...
Slot 15: GRID_15 active → SEG lines show digit-15 pattern
```

Each slot requires a new 80-bit serial transfer + latch.
Typical refresh rate: **60~120 Hz full frame**.

### Duty Cycle

With 16 GRID lines, each digit is on for **1/16 of the time** (6.25% duty).
The `BL` signal can be used for PWM dimming by modulating the blanking
interval within each slot.

---

## MCU Interface

| MCU Pin | VFD Signal | Function |
|:-------:|:----------:|:---------|
| P0.04 | DATA | Serial data output (can use SPI MOSI) |
| P0.05 | CLK | Shift clock (can use SPI SCK) |
| P0.06 | STROBE | Latch strobe (GPIO) |
| P0.07 | BL | Blank control (GPIO) |

### Implementation Options

1. **SPI + GPIO**: Use hardware SPI for `DATA`/`CLK`, bit-bang `STROBE`/`BL`.
2. **Bit-bang all lines**: Simple but higher CPU load.

The shift register does **not** have a chip-select (`CS`); `STROBE`
acts as the frame latch. This means standard SPI `CS` cannot be used
directly as `STROBE` — `STROBE` must be pulsed **after** all 80 bits
are shifted, not per-byte.

---

## Data Layout Example

A single 80-bit frame for illuminating `GRID_00` with segment pattern `0x123456`:

```
Bit 79            Bit 60            Bit 40            Bit 20            Bit 0
  │                 │                 │                 │                 │
  └─ IC #4 (20) ──┘└─ IC #3 (20) ──┘└─ IC #2 (20) ──┘└─ IC #1 (20) ──┘

IC #1: [SEG_47 ... SEG_40][0 0 0 0][GRID_15=0 ... GRID_01=0 GRID_00=1]
IC #2: [SEG_39 ... SEG_32][0 0 0 0][GRID_07=0 ... GRID_01=0 GRID_00=0]
IC #3: [SEG_31 ... SEG_24][0 0 0 0][SEG_07=0 ... SEG_01=0 SEG_00=0]
IC #4: [SEG_23 ... SEG_16][0 0 0 0][SEG_15=0 ... SEG_09=0 SEG_08=0]
```

In this example only `GRID_00` is high, so only the digit connected to
`GRID_00` will light up with the active `SEG` pattern.
