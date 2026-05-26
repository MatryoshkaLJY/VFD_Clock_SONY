/*
 * codex_notify_display.c -- animated Codex notification OSD.
 */

#include "codex_notify_display.h"
#include "vfd.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>

#include <stdint.h>
#include <string.h>

#define NOTIFY_TEXT_MAX       VFD_GRID_COUNT
#define NOTIFY_ANIM_PERIOD_MS 90

static struct k_timer notify_timer;
static struct k_work notify_work;

static atomic_t notify_active;
static atomic_t notify_initialized;

static char notify_text[NOTIFY_TEXT_MAX];
static uint8_t notify_text_len;
static uint8_t anim_frame;

static char display_char(char c)
{
	uint8_t byte = (uint8_t)c;

	if (byte < 0x20u) {
		return ' ';
	}
	return (char)byte;
}

static uint16_t bar_mask_for_grid(uint8_t grid, uint8_t frame)
{
	uint8_t phase = (uint8_t)((frame + grid) % (VFD_BAR_COUNT * 2u));
	uint8_t level = phase;

	if (level > VFD_BAR_COUNT) {
		level = (uint8_t)((VFD_BAR_COUNT * 2u) - level);
	}
	if (level == 0u) {
		return 0u;
	}
	if (level >= VFD_BAR_COUNT) {
		return (uint16_t)VFD_OSD_MASK_BAR;
	}

	return (uint16_t)((1u << level) - 1u);
}

static void render_clear(void)
{
	k_timer_stop(&notify_timer);
	vfd_osd_enable(false);
	vfd_osd_mask_clear_all();
	vfd_page_clear(VFD_OSD_PAGE);
	anim_frame = 0u;
}

static void render_active(void)
{
	bool marker_on = ((anim_frame / 4u) & 0x01u) == 0u;

	vfd_page_clear(VFD_OSD_PAGE);
	vfd_osd_mask_clear_all();

	for (uint8_t grid = 0u; grid < VFD_GRID_COUNT; grid++) {
		char c = ' ';

		if (grid < notify_text_len) {
			c = display_char(notify_text[grid]);
		}

		vfd_putc(VFD_OSD_PAGE, grid, c);
		vfd_bar_set(VFD_OSD_PAGE, grid,
			    bar_mask_for_grid(grid, anim_frame));
		vfd_marker_bottom_set(VFD_OSD_PAGE, grid,
				      marker_on && (((grid + anim_frame) & 0x01u) == 0u));
		vfd_marker_side_set(VFD_OSD_PAGE, grid, marker_on);
		vfd_osd_mask_set(grid,
				 VFD_OSD_MASK_DOTS |
				 VFD_OSD_MASK_BAR |
				 VFD_OSD_MASK_MARKER_BOTTOM |
				 VFD_OSD_MASK_MARKER_SIDE);
	}

	vfd_osd_enable(true);
	anim_frame++;
}

static void notify_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (atomic_get(&notify_initialized) == 0) {
		return;
	}

	if (atomic_get(&notify_active) != 0) {
		render_active();
	} else {
		render_clear();
	}
}

static void notify_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	if (atomic_get(&notify_active) != 0) {
		k_work_submit(&notify_work);
	}
}

int codex_notify_display_init(void)
{
	if (atomic_get(&notify_initialized) != 0) {
		return 0;
	}

	k_work_init(&notify_work, notify_work_handler);
	k_timer_init(&notify_timer, notify_timer_handler, NULL);
	atomic_set(&notify_active, 0);
	notify_text_len = 0u;
	anim_frame = 0u;
	atomic_set(&notify_initialized, 1);
	render_clear();

	return 0;
}

void codex_notify_display_show(const char *text, size_t len)
{
	if (atomic_get(&notify_initialized) == 0 || text == NULL) {
		return;
	}

	if (len > NOTIFY_TEXT_MAX) {
		len = NOTIFY_TEXT_MAX;
	}
	if (len == 0u) {
		(void)codex_notify_display_clear();
		return;
	}

	memcpy(notify_text, text, len);
	notify_text_len = (uint8_t)len;
	anim_frame = 0u;

	atomic_set(&notify_active, 1);
	k_timer_start(&notify_timer,
		      K_MSEC(NOTIFY_ANIM_PERIOD_MS),
		      K_MSEC(NOTIFY_ANIM_PERIOD_MS));
	k_work_submit(&notify_work);
}

bool codex_notify_display_clear(void)
{
	if (atomic_get(&notify_initialized) == 0) {
		return false;
	}

	if (!atomic_cas(&notify_active, 1, 0)) {
		return false;
	}

	k_work_submit(&notify_work);
	return true;
}

bool codex_notify_display_is_active(void)
{
	return atomic_get(&notify_active) != 0;
}
