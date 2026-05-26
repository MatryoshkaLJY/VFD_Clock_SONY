/*
 * monitor_display.c -- firmware-rendered clock/system monitor page.
 *
 * BLE feeds compact TIME/STAT/MON state. This module owns the page layout,
 * bar-clock animation, local clock carry, and fixed dot-matrix subviews.
 */

#include "imu.h"
#include "monitor_display.h"
#include "vfd.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/sys/printk.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define MONITOR_TICK_PERIOD_MS 80u
#define MONITOR_TEMP_PERIOD_MS 1000
#define CLOCK_DIGITS           4u
#define CLOCK_DIGIT_COLS       3u
#define CLOCK_ANIM_STEPS       VFD_BAR_COUNT
#define PROGRESS_GLYPH_BASE    0x80u
#define PROGRESS_GLYPH_DOTS    35u
#define PROGRESS_GLYPH_COUNT   4u

enum monitor_view {
	MONITOR_VIEW_STATUS,
	MONITOR_VIEW_DATE_TEMP,
};

static const uint8_t clock_digit_start[CLOCK_DIGITS] = { 0u, 4u, 8u, 12u };

static const uint8_t bar_font_row_segments[5][3] = {
	{ 0u, 1u, UINT8_MAX },
	{ 2u, 3u, UINT8_MAX },
	{ 4u, 5u, 6u },
	{ 7u, 8u, UINT8_MAX },
	{ 9u, 10u, UINT8_MAX },
};

static const char bar_digit_font[10][5][4] = {
	{ "###", "# #", "# #", "# #", "###" },
	{ " # ", "## ", " # ", " # ", "###" },
	{ "###", "  #", "###", "#  ", "###" },
	{ "###", "  #", "###", "  #", "###" },
	{ "# #", "# #", "###", "  #", "  #" },
	{ "###", "#  ", "###", "  #", "###" },
	{ "###", "#  ", "###", "# #", "###" },
	{ "###", "  #", " # ", " # ", " # " },
	{ "###", "# #", "###", "# #", "###" },
	{ "###", "# #", "###", "  #", "###" },
};

static uint8_t monitor_page = MONITOR_DISPLAY_DEFAULT_PAGE;
static bool monitor_enabled;
static bool display_cache_valid;
static atomic_t monitor_view_state = ATOMIC_INIT(MONITOR_VIEW_STATUS);
static atomic_t monitor_view_dirty = ATOMIC_INIT(1);

static bool time_valid;
static uint8_t sync_hour;
static uint8_t sync_minute;
static uint8_t sync_second;
static int64_t sync_uptime_ms;
static int32_t last_display_minute = -2;

static bool date_valid;
static int32_t date_base_day;

static uint8_t status_cpu_percent = MONITOR_DISPLAY_UNAVAILABLE_PERCENT;
static uint8_t status_mem_percent = MONITOR_DISPLAY_UNAVAILABLE_PERCENT;
static uint8_t status_gpu_percent = MONITOR_DISPLAY_UNAVAILABLE_PERCENT;

static bool temp_valid;
static int16_t temp_c10;
static int64_t last_temp_ms = -MONITOR_TEMP_PERIOD_MS;

static uint16_t bar_visible[VFD_GRID_COUNT];
static uint16_t bar_target[VFD_GRID_COUNT];
static uint16_t anim_from[VFD_GRID_COUNT];
static uint16_t anim_to[VFD_GRID_COUNT];
static uint8_t anim_step[VFD_GRID_COUNT];
static bool anim_active[VFD_GRID_COUNT];

static uint8_t visible_chars[VFD_GRID_COUNT];

static struct k_timer monitor_timer;
static struct k_work monitor_work;

static uint16_t bar_font_column_mask(uint8_t digit, uint8_t col)
{
	uint16_t mask = 0u;

	for (uint8_t row = 0u; row < 5u; row++) {
		if (bar_digit_font[digit][row][col] == ' ') {
			continue;
		}

		for (uint8_t idx = 0u; idx < 3u; idx++) {
			uint8_t seg = bar_font_row_segments[row][idx];

			if (seg == UINT8_MAX) {
				continue;
			}
			mask |= (uint16_t)(1u << seg);
		}
	}

	return (uint16_t)(mask & 0x07FFu);
}

