#ifndef VFD_H
#define VFD_H

#include <stdbool.h>
#include <stdint.h>

#define VFD_GRID_COUNT  16
#define VFD_VFD_SEG_COUNT   48

/* Semantic layout inside one GRID:
 *   SEG  0..10  = 11-segment bar meter (SEG 0 = topmost, SEG 10 = bottommost)
 *   SEG 11      = bottom marker (below the bar meter)
 *   SEG 12      = side marker   (next to the bar meter)
 *   SEG 13..47  = 5×7 dot matrix, row-major: seg = 13 + row*5 + col
 */
#define VFD_BAR_COUNT   11
#define VFD_DOT_COLS     5
#define VFD_DOT_ROWS     7

/* Number of independently-composable frame buffer pages.
 *
 * Pages [0 .. VFD_PAGE_COUNT-2] are normal switchable pages — exactly one
 * is shown at a time, swapped atomically via vfd_page_show().
 *
 * The last page (VFD_OSD_PAGE = VFD_PAGE_COUNT-1) is reserved as an
 * On-Screen Display overlay. Write to it with the same vfd_putc() /
 * vfd_bar_set() / vfd_marker_*_set() / vfd_dot_*_set() API as any other
 * page. While vfd_osd_enable(true) is set, the scan thread composites
 * the OSD page on top of the displayed page, using vfd_osd_mask_* to
 * decide which SEGs the OSD claims (mask bit 1 → OSD wins, mask bit 0 →
 * base page passes through).
 *
 * Each page owns a private vfd_fb[] and a pre-shuffled vfd_tx_template[].
 *
 * Writer assumption: the per-page setters are called from a single logical
 * task at a time. The chart_player tick handler and main thread already
 * serialise through the system workqueue, so no internal lock is taken.
 * If multiple writers must compose pages concurrently, the application is
 * responsible for its own serialisation.
 */
#define VFD_PAGE_COUNT  9
#define VFD_OSD_PAGE    (VFD_PAGE_COUNT - 1)

/* Region masks (SEG bits 0..47) for vfd_osd_mask_set() / _release(). */
#define VFD_OSD_MASK_NONE            0ULL
#define VFD_OSD_MASK_BAR             0x00000000000007FFULL  /* SEGs 0..10  */
#define VFD_OSD_MASK_MARKER_BOTTOM   (1ULL << 11)
#define VFD_OSD_MASK_MARKER_SIDE     (1ULL << 12)
#define VFD_OSD_MASK_DOTS            0x0000FFFFFFFFE000ULL  /* SEGs 13..47 */
#define VFD_OSD_MASK_ALL             0x0000FFFFFFFFFFFFULL

/**
 * @brief Initialise the VFD hardware (SPI0, GPIOs, scan timer and thread).
 *
 * Clears every page and latches a blank frame to the driver chain so the
 * display is dark at boot. Sets the write/active selection to page 0.
 *
 * @return 0 on success, negative errno on error.
 */
int vfd_init(void);

/**
 * @brief Clear the frame buffer of the given page.
 *
 * Out-of-range pages are ignored. The hardware is not re-latched here;
 * the change becomes visible on the next scan cycle (if this page is
 * also the active page). Use @ref vfd_clear_all to wipe every page
 * in one call.
 *
 * @param page  Page index to clear [0 .. VFD_PAGE_COUNT-1].
 */
void vfd_clear(uint8_t page);

/**
 * @brief Atomically display the given page.
 *
 * The swap takes effect at the next GRID-0 scan boundary, so the
 * displayed frame is never split between two pages. Worst-case latency
 * is one full frame (~8 ms at 500 µs/GRID × 16 GRIDs). Out-of-range
 * pages are ignored.
 *
 * @param page  Page index to show [0 .. VFD_PAGE_COUNT-1].
 */
void vfd_page_show(uint8_t page);

/**
 * @brief Return the currently displayed page index.
 */
uint8_t vfd_page_get_active(void);

/**
 * @brief Wipe a specific page's frame buffer and TX template.
 *
 * Does not touch the write/active page selection and does not re-latch
 * the hardware. Out-of-range pages are ignored.
 *
 * @param page  Page index to clear [0 .. VFD_PAGE_COUNT-1].
 */
void vfd_page_clear(uint8_t page);

/**
 * @brief Wipe every page. Useful at init or for a full reset.
 *
 * Does not touch the write/active page selection and does not re-latch
 * the hardware.
 */
void vfd_clear_all(void);

/**
 * @brief Set or clear one SEG in the frame buffer of the given page.
 *
 * The change is visible at the next scan cycle.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 * @param seg   Segment index [0 .. VFD_VFD_SEG_COUNT-1].
 * @param on    true = illuminate, false = extinguish.
 */
void vfd_set_seg(uint8_t page, uint8_t grid, uint8_t seg, bool on);

/**
 * @brief Set the bar-meter mask of one GRID on the given page.
 *
 * Bit n of @p mask controls SEG_n (bit 0 = topmost bar, bit 10 = bottommost).
 * Bits 11 and above are ignored. Markers and the dot matrix are untouched.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 * @param mask  11-bit bar-meter mask.
 */
