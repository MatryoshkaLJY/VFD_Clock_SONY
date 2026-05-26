# VFD Firmware Implementation

Companion to [`vfd-driver.md`](./vfd-driver.md). Where the driver doc describes the
hardware (IC chain, 80-bit bit-stream, pin map), this doc covers the **Zephyr
firmware** that drives it: frame buffer, scan loop, semantic API, and the
optimizations applied to keep the hot path cheap.

Source files: `src/vfd.h`, `src/vfd.c`.

---

## 1. Architectural Overview

```
                      ┌──────────────────────────┐
                      │  application threads     │
                      │  (main.c, anything else) │
                      └────┬───────────────┬─────┘
                           │ public API    │ writes
                           ▼               ▼
   ┌──────────────────────────────────────────────┐
   │  vfd_fb[grid]            (semantic source)   │
   │  vfd_tx_template[grid]   (pre-shuffled SEG   │
   │                           bits in 80-bit     │
   │                           stream order)      │
   └──────────────────────────────────────────────┘
                           ▲
                           │ reads on every tick
                           │
   ┌────────────┐   gives  │            ┌─────────────────┐
   │ k_timer    ├──sem────►│ scan thread├─SPI write + STR─┤  VFD chain
   │ (500 µs)   │          │ COOP(1)    │                 │
   └────────────┘          └────────────┘                 └─────────────┘
```

Two-layer state:

- **`vfd_fb[VFD_GRID_COUNT]` (`uint64_t`)** — the **semantic** frame buffer.
  Bit `s` of `vfd_fb[g]` ↔ SEG `s` of GRID `g` (only bits 0..47 are used).
  This is what the public APIs read and write in terms of.

- **`vfd_tx_template[VFD_GRID_COUNT][10]` (`uint8_t`)** — the **physical**
  pre-shuffled SEG bytes for each GRID, in the order they travel down the
  80-bit bit-stream. Only the SEG positions are filled here; the GRID bit is
  overlaid at send time by `build_frame()`. This array is maintained
  incrementally by every API that writes `vfd_fb[]`, so the hot scan path
  never has to do the 48-bit-to-80-bit shuffle.

- **`vfd_tx_buf[10]` (`uint8_t`)** — the buffer actually handed to
  `spi_write()`. Written once per scan tick by `build_frame()`.

---

## 2. Semantic SEG Layout (Inside One GRID)

Each GRID exposes three independent regions packed into the 48 SEG bits:

| Bit range  | Region | Meaning |
|------------|--------|---------|
| SEG  0..10 | Bar meter | 11-segment VU bar, **SEG 0 = topmost, SEG 10 = bottommost** |
| SEG 11     | Bottom marker | Single indicator under the bar |
| SEG 12     | Side marker   | Single indicator next to the bar |
| SEG 13..47 | 5×7 dot matrix | Row-major: `seg = 13 + row*5 + col` (col ∈ [0..4], row ∈ [0..6]) |

The public API (Section 5) is layered on this convention so application code
never computes SEG indices by hand.

---

## 3. Bit-Stream Mapping (How `vfd_fb` Becomes 10 Bytes)

The 48 SEG bits and 16 GRID bits are scattered across an 80-bit stream by
two lookup tables defined at the top of `vfd.c`:

```c
static const uint8_t seg_bit_pos[VFD_VFD_SEG_COUNT] = { /* 48 entries */ };
static const uint8_t grid_bit_pos[VFD_GRID_COUNT]    = { /* 16 entries */ };
```

Each entry gives the **bit index in the 80-bit serial stream**. The actual
byte / bit within `vfd_tx_buf[10]` is:

```c
byte = pos >> 3;
bit  = 1u << (pos & 0x07);
```

The bit-stream layout itself (which IC owns which 20 bits, where the `null`
nibbles go) is described in `vfd-driver.md`. The two LUTs encode that map
once, so the rest of the firmware doesn't have to think about it.

---

## 4. Scan Loop

The display is multiplexed: at any instant **exactly one GRID** is active,
and its 48 SEG bits drive that digit. The scan loop cycles through all
GRIDs at `VFD_SCAN_PERIOD_USEC` per slot (500 µs by default → ~133 Hz full
frame for 15 GRIDs).

### 4.1 Static initialisation

The scan thread is declared with `K_THREAD_DEFINE`, so it starts at
**system init time, before `main()` runs**. That means the semaphore and
timer it depends on must already be valid at boot — runtime `k_sem_init` /
`k_timer_init` would race with the parked thread and leave it stuck on an
orphaned wait queue. We use Zephyr's link-time initialisers instead:

```c
static void timer_handler(struct k_timer *timer);   /* fwd decl */
K_TIMER_DEFINE(scan_timer, timer_handler, NULL);
K_SEM_DEFINE(scan_sem, 0, 1);

K_THREAD_DEFINE(vfd_scan_thread, 1024,
                scan_thread_fn, NULL, NULL, NULL,
                K_PRIO_COOP(1), 0, 0);
```