static void digit_masks(uint8_t digit, uint16_t masks[CLOCK_DIGIT_COLS])
{
	if (digit > 9u) {
		digit = 0u;
	}

	for (uint8_t col = 0u; col < CLOCK_DIGIT_COLS; col++) {
		masks[col] = bar_font_column_mask(digit, col);
	}
}

static void invalidate_cache(void)
{
	display_cache_valid = false;
	last_display_minute = -2;
	memset(visible_chars, 0, sizeof(visible_chars));
	memset(anim_active, 0, sizeof(anim_active));
	atomic_set(&monitor_view_dirty, 1);
}

static bool leap_year(uint16_t year)
{
	return (year % 4u) == 0u &&
	       ((year % 100u) != 0u || (year % 400u) == 0u);
}

static uint8_t days_in_month(uint16_t year, uint8_t month)
{
	static const uint8_t days[] = {
		31u, 28u, 31u, 30u, 31u, 30u,
		31u, 31u, 30u, 31u, 30u, 31u,
	};

	if (month == 2u && leap_year(year)) {
		return 29u;
	}

	return days[month - 1u];
}

static int32_t days_from_civil(uint16_t year, uint8_t month, uint8_t day)
{
	int32_t y = year;
	int32_t m = month;
	int32_t d = day;

	y -= (m <= 2) ? 1 : 0;
	int32_t era = (y >= 0 ? y : y - 399) / 400;
	uint32_t yoe = (uint32_t)(y - era * 400);
	uint32_t mp = (uint32_t)(m + (m > 2 ? -3 : 9));
	uint32_t doy = (153u * mp + 2u) / 5u + (uint32_t)d - 1u;
	uint32_t doe = yoe * 365u + yoe / 4u - yoe / 100u + doy;

	return era * 146097 + (int32_t)doe - 719468;
}

static void civil_from_days(int32_t days, uint16_t *year, uint8_t *month,
			    uint8_t *day)
{
	int32_t z = days + 719468;
	int32_t era = (z >= 0 ? z : z - 146096) / 146097;
	uint32_t doe = (uint32_t)(z - era * 146097);
	uint32_t yoe = (doe - doe / 1460u + doe / 36524u - doe / 146096u) / 365u;
	int32_t y = (int32_t)yoe + era * 400;
	uint32_t doy = doe - (365u * yoe + yoe / 4u - yoe / 100u);
	uint32_t mp = (5u * doy + 2u) / 153u;
	uint32_t d = doy - (153u * mp + 2u) / 5u + 1u;
	uint32_t m = mp + (mp < 10u ? 3u : 0u);

	if (mp >= 10u) {
		m -= 9u;
	}

	y += (m <= 2u) ? 1 : 0;

	*year = (uint16_t)y;
	*month = (uint8_t)m;
	*day = (uint8_t)d;
}

static int32_t current_day_offset(void)
{
	if (!time_valid) {
		return 0;
	}

	int64_t elapsed_ms = k_uptime_get() - sync_uptime_ms;
	if (elapsed_ms < 0) {
		elapsed_ms = 0;
	}

	int64_t total_seconds = (int64_t)sync_hour * 3600
			      + (int64_t)sync_minute * 60
			      + sync_second
			      + elapsed_ms / 1000;

	return (int32_t)(total_seconds / (24 * 60 * 60));
}

static bool current_date(uint16_t *year, uint8_t *month, uint8_t *day)
{
	if (!date_valid) {
		return false;
	}

	civil_from_days(date_base_day + current_day_offset(), year, month, day);
	return true;
}

static bool current_time(uint8_t *hour, uint8_t *minute, uint8_t *second,
			 int32_t *day_minute)
{
	if (!time_valid) {
		return false;
	}

	int64_t elapsed_ms = k_uptime_get() - sync_uptime_ms;
	if (elapsed_ms < 0) {
		elapsed_ms = 0;
	}

	int64_t total_seconds = (int64_t)sync_hour * 3600
			      + (int64_t)sync_minute * 60
			      + sync_second
			      + elapsed_ms / 1000;
	int64_t seconds_in_day = total_seconds % (24 * 60 * 60);

	if (seconds_in_day < 0) {
		seconds_in_day += 24 * 60 * 60;
	}

	*hour = (uint8_t)(seconds_in_day / 3600);
	*minute = (uint8_t)((seconds_in_day / 60) % 60);
	*second = (uint8_t)(seconds_in_day % 60);
	*day_minute = (int32_t)(seconds_in_day / 60);
	return true;
}