void vfd_bar_set(uint8_t page, uint8_t grid, uint16_t mask);

/**
 * @brief Set or clear the bottom marker (SEG 11) of one GRID on the given page.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 */
void vfd_marker_bottom_set(uint8_t page, uint8_t grid, bool on);

/**
 * @brief Set or clear the side marker (SEG 12) of one GRID on the given page.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 */
void vfd_marker_side_set(uint8_t page, uint8_t grid, bool on);

/**
 * @brief Light or extinguish one dot of the 5×7 dot matrix on the given page.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 * @param col   Column [0 .. VFD_DOT_COLS-1], 0 = leftmost.
 * @param row   Row    [0 .. VFD_DOT_ROWS-1], 0 = top.
 * @param on    true = illuminate, false = extinguish.
 */
void vfd_dot_set(uint8_t page, uint8_t grid, uint8_t col, uint8_t row, bool on);

/**
 * @brief Clear all 35 dots of the dot matrix in one GRID on the given page.
 *
 * Bar meter and markers are untouched.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 */
void vfd_dot_clear(uint8_t page, uint8_t grid);

/**
 * @brief Set every row of the 5×7 dot matrix in one shot on the given page.
 *
 * @p pattern[r] holds row @c r; bit n = column n (0 = leftmost).
 * Bits 5..7 of each byte are ignored. Bar meter and markers are untouched.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 */
void vfd_dot_set_pattern(uint8_t page, uint8_t grid, const uint8_t pattern[VFD_DOT_ROWS]);

/**
 * @brief Render one display byte into the 5×7 dot matrix of one GRID on the
 *        given page using the built-in font table.
 *
 * The byte is used directly as an index into the firmware font table.
 * Unassigned byte values render as space.
 *
 * @param page  Page index [0 .. VFD_PAGE_COUNT-1].
 * @param grid  Grid index [0 .. VFD_GRID_COUNT-1].
 */
void vfd_putc(uint8_t page, uint8_t grid, char c);

/**
 * @brief Start the 500 µs scan timer (one GRID per tick, ~125 Hz frame rate).
 */
void vfd_scan_start(void);

/**
 * @brief Stop the scan timer.
 */
void vfd_scan_stop(void);

/**
 * @brief Test mode 1 – light every SEG on every GRID.
 *
 * Scanning is stopped; a single static frame with all bits set
 * is latched to the driver outputs.
 */
void vfd_test_all_on(void);

/**
 * @brief Test mode 2 – wipe the display.
 *
 * Scanning is stopped; a single static frame with all bits clear
 * is latched to the driver outputs.
 */
void vfd_wipe(void);

/**
 * @brief Test mode 2 – sweep one SEG at a time.
 *
 * Scanning is stopped.  All GRIDs are enabled and only SEG n
 * is on.  The routine holds each SEG for 500 ms and prints
 * the SEG index to RTT so the user can map physical segments.
 *
 * This function blocks indefinitely (intended for interactive
 * bench testing).
 */
void vfd_test_seg_scan(void);

/* ---- OSD overlay --------------------------------------------------------
 *
 * Compose VFD_OSD_PAGE on top of the displayed page, using a per-SEG
 * claim mask. Composition rule:
 *
 *   out_seg = (base_seg & ~mask_seg) | (osd_seg & mask_seg)
 *
 * Write the OSD page's framebuffer the normal way (e.g.
 * `vfd_putc(VFD_OSD_PAGE, grid, c)`). The mask decides which SEGs the
 * overlay actually claims — an empty mask leaves the base page intact
 * even with the overlay enabled. The enable flag is latched at the
 * next GRID-0 boundary (≤ 8 ms latency); mask updates are byte-coherent.
 *
 * Mask writers are NOT ISR/callback safe — defer via k_work_submit if
 * called from an ISR or driver thread.
 *--------------------------------------------------------------------------*/

/** Enable or disable OSD compositing. Safe from any context. */
void vfd_osd_enable(bool enabled);

/** Read current OSD enable state. */
bool vfd_osd_is_enabled(void);

/** Claim SEGs in @p grid for the OSD layer. @p claim_bits uses the bit-0..47
 *  SEG layout (see VFD_OSD_MASK_* macros). Bits 48+ are ignored. */
void vfd_osd_mask_set(uint8_t grid, uint64_t claim_bits);

/** Release SEGs in @p grid from the OSD layer (bits in @p release_bits are
 *  cleared from the mask; bit layout matches vfd_osd_mask_set()). The OSD
 *  framebuffer content is left untouched. */
void vfd_osd_mask_release(uint8_t grid, uint64_t release_bits);

/** Release every SEG on every grid from the OSD layer. Equivalent to
 *  calling vfd_osd_mask_release(g, VFD_OSD_MASK_ALL) for all grids, but
 *  faster. */
void vfd_osd_mask_clear_all(void);

#endif /* VFD_H */