### 4.2 Scan thread body

```c
static void scan_thread_fn(void *p1, void *p2, void *p3)
{
    while (1) {
        k_sem_take(&scan_sem, K_FOREVER);
        if (!scan_enabled) continue;

        uint8_t grid = scan_grid_idx;
        build_frame(grid);          /* ~10 byte memcpy + 1 bit set */
        send_frame();               /* SPI write + STROBE pulse    */
        scan_grid_idx = (grid + 1) % VFD_GRID_COUNT;
    }
}

static void timer_handler(struct k_timer *t)
{
    k_sem_give(&scan_sem);
}
```

Timer → ISR → sem give → COOP thread wakes → builds and sends the frame
→ blocks again. The whole loop is interrupt-driven; the application
thread is never preempted by scan logic outside of the brief SPI write.

### 4.3 `build_frame()` — the hot path

```c
static void build_frame(uint8_t grid_idx)
{
    memcpy(vfd_tx_buf, vfd_tx_template[grid_idx], sizeof(vfd_tx_buf));

    uint8_t pos = grid_bit_pos[grid_idx];
    vfd_tx_buf[pos >> 3] |= (uint8_t)(1u << (pos & 0x07));
}
```

A 10-byte copy plus one bit set. The SEG bits are already pre-shuffled in
the template; only the GRID bit is overlaid here. No per-SEG iteration on
the timer.

---

## 5. Public API

All semantic writes are funnelled through `vfd.h`. Bounds-failed parameters
are silent no-ops (matches the existing `vfd_set_seg` pattern).

| Function | Action | Hot cost |
|----------|--------|----------|
| `vfd_init()` | Bring up SPI0 + GPIOs, blank the panel | once |
| `vfd_scan_start()` / `vfd_scan_stop()` | Arm/disarm the scan timer | const |
| `vfd_clear()` | Zero `vfd_fb`, `vfd_tx_template`, `vfd_tx_buf`; sync blank frame | const |
| `vfd_set_seg(grid, seg, on)` | Toggle one SEG; updates `vfd_fb` **and** the one affected byte of `vfd_tx_template[grid]` | const |
| `vfd_bar_set(grid, mask)` | Replace bits 0..10 of `vfd_fb[grid]`, then `rebuild_template(grid)` | O(lit) |
| `vfd_marker_bottom_set / vfd_marker_side_set` | Thin wrappers around `vfd_set_seg(grid, 11/12, on)` | const |
| `vfd_dot_set(grid, col, row, on)` | Single-dot wrapper around `vfd_set_seg` | const |
| `vfd_dot_clear(grid)` | Zero bits 13..47 of `vfd_fb[grid]` + rebuild | O(lit) |
| `vfd_dot_set_pattern(grid, pat[7])` | Pack 7 rows into bits 13..47 + rebuild | O(lit) |
| `vfd_putc(grid, c)` | Load 5-byte packed font + shift to bits 13..47 + rebuild | O(lit) |

"`O(lit)`" means `rebuild_template`'s cost grows with the number of currently
lit SEGs on that GRID — see Section 6.

---

## 6. Performance Optimisations

Three layered optimisations applied in this order:

### 6.1 Cached pre-shuffled template

`vfd_tx_template[grid][10]` holds the result of the 48-bit-to-80-bit
mapping for each GRID. Maintained incrementally so the scan tick is just
a `memcpy(10)` + one bit set. Cost of the shuffle moves out of the
~2 kHz hot path and into the (much rarer) public-API calls.

### 6.2 `rebuild_template` uses `__builtin_ctzll`

Bulk writes (`vfd_clear`, `vfd_bar_set`, `vfd_dot_*`, `vfd_putc`) rebuild
the affected GRID's template once. The rebuild iterates **only over set
bits**:

```c
static void rebuild_template(uint8_t grid)
{
    uint8_t *tx = vfd_tx_template[grid];
    memset(tx, 0, 10);

    uint64_t m = vfd_fb[grid];
    while (m) {
        uint8_t seg = (uint8_t)__builtin_ctzll(m);
        uint8_t pos = seg_bit_pos[seg];
        tx[pos >> 3] |= (uint8_t)(1u << (pos & 0x07));
        m &= m - 1;                  /* clear lowest set bit */
    }
}
```

`__builtin_ctzll` compiles to `RBIT` + `CLZ` on Cortex-M4 — two single-cycle
instructions. For a typical character (~10 lit dots) this is ~10 iterations
regardless of glyph complexity. `vfd_set_seg` skips this entirely because
it knows the exact byte/bit being toggled.

### 6.3 Pre-packed 5-byte font

The 5×7 ASCII font is stored as 5 bytes per glyph in little-endian bit
order, with `bit (r*5 + c)` = dot at row r, column c:

```c
static const uint8_t font5x7_packed[95][5];     /* 475 B total */
```

The packing aligns directly with the dot region of `vfd_fb[grid]`
(bits 13..47), so `vfd_putc` is:

```c
const uint8_t *p = font5x7_packed[c - 0x20];
uint64_t dots = (uint64_t)p[0]
              | ((uint64_t)p[1] <<  8)
              | ((uint64_t)p[2] << 16)
              | ((uint64_t)p[3] << 24)
              | ((uint64_t)p[4] << 32);
vfd_fb[grid] = (vfd_fb[grid] & ~(0x7FFFFFFFFULL << 13)) | (dots << 13);
rebuild_template(grid);
```

No row-by-row loop, no intermediate buffer. The 5-byte form was generated
from the original `font5x7[][7]` by a Python helper (see commit history)
to guarantee equivalence with the human-readable source.

### 6.4 Cost summary

For an average glyph (~10 lit dots) on a fully populated bar + markers display:

| Path | Old | After all three opts |
|------|-----|----------------------|
| Scan tick (`build_frame` only) | 48× test/maybe-set + setup | `memcpy(10)` + 1 bit set |
| `vfd_set_seg` | 1 bit op on `vfd_fb` | 1 bit op on `vfd_fb` + 1 byte op on template |
| `vfd_putc` | 7-row pack loop + `O(48)` rebuild | 5-byte load + shift + `O(lit)` rebuild |

Memory cost: template adds **160 B BSS** (16 × 10). Packed font is
**475 B flash** (down from 665 B row-format). Net flash: about **−25 B**;
net RAM: **+160 B**.

---

## 7. Test Modes

Three diagnostic helpers stop the scan thread and drive a static frame
directly (so they bypass the template entirely):

| Function | Effect |
|----------|--------|
| `vfd_test_all_on()` | Set every byte of `vfd_tx_buf` to `0xFF`. Connectivity check — all SEG/GRID pins should drive high. |
| `vfd_wipe()` | Send an all-zero frame. Wipes the panel cleanly. |
| `vfd_test_seg_scan()` | Walks one SEG at a time across every GRID, with an RTT print so you can map physical segments to logical IDs. Blocks forever. |

These are intended for bench bring-up; production code should call
`vfd_scan_start()` after `vfd_init()` and never touch them.

---

## 8. Build & Config Notes

- **SPI mode**: 4 MHz, **LSB-first** (`SPI_TRANSFER_LSB`). The IC datasheet
  shifts LSB into the chain first, and the SEG/GRID bit-position tables
  assume this order. If you switch to MSB-first, the LUTs must be rewritten
  (see `vfd-driver.md`).
- **Scan period**: `VFD_SCAN_PERIOD_USEC = 500` → ~2 kHz tick → ~133 Hz full
  frame for 15 active GRIDs. Drop this further only if the SPI write +
  STROBE pulse can complete inside the new period.
- **GPIO**: `STROBE` on P0.06, `BL` on P0.07. `BL` is currently driven
  passively (commented out in `send_frame()`); enabling it gives the option
  of PWM dimming.
- **Thread stack**: 1024 B is generous for this workload; could be tuned
  down once stable.

---

## 9. Known Quirks / Future Work

1. **`vfd_clear()` from any thread**: it currently calls `send_frame()`
   synchronously, which races with the scan thread on `vfd_tx_buf` + the
   SPI bus if scan is enabled. In practice the visible artefact is at most
   one torn frame, but a stricter implementation would queue the blank
   frame onto the scan loop or take an SPI mutex.
2. **`VFD_GRID_COUNT` and `grid_bit_pos[]`**: if `VFD_GRID_COUNT` is
   changed, the `grid_bit_pos[]` initialiser must grow to match — any
   trailing entries default to `0`, which maps to a SEG position and
   produces a "ghost" SEG during that scan slot.
3. **Brightness control**: not implemented. Two natural hooks:
   - PWM the `BL` pin from a second timer.
   - Skip a fraction of scan slots per frame (coarser, no extra timer).
4. **Constant-time `vfd_putc`**: a future optimisation could splice the
   character into `vfd_tx_template` directly (10 byte AND-OR loop), removing
   `rebuild_template` from the text path. Costs ~295 B of additional flash
   for a per-character pre-serialised TX table — only worth doing if text
   rendering becomes the dominant load.

---

## 10. Quick Start (Application Code)

```c
#include "vfd.h"

int main(void)
{
    if (vfd_init() != 0) return -1;
    vfd_scan_start();

    vfd_putc(0, 'V');
    vfd_putc(1, 'F');
    vfd_putc(2, 'D');
    vfd_bar_set(3, 0x7FF);            /* all 11 bars on GRID 3 */
    vfd_marker_bottom_set(3, true);

    while (1) k_msleep(1000);
}
```

That's the entire integration surface: init, start scan, manipulate the
semantic regions, sleep. The driver takes care of the rest.