static void build_clock_masks(uint16_t out[VFD_GRID_COUNT], int32_t *minute_key)
{
	uint8_t hour = 0u;
	uint8_t minute = 0u;
	uint8_t second = 0u;
	uint16_t masks[CLOCK_DIGIT_COLS];

	memset(out, 0, sizeof(uint16_t) * VFD_GRID_COUNT);
	*minute_key = -1;

	if (!current_time(&hour, &minute, &second, minute_key)) {
		return;
	}
	ARG_UNUSED(second);

	const uint8_t digits[CLOCK_DIGITS] = {
		(uint8_t)(hour / 10u),
		(uint8_t)(hour % 10u),
		(uint8_t)(minute / 10u),
		(uint8_t)(minute % 10u),
	};

	for (uint8_t digit = 0u; digit < CLOCK_DIGITS; digit++) {
		digit_masks(digits[digit], masks);
		for (uint8_t col = 0u; col < CLOCK_DIGIT_COLS; col++) {
			out[clock_digit_start[digit] + col] = masks[col];
		}
	}
}

static uint16_t animated_mask(uint16_t from, uint16_t to, uint8_t step)
{
	if (step >= CLOCK_ANIM_STEPS) {
		return (uint16_t)(to & 0x07FFu);
	}

	uint16_t old_part = (uint16_t)((from << step) & 0x07FFu);
	uint16_t new_part = (uint16_t)(to >> (CLOCK_ANIM_STEPS - step));

	return (uint16_t)((old_part | new_part) & 0x07FFu);
}

static void update_clock(bool immediate)
{
	uint16_t next[VFD_GRID_COUNT];
	int32_t minute_key;

	build_clock_masks(next, &minute_key);

	if (!immediate && display_cache_valid && minute_key == last_display_minute) {
		return;
	}
	last_display_minute = minute_key;

	for (uint8_t grid = 0u; grid < VFD_GRID_COUNT; grid++) {
		bar_target[grid] = next[grid];
		if (immediate || !display_cache_valid) {
			anim_active[grid] = false;
			bar_visible[grid] = next[grid];
			vfd_bar_set(monitor_page, grid, next[grid]);
			continue;
		}

		if (bar_visible[grid] == next[grid]) {
			continue;
		}

		anim_from[grid] = bar_visible[grid];
		anim_to[grid] = next[grid];
		anim_step[grid] = 0u;
		anim_active[grid] = true;
	}
}

static void tick_clock_animation(void)
{
	for (uint8_t grid = 0u; grid < VFD_GRID_COUNT; grid++) {
		if (!anim_active[grid]) {
			continue;
		}

		anim_step[grid]++;
		bar_visible[grid] = animated_mask(anim_from[grid],
						  anim_to[grid],
						  anim_step[grid]);
		vfd_bar_set(monitor_page, grid, bar_visible[grid]);

		if (anim_step[grid] >= CLOCK_ANIM_STEPS) {
			bar_visible[grid] = bar_target[grid];
			vfd_bar_set(monitor_page, grid, bar_visible[grid]);
			anim_active[grid] = false;
		}
	}
}

static uint8_t progress_glyph(uint8_t percent, uint8_t glyph_index)
{
	uint16_t lit_dots = (uint16_t)(((uint32_t)percent
					* PROGRESS_GLYPH_DOTS
					* PROGRESS_GLYPH_COUNT + 50u) / 100u);
	uint16_t glyph_dots = 0u;
	uint16_t glyph_start = (uint16_t)glyph_index * PROGRESS_GLYPH_DOTS;

	if (lit_dots > glyph_start) {
		glyph_dots = lit_dots - glyph_start;
		if (glyph_dots > PROGRESS_GLYPH_DOTS) {
			glyph_dots = PROGRESS_GLYPH_DOTS;
		}
	}

	return (uint8_t)(PROGRESS_GLYPH_BASE + glyph_dots);
}

static void put_meter(uint8_t out[VFD_GRID_COUNT], uint8_t start,
		      uint8_t label, uint8_t percent)
{
	out[start] = label;

	if (percent == MONITOR_DISPLAY_UNAVAILABLE_PERCENT) {
		for (uint8_t i = 0u; i < PROGRESS_GLYPH_COUNT; i++) {
			out[start + 1u + i] = '-';
		}
		return;
	}

	for (uint8_t i = 0u; i < PROGRESS_GLYPH_COUNT; i++) {
		out[start + 1u + i] = progress_glyph(percent, i);
	}
}

