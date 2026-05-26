/*
 * char_test_display.c -- page-2 scrolling display-byte test.
 *
 * key2 opens this page. The dot-matrix character region scrolls through the
 * byte values 0x01..0xFF backed by the firmware font table so glyphs can be
 * checked on the real VFD without a BLE client.
 */

#include "char_test_display.h"
#include "vfd.h"

#include <zephyr/kernel.h>

#include <stdint.h>

#define CHAR_TEST_SCROLL_MS    160u
#define CHAR_TEST_FIRST_BYTE   0x01u
#define CHAR_TEST_CHAR_COUNT   0xFFu
#define CHAR_TEST_GAP_COUNT    8u
#define CHAR_TEST_CYCLE_COUNT  (CHAR_TEST_CHAR_COUNT + CHAR_TEST_GAP_COUNT)

static struct k_timer char_test_timer;
static struct k_work char_test_work;
static uint16_t scroll_pos;

static char byte_at_offset(uint16_t offset)
{
	uint16_t idx = offset % CHAR_TEST_CYCLE_COUNT;

	if (idx >= CHAR_TEST_CHAR_COUNT) {
		return ' ';
	}

	return (char)(CHAR_TEST_FIRST_BYTE + idx);
}

static void render_chars(void)
{
	for (uint8_t grid = 0u; grid < VFD_GRID_COUNT; grid++) {
		vfd_putc(CHAR_TEST_DISPLAY_PAGE, grid,
			 byte_at_offset((uint16_t)(scroll_pos + grid)));
	}
}

static void char_test_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	scroll_pos = (uint16_t)((scroll_pos + 1u) % CHAR_TEST_CYCLE_COUNT);
	render_chars();
}

static void char_test_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);

	k_work_submit(&char_test_work);
}

int char_test_display_init(void)
{
	k_work_init(&char_test_work, char_test_work_handler);
	k_timer_init(&char_test_timer, char_test_timer_handler, NULL);
	return 0;
}

void char_test_display_show(void)
{
	k_timer_stop(&char_test_timer);

	scroll_pos = 0u;
	vfd_page_clear(CHAR_TEST_DISPLAY_PAGE);
	render_chars();
	vfd_page_show(CHAR_TEST_DISPLAY_PAGE);

	k_timer_start(&char_test_timer,
		      K_MSEC(CHAR_TEST_SCROLL_MS),
		      K_MSEC(CHAR_TEST_SCROLL_MS));
}

uint8_t char_test_display_get_page(void)
{
	return CHAR_TEST_DISPLAY_PAGE;
}
