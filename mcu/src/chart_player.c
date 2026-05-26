/*
 * chart_player.c -- scrolling 16-track chart playback for the Sony VFD.
 *
 * Public API: chart_player_start() (see chart_player.h).
 *
 * Implementation: a k_timer fires once per 16th-note tick from ISR context.
 * The handler submits a system-work item that does the heavy lifting:
 *   - shift each bar's 11-bit history down by one segment, insert the new
 *     top row from quasar_chart_slots[play_pos] (segment 0 = top = newest,
 *     segment 10 = bottom = "now playing");
 *   - apply the same shift to the scratch bits, driving the side markers
 *     of GRID 0 (P1-Scratch) and GRID 14 (P2-Scratch);
 *   - pulse every active GRID's bottom marker on downbeats (every 4th
 *     slot, aligned to the bar's bottom row so the flash coincides with
 *     "now");
 *   - after the last slot plus DRAIN_TICKS empty rows, reset and loop.
 *
 * Build-time tempo override:
 *   -DQUASAR_BPM=80    (default 155, matches the song)
 */

#include "chart_player.h"
#include "quasar_chart.h"
#include "vfd.h"

#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#ifndef QUASAR_BPM
#define QUASAR_BPM 155u
#endif

/* 16th-note tick: 60_000_000 µs / (BPM × 4 16ths per beat). */
#define TICK_PERIOD_USEC (60000000u / (QUASAR_BPM * 4u))

/* Number of empty rows pushed at the end so the trailing notes can fall
 * off the bottom before the chart loops. Equal to the bar height. */
#define DRAIN_TICKS 11u

#define ACTIVE_GRIDS 15u
#define BAR_MASK 0x7FFu

/* Chart-bit per displayed GRID. -1 = leave bar dark (the middle gap). */
static const int8_t grid_to_bit[ACTIVE_GRIDS] = {
	 1,  2,  3,  4,  5,  6,  7,   /* GRID 0..6 → P1 K1..K7 */
	-1,                           /* GRID 7    → gap        */
	 8,  9, 10, 11, 12, 13, 14    /* GRID 8..14 → P2 K1..K7 */
};

/* 11-bit shift register per displayed bar (bit 0 = SEG 0 = top, bit 10 =
 * SEG 10 = bottom = "now"). */
static uint16_t bar_state[ACTIVE_GRIDS];

/* Parallel shift registers for the two scratch tracks. Only bit 10 of
 * each is read (drives the side marker, aligned with the bar bottom). */
static uint16_t p1s_state;
static uint16_t p2s_state;

static size_t play_pos;

static uint8_t vfd_page;

static struct k_work tick_work;
static struct k_timer tick_timer;

static void render_label(uint8_t page)
{
	/* "Quasar DPA" is 10 chars; centre in 15 GRIDs with 2 spaces of
	 * left padding and 3 of right. The dot matrix lives in SEG 13..47,
	 * so it never collides with the bars or markers. */
	static const char label[ACTIVE_GRIDS + 1] = "  Quasar DPA   ";

	for (uint8_t g = 0; g < ACTIVE_GRIDS; g++) {
		vfd_putc(page, g, label[g]);
	}
}

static void tick_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	/* End of chart plus drain → wrap. */
	if (play_pos >= QUASAR_CHART_SLOTS + DRAIN_TICKS) {
		play_pos = 0;
		memset(bar_state, 0, sizeof(bar_state));
		p1s_state = 0;
		p2s_state = 0;
	}

	uint16_t slot = (play_pos < QUASAR_CHART_SLOTS)
				    ? quasar_chart_slots[play_pos]
				    : 0u;

	/* 1. Bars: shift each track down one segment, insert new top. */
	for (uint8_t g = 0; g < ACTIVE_GRIDS; g++) {
		int8_t b = grid_to_bit[g];
		if (b < 0) {
			continue;
		}
		uint16_t note = (uint16_t)((slot >> b) & 1u);
		bar_state[g] = (uint16_t)(((bar_state[g] << 1) | note) & BAR_MASK);
		vfd_bar_set(vfd_page, g, bar_state[g]);
	}

	/* 2. Scratches: same shift, single-bit "now" output to side markers. */
	p1s_state = (uint16_t)(((p1s_state << 1) | (slot & 1u)) & BAR_MASK);
	p2s_state = (uint16_t)(((p2s_state << 1) | ((slot >> 15) & 1u)) & BAR_MASK);
	vfd_marker_side_set(vfd_page, 0, (bool)((p1s_state >> 10) & 1u));
	vfd_marker_side_set(vfd_page, 14, (bool)((p2s_state >> 10) & 1u));

	/* 3. Beat indicator: light bottom markers when the slot currently
	 * at the bar bottom (play_pos - 10) is a downbeat in the chart. */
	bool beat = (play_pos >= 10) &&
		    ((play_pos - 10) < QUASAR_CHART_SLOTS) &&
		    (((play_pos - 10) & 3u) == 0u);
	for (uint8_t g = 0; g < ACTIVE_GRIDS; g++) {
		if (grid_to_bit[g] < 0) {
			continue;
		}
		vfd_marker_bottom_set(vfd_page, g, beat);
	}

	play_pos++;
}

static void tick_timer_handler(struct k_timer *t)
{
	ARG_UNUSED(t);
	/* Hand off to system workqueue — vfd_bar_set / vfd_marker_* touch
	 * vfd_fb and rebuild the tx template, which is not ISR-safe. */
	k_work_submit(&tick_work);
}

void chart_player_start(uint8_t page)
{
	memset(bar_state, 0, sizeof(bar_state));
	p1s_state = 0;
	p2s_state = 0;
	play_pos = 0;
	vfd_page = page;

	render_label(vfd_page);

	printk("[CHART] BPM=%u tick=%u us slots=%u\n",
	       (unsigned int)QUASAR_BPM,
	       (unsigned int)TICK_PERIOD_USEC,
	       (unsigned int)QUASAR_CHART_SLOTS);

	k_work_init(&tick_work, tick_work_handler);
	k_timer_init(&tick_timer, tick_timer_handler, NULL);
	k_timer_start(&tick_timer,
		      K_USEC(TICK_PERIOD_USEC),
		      K_USEC(TICK_PERIOD_USEC));
}