static bool update_temperature_cache(bool force)
{
	int64_t now = k_uptime_get();
	int16_t value;
	int rc;

	if (!force && now - last_temp_ms < MONITOR_TEMP_PERIOD_MS) {
		return false;
	}

	last_temp_ms = now;
	rc = imu_get_temperature_c10(&value);
	if (rc != 0) {
		bool changed = temp_valid;

		temp_valid = false;
		return changed;
	}

	if (temp_valid && temp_c10 == value) {
		return false;
	}

	temp_c10 = value;
	temp_valid = true;
	return true;
}

static void render_chars(const uint8_t chars[VFD_GRID_COUNT])
{
	if (atomic_cas(&monitor_view_dirty, 1, 0)) {
		memset(visible_chars, 0, sizeof(visible_chars));
	}

	for (uint8_t grid = 0u; grid < VFD_GRID_COUNT; grid++) {
		uint8_t c = chars[grid];

		if (display_cache_valid && visible_chars[grid] == c) {
			continue;
		}

		visible_chars[grid] = c;
		vfd_putc(monitor_page, grid, (char)c);
	}
}

static void render_status_view(void)
{
	uint8_t chars[VFD_GRID_COUNT];

	memset(chars, ' ', sizeof(chars));
	put_meter(chars, 0u, 'C', status_cpu_percent);
	put_meter(chars, 5u, 'M', status_mem_percent);
	put_meter(chars, 10u, 'G', status_gpu_percent);
	render_chars(chars);
}

static void format_temp(char *buf, size_t size, int16_t value_c10)
{
	int32_t value = value_c10;
	const char *sign = "";

	if (value < 0) {
		sign = "-";
		value = -value;
	}

	(void)snprintk(buf, size, "%s%d.%dC", sign,
		       (int)(value / 10), (int)(value % 10));
}

static void render_date_temp_view(void)
{
	uint8_t chars[VFD_GRID_COUNT];
	uint16_t year;
	uint8_t month;
	uint8_t day;
	char buf[9];
	size_t len;

	(void)update_temperature_cache(false);

	memset(chars, ' ', sizeof(chars));

	if (current_date(&year, &month, &day)) {
		uint8_t yy = (uint8_t)(year % 100u);

		chars[0] = (uint8_t)('0' + yy / 10u);
		chars[1] = (uint8_t)('0' + yy % 10u);
		chars[2] = '-';
		chars[3] = (uint8_t)('0' + month / 10u);
		chars[4] = (uint8_t)('0' + month % 10u);
		chars[5] = '-';
		chars[6] = (uint8_t)('0' + day / 10u);
		chars[7] = (uint8_t)('0' + day % 10u);
	} else {
		memcpy(chars, "--.--.--", 8u);
	}

	if (temp_valid) {
		format_temp(buf, sizeof(buf), temp_c10);
	} else {
		memcpy(buf, "--.-C", sizeof("--.-C"));
	}

	len = strlen(buf);
	if (len > (VFD_GRID_COUNT - 9u)) {
		len = VFD_GRID_COUNT - 9u;
	}
	memcpy(&chars[9], buf, len);
	render_chars(chars);
}

static void render_current_view(void)
{
	switch ((enum monitor_view)atomic_get(&monitor_view_state)) {
	case MONITOR_VIEW_DATE_TEMP:
		render_date_temp_view();
		break;
	case MONITOR_VIEW_STATUS:
	default:
		render_status_view();
		break;
	}
}

static void render_full_page(bool clear_page)
{
	if (clear_page) {
		vfd_page_clear(monitor_page);
	}

	update_clock(true);
	render_current_view();
	display_cache_valid = true;
}

static void monitor_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	if (!monitor_enabled) {
		return;
	}

	if (!display_cache_valid) {
		render_full_page(false);
		return;
	}

	update_clock(false);
	tick_clock_animation();
	render_current_view();
}

static void monitor_timer_handler(struct k_timer *timer)
{
	ARG_UNUSED(timer);
	k_work_submit(&monitor_work);
}

int monitor_display_init(void)
{
	k_work_init(&monitor_work, monitor_work_handler);
	k_timer_init(&monitor_timer, monitor_timer_handler, NULL);
	invalidate_cache();

	printk("[MON] display init page=%u\n", monitor_page);
	return 0;
}

void monitor_display_control(bool enabled, bool set_page, uint8_t page,
			     bool show_now)
{
	if (set_page && monitor_display_valid_page(page)) {
		monitor_page = page;
	}

	if (enabled) {
		monitor_enabled = true;
		invalidate_cache();
		render_full_page(true);
		k_timer_start(&monitor_timer,
			      K_MSEC(MONITOR_TICK_PERIOD_MS),
			      K_MSEC(MONITOR_TICK_PERIOD_MS));
		printk("[MON] enabled page=%u\n", monitor_page);
	} else {
		monitor_enabled = false;
		k_timer_stop(&monitor_timer);
		printk("[MON] disabled\n");
	}

	if (show_now) {
		vfd_page_show(monitor_page);
	}
}

void monitor_display_show(void)
{
	vfd_page_show(monitor_page);
}

void monitor_display_set_time(uint8_t hour, uint8_t minute, uint8_t second)
{
	int32_t current_calendar_day = 0;

	if (hour >= 24u || minute >= 60u || second >= 60u) {
		return;
	}

	if (date_valid) {
		current_calendar_day = date_base_day + current_day_offset();
	}

	sync_hour = hour;
	sync_minute = minute;
	sync_second = second;
	sync_uptime_ms = k_uptime_get();
	time_valid = true;
	last_display_minute = -2;

	if (date_valid) {
		date_base_day = current_calendar_day - current_day_offset();
	}

	if (monitor_enabled) {
		k_work_submit(&monitor_work);
	}
}

void monitor_display_set_date(uint16_t year, uint8_t month, uint8_t day)
{
	if (!monitor_display_valid_date(year, month, day)) {
		return;
	}

	date_base_day = days_from_civil(year, month, day) - current_day_offset();
	date_valid = true;
	atomic_set(&monitor_view_dirty, 1);

	if (monitor_enabled) {
		k_work_submit(&monitor_work);
	}
}

void monitor_display_set_stats(uint8_t cpu_percent, uint8_t mem_percent,
			       uint8_t gpu_percent, uint32_t rx_bps,
			       uint32_t tx_bps)
{
	if (!monitor_display_valid_percent(cpu_percent) ||
	    !monitor_display_valid_percent(mem_percent) ||
	    !monitor_display_valid_percent(gpu_percent)) {
		return;
	}
	ARG_UNUSED(rx_bps);
	ARG_UNUSED(tx_bps);

	status_cpu_percent = cpu_percent;
	status_mem_percent = mem_percent;
	status_gpu_percent = gpu_percent;

	if (monitor_enabled) {
		k_work_submit(&monitor_work);
	}
}

void monitor_display_toggle_view(void)
{
	atomic_val_t current;
	atomic_val_t next;

	do {
		current = atomic_get(&monitor_view_state);
		next = (current == MONITOR_VIEW_STATUS) ?
		       MONITOR_VIEW_DATE_TEMP : MONITOR_VIEW_STATUS;
	} while (!atomic_cas(&monitor_view_state, current, next));

	atomic_set(&monitor_view_dirty, 1);

	if (monitor_enabled) {
		k_work_submit(&monitor_work);
	}
}

void monitor_display_invalidate_page(uint8_t page)
{
	if (page != monitor_page) {
		return;
	}

	invalidate_cache();
	if (monitor_enabled) {
		k_work_submit(&monitor_work);
	}
}

uint8_t monitor_display_get_page(void)
{
	return monitor_page;
}

bool monitor_display_is_enabled(void)
{
	return monitor_enabled;
}

bool monitor_display_valid_page(uint8_t page)
{
	return page < VFD_PAGE_COUNT;
}

bool monitor_display_valid_percent(uint8_t percent)
{
	return percent <= 100u ||
	       percent == MONITOR_DISPLAY_UNAVAILABLE_PERCENT;
}

bool monitor_display_valid_date(uint16_t year, uint8_t month, uint8_t day)
{
	if (year == 0u || year > 9999u || month == 0u || month > 12u) {
		return false;
	}

	return day > 0u && day <= days_in_month(year, month);
}
