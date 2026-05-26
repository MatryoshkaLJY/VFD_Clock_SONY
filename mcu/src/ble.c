/*
 * ble.c -- Nordic UART Service peripheral. See ble.h for the contract.
 *
 * The NUS RX callback runs on the BT RX thread. It only parses incoming
 * bytes and queues normalized display commands; all calls into vfd_* are
 * made from the system workqueue so framebuffer writes stay serialized
 * against the VFD scan thread.
 */

#include "ble.h"
#include "codex_notify_display.h"
#include "monitor_display.h"
#include "vfd.h"

#include <zephyr/kernel.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/util.h>
#include <zephyr/bluetooth/bluetooth.h>
#include <zephyr/bluetooth/conn.h>
#include <zephyr/bluetooth/uuid.h>
#include <zephyr/bluetooth/gatt.h>
#include <bluetooth/services/nus.h>

#include <errno.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define DEVICE_NAME      CONFIG_BT_DEVICE_NAME
#define DEVICE_NAME_LEN  (sizeof(DEVICE_NAME) - 1)

#define LINE_BUF_SIZE           96u
#define BINARY_MAGIC            0xA5u
#define BINARY_MAX_LEN          64u
#define DISPLAY_CMD_QUEUE_DEPTH 8u
#define DISPLAY_TEXT_MAX        VFD_GRID_COUNT

enum display_cmd_type {
	DISPLAY_CMD_SHOW,
	DISPLAY_CMD_CLEAR,
	DISPLAY_CMD_TEXT,
	DISPLAY_CMD_BAR,
	DISPLAY_CMD_MONITOR_CTRL,
	DISPLAY_CMD_MONITOR_SHOW,
	DISPLAY_CMD_MONITOR_TIME,
	DISPLAY_CMD_MONITOR_DATE,
	DISPLAY_CMD_MONITOR_STATS,
	DISPLAY_CMD_NOTIFY,
	DISPLAY_CMD_NOTIFY_CLEAR,
};

struct display_cmd {
	enum display_cmd_type type;
	uint8_t page;
	uint8_t grid;
	uint16_t mask;
	uint8_t text_len;
	char text[DISPLAY_TEXT_MAX];
	bool monitor_enabled;
	bool monitor_set_page;
	bool monitor_show_now;
	uint8_t hour;
	uint8_t minute;
	uint8_t second;
	uint16_t year;
	uint8_t month;
	uint8_t day;
	uint8_t cpu_percent;
	uint8_t mem_percent;
	uint8_t gpu_percent;
	uint32_t rx_bps;
	uint32_t tx_bps;
};

enum binary_rx_state {
	BINARY_RX_IDLE,
	BINARY_RX_LEN,
	BINARY_RX_BODY,
	BINARY_RX_CHECKSUM,
	BINARY_RX_DROP,
};

static struct bt_conn *current_conn;

static char line_buf[LINE_BUF_SIZE];
static uint8_t line_len;
static bool line_overflow;

static enum binary_rx_state binary_state;
static uint8_t binary_len;
static uint8_t binary_pos;
static uint8_t binary_xor;
static uint8_t binary_buf[BINARY_MAX_LEN];
static uint16_t binary_drop_remaining;

static struct k_work adv_work;
static struct k_work display_work;
K_MSGQ_DEFINE(display_cmd_msgq,
	      sizeof(struct display_cmd),
	      DISPLAY_CMD_QUEUE_DEPTH,
	      4);

static const struct bt_data ad[] = {
	BT_DATA_BYTES(BT_DATA_FLAGS, (BT_LE_AD_GENERAL | BT_LE_AD_NO_BREDR)),
	BT_DATA(BT_DATA_NAME_COMPLETE, DEVICE_NAME, DEVICE_NAME_LEN),
};

static const struct bt_data sd[] = {
	BT_DATA_BYTES(BT_DATA_UUID128_ALL, BT_UUID_NUS_VAL),
};

static void send_error(const char *code, const char *reason)
{
	char buf[48];
	int len;

	if (!current_conn) {
		return;
	}

	len = snprintk(buf, sizeof(buf), "ERR %s %s\n", code, reason);
	if (len <= 0) {
		return;
	}
	if (len >= (int)sizeof(buf)) {
		len = sizeof(buf) - 1;
	}

	(void)bt_nus_send(current_conn, buf, (uint16_t)len);
}

static bool is_space(char c)
{
	return c == ' ' || c == '\t';
}

static void skip_spaces(char **cursor)
{
	while (is_space(**cursor)) {
		(*cursor)++;
	}
}

static bool only_spaces(const char *cursor)
{
	while (*cursor != '\0') {
		if (!is_space(*cursor)) {
			return false;
		}
		cursor++;
	}
	return true;
}

static char ascii_upper(char c)
{
	if (c >= 'a' && c <= 'z') {
		return (char)(c - 'a' + 'A');
	}
	return c;
}

static bool token_eq(const char *token, size_t len, const char *expected)
{
	for (size_t i = 0; i < len; i++) {
		if (expected[i] == '\0' ||
		    ascii_upper(token[i]) != expected[i]) {
			return false;
		}
	}

	return expected[len] == '\0';
}

static int hex_value(char c)
{
	if (c >= '0' && c <= '9') {
		return c - '0';
	}
	if (c >= 'a' && c <= 'f') {
		return c - 'a' + 10;
	}
	if (c >= 'A' && c <= 'F') {
		return c - 'A' + 10;
	}
	return -1;
}

static bool parse_u32(char **cursor, uint32_t *out)
{
	char *p = *cursor;
	uint32_t value = 0;
	uint8_t base = 10;
	bool any = false;

	if (p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) {
		base = 16;
		p += 2;
	}

	for (; *p != '\0'; p++) {
		int digit = hex_value(*p);

		if (digit < 0 || digit >= base) {
			break;
		}
		if (value > (UINT32_MAX - (uint32_t)digit) / base) {
			return false;
		}
		value = value * base + (uint32_t)digit;
		any = true;
	}

	if (!any) {
		return false;
	}

	*cursor = p;
	*out = value;
	return true;
}

static bool valid_page(uint32_t page)
{
	return page < VFD_PAGE_COUNT;
}

static bool valid_grid(uint32_t grid)
{
	return grid < VFD_GRID_COUNT;
}

static void submit_display_cmd(const struct display_cmd *cmd)
{
	int rc = k_msgq_put(&display_cmd_msgq, cmd, K_NO_WAIT);

	if (rc != 0) {
		send_error("busy", "queue-full");
		return;
	}

	k_work_submit(&display_work);
}

static void enqueue_show(uint8_t page)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_SHOW,
		.page = page,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_clear(uint8_t page)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_CLEAR,
		.page = page,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_bar(uint8_t page, uint8_t grid, uint16_t mask)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_BAR,
		.page = page,
		.grid = grid,
		.mask = (uint16_t)(mask & 0x07FFu),
	};

	submit_display_cmd(&cmd);
}

static void enqueue_text(uint8_t page, uint8_t grid,
			 const char *text, size_t len)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_TEXT,
		.page = page,
		.grid = grid,
	};
	size_t max_len = VFD_GRID_COUNT - grid;

	if (len > max_len) {
		len = max_len;
	}
	if (len > sizeof(cmd.text)) {
		len = sizeof(cmd.text);
	}

	memcpy(cmd.text, text, len);
	cmd.text_len = (uint8_t)len;
	submit_display_cmd(&cmd);
}

static void enqueue_monitor_control(bool enabled, bool set_page,
				    uint8_t page, bool show_now)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_MONITOR_CTRL,
		.page = page,
		.monitor_enabled = enabled,
		.monitor_set_page = set_page,
		.monitor_show_now = show_now,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_monitor_show(void)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_MONITOR_SHOW,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_monitor_time(uint8_t hour, uint8_t minute, uint8_t second)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_MONITOR_TIME,
		.hour = hour,
		.minute = minute,
		.second = second,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_monitor_date(uint16_t year, uint8_t month, uint8_t day)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_MONITOR_DATE,
		.year = year,
		.month = month,
		.day = day,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_monitor_stats(uint8_t cpu_percent, uint8_t mem_percent,
				  uint8_t gpu_percent, uint32_t rx_bps,
				  uint32_t tx_bps)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_MONITOR_STATS,
		.cpu_percent = cpu_percent,
		.mem_percent = mem_percent,
		.gpu_percent = gpu_percent,
		.rx_bps = rx_bps,
		.tx_bps = tx_bps,
	};

	submit_display_cmd(&cmd);
}

static void enqueue_notify(const char *text, size_t len)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_NOTIFY,
	};

	if (len > sizeof(cmd.text)) {
		len = sizeof(cmd.text);
	}

	memcpy(cmd.text, text, len);
	cmd.text_len = (uint8_t)len;
	submit_display_cmd(&cmd);
}

static void enqueue_notify_clear(void)
{
	struct display_cmd cmd = {
		.type = DISPLAY_CMD_NOTIFY_CLEAR,
	};

	submit_display_cmd(&cmd);
}

static bool parse_page_arg(char **cursor, uint8_t *page)
{
	uint32_t value;

	skip_spaces(cursor);
	if (!parse_u32(cursor, &value)) {
		send_error("parse", "missing-page");
		return false;
	}
	if (!valid_page(value)) {
		send_error("range", "page");
		return false;
	}

	*page = (uint8_t)value;
	return true;
}

static bool parse_grid_arg(char **cursor, uint8_t *grid)
{
	uint32_t value;

	skip_spaces(cursor);
	if (!parse_u32(cursor, &value)) {
		send_error("parse", "missing-grid");
		return false;
	}
	if (!valid_grid(value)) {
		send_error("range", "grid");
		return false;
	}

	*grid = (uint8_t)value;
	return true;
}

static bool parse_token_arg(char **cursor, const char **token, size_t *len,
			    const char *missing_reason)
{
	char *p;

	skip_spaces(cursor);
	p = *cursor;
	if (*p == '\0') {
		send_error("parse", missing_reason);
		return false;
	}

	*token = p;
	while (*p != '\0' && !is_space(*p)) {
		p++;
	}
	*len = (size_t)(p - *token);
	*cursor = p;
	return true;
}

static bool parse_monitor_page_arg(char **cursor, uint8_t *page)
{
	uint32_t value;

	skip_spaces(cursor);
	if (!parse_u32(cursor, &value)) {
		send_error("parse", "missing-page");
		return false;
	}
	if (value > UINT8_MAX ||
	    !monitor_display_valid_page((uint8_t)value)) {
		send_error("range", "page");
		return false;
	}

	*page = (uint8_t)value;
	return true;
}

static bool parse_monitor_percent_arg(char **cursor, uint8_t *percent,
				      const char *missing_reason)
{
	uint32_t value;

	skip_spaces(cursor);
	if (!parse_u32(cursor, &value)) {
		send_error("parse", missing_reason);
		return false;
	}
	if (value > UINT8_MAX ||
	    !monitor_display_valid_percent((uint8_t)value)) {
		send_error("range", "percent");
		return false;
	}

	*percent = (uint8_t)value;
	return true;
}

static bool parse_rate_arg(char **cursor, uint32_t *rate,
			   const char *missing_reason)
{
	skip_spaces(cursor);
	if (!parse_u32(cursor, rate)) {
		send_error("parse", missing_reason);
		return false;
	}
	return true;
}

static bool parse_time_arg(char **cursor, uint8_t *hour,
			   uint8_t *minute, uint8_t *second)
{
	uint32_t h;
	uint32_t m;
	uint32_t s = 0u;

	skip_spaces(cursor);
	if (!parse_u32(cursor, &h) || **cursor != ':') {
		send_error("parse", "bad-time");
		return false;
	}
	(*cursor)++;
	if (!parse_u32(cursor, &m)) {
		send_error("parse", "bad-time");
		return false;
	}
	if (**cursor == ':') {
		(*cursor)++;
		if (!parse_u32(cursor, &s)) {
			send_error("parse", "bad-time");
			return false;
		}
	}

	if (h >= 24u || m >= 60u || s >= 60u) {
		send_error("range", "time");
		return false;
	}

	*hour = (uint8_t)h;
	*minute = (uint8_t)m;
	*second = (uint8_t)s;
	return true;
}

static bool parse_date_arg(char **cursor, uint16_t *year,
			   uint8_t *month, uint8_t *day)
{
	char *p;
	uint32_t y;
	uint32_t m;
	uint32_t d;

	skip_spaces(cursor);
	p = *cursor;

	if (strlen(p) < 10u || p[4] != '-' || p[7] != '-') {
		send_error("parse", "bad-date");
		return false;
	}
	for (uint8_t i = 0u; i < 10u; i++) {
		if (i == 4u || i == 7u) {
			continue;
		}
		if (p[i] < '0' || p[i] > '9') {
			send_error("parse", "bad-date");
			return false;
		}
	}

	y = (uint32_t)(p[0] - '0') * 1000u +
	    (uint32_t)(p[1] - '0') * 100u +
	    (uint32_t)(p[2] - '0') * 10u +
	    (uint32_t)(p[3] - '0');
	m = (uint32_t)(p[5] - '0') * 10u +
	    (uint32_t)(p[6] - '0');
	d = (uint32_t)(p[8] - '0') * 10u +
	    (uint32_t)(p[9] - '0');

	*cursor = p + 10;
	if (y > UINT16_MAX || m > UINT8_MAX || d > UINT8_MAX ||
	    !monitor_display_valid_date((uint16_t)y, (uint8_t)m, (uint8_t)d)) {
		send_error("range", "date");
		return false;
	}

	*year = (uint16_t)y;
	*month = (uint8_t)m;
	*day = (uint8_t)d;
	return true;
}

static void parse_text_line(char *line)
{
	char *p = line;
	const char *token;
	size_t token_len;
	uint8_t page;
	uint8_t grid;
	uint8_t hour;
	uint8_t minute;
	uint8_t second;
	uint16_t year;
	uint8_t month;
	uint8_t day;
	uint8_t cpu_percent;
	uint8_t mem_percent;
	uint8_t gpu_percent;
	uint32_t mask;
	uint32_t rx_bps;
	uint32_t tx_bps;

	skip_spaces(&p);
	if (*p == '\0') {
		return;
	}

	token = p;
	while (*p != '\0' && !is_space(*p)) {
		p++;
	}
	token_len = (size_t)(p - token);

	if (token_eq(token, token_len, "SHOW")) {
		if (!parse_page_arg(&p, &page)) {
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_show(page);
		return;
	}

	if (token_eq(token, token_len, "CLR")) {
		if (!parse_page_arg(&p, &page)) {
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_clear(page);
		return;
	}

	if (token_eq(token, token_len, "BAR")) {
		if (!parse_page_arg(&p, &page) ||
		    !parse_grid_arg(&p, &grid)) {
			return;
		}
		skip_spaces(&p);
		if (!parse_u32(&p, &mask)) {
			send_error("parse", "missing-mask");
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_bar(page, grid, (uint16_t)mask);
		return;
	}

	if (token_eq(token, token_len, "TEXT")) {
		if (!parse_page_arg(&p, &page) ||
		    !parse_grid_arg(&p, &grid)) {
			return;
		}
		skip_spaces(&p);
		enqueue_text(page, grid, p, strlen(p));
		return;
	}

	if (token_eq(token, token_len, "NOTIFY")) {
		const char *subtoken;
		size_t subtoken_len;
		char *after_subtoken;

		skip_spaces(&p);
		if (*p == '\0') {
			send_error("parse", "missing-notify-text");
			return;
		}

		subtoken = p;
		after_subtoken = p;
		while (*after_subtoken != '\0' && !is_space(*after_subtoken)) {
			after_subtoken++;
		}
		subtoken_len = (size_t)(after_subtoken - subtoken);

		if (token_eq(subtoken, subtoken_len, "CLR")) {
			char *tail = after_subtoken;

			skip_spaces(&tail);
			if (only_spaces(tail)) {
				enqueue_notify_clear();
				return;
			}
		}

		enqueue_notify(p, strlen(p));
		return;
	}

	if (token_eq(token, token_len, "MON")) {
		const char *subtoken;
		size_t subtoken_len;

		if (!parse_token_arg(&p, &subtoken, &subtoken_len,
				     "missing-monitor-op")) {
			return;
		}

		if (token_eq(subtoken, subtoken_len, "ON")) {
			bool set_page = false;

			skip_spaces(&p);
			if (*p != '\0') {
				if (!parse_monitor_page_arg(&p, &page)) {
					return;
				}
				set_page = true;
				skip_spaces(&p);
			}
			if (!only_spaces(p)) {
				send_error("parse", "trailing-data");
				return;
			}
			enqueue_monitor_control(true, set_page, page, false);
			return;
		}

		if (token_eq(subtoken, subtoken_len, "OFF")) {
			skip_spaces(&p);
			if (!only_spaces(p)) {
				send_error("parse", "trailing-data");
				return;
			}
			enqueue_monitor_control(false, false, 0u, false);
			return;
		}

		if (token_eq(subtoken, subtoken_len, "SHOW")) {
			skip_spaces(&p);
			if (!only_spaces(p)) {
				send_error("parse", "trailing-data");
				return;
			}
			enqueue_monitor_show();
			return;
		}

		send_error("parse", "unknown-monitor-op");
		return;
	}

	if (token_eq(token, token_len, "TIME")) {
		if (!parse_time_arg(&p, &hour, &minute, &second)) {
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_monitor_time(hour, minute, second);
		return;
	}

	if (token_eq(token, token_len, "DATE")) {
		if (!parse_date_arg(&p, &year, &month, &day)) {
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_monitor_date(year, month, day);
		return;
	}

	if (token_eq(token, token_len, "STAT")) {
		if (!parse_monitor_percent_arg(&p, &cpu_percent, "missing-cpu") ||
		    !parse_monitor_percent_arg(&p, &mem_percent, "missing-mem") ||
		    !parse_monitor_percent_arg(&p, &gpu_percent, "missing-gpu") ||
		    !parse_rate_arg(&p, &rx_bps, "missing-rx") ||
		    !parse_rate_arg(&p, &tx_bps, "missing-tx")) {
			return;
		}
		skip_spaces(&p);
		if (!only_spaces(p)) {
			send_error("parse", "trailing-data");
			return;
		}
		enqueue_monitor_stats(cpu_percent, mem_percent, gpu_percent,
				      rx_bps, tx_bps);
		return;
	}

	send_error("parse", "unknown-command");
}

static uint32_t get_u32_le(const uint8_t *p)
{
	return (uint32_t)p[0] |
	       ((uint32_t)p[1] << 8) |
	       ((uint32_t)p[2] << 16) |
	       ((uint32_t)p[3] << 24);
}

static void handle_binary_frame(void)
{
	uint8_t op;
	const uint8_t *payload;
	uint8_t payload_len;

	if (binary_len == 0u) {
		send_error("parse", "bad-length");
		return;
	}

	op = binary_buf[0];
	payload = &binary_buf[1];
	payload_len = binary_len - 1u;

	switch (op) {
	case 0x01: /* SHOW: [page] */
		if (payload_len != 1u) {
			send_error("parse", "bad-length");
			return;
		}
		if (!valid_page(payload[0])) {
			send_error("range", "page");
			return;
		}
		enqueue_show(payload[0]);
		break;
	case 0x02: /* CLR: [page] */
		if (payload_len != 1u) {
			send_error("parse", "bad-length");
			return;
		}
		if (!valid_page(payload[0])) {
			send_error("range", "page");
			return;
		}
		enqueue_clear(payload[0]);
		break;
	case 0x03: /* TEXT: [page, grid, bytes...] */
		if (payload_len < 2u) {
			send_error("parse", "bad-length");
			return;
		}
		if (!valid_page(payload[0])) {
			send_error("range", "page");
			return;
		}
		if (!valid_grid(payload[1])) {
			send_error("range", "grid");
			return;
		}
		enqueue_text(payload[0], payload[1],
			     (const char *)&payload[2], payload_len - 2u);
		break;
	case 0x04: /* BAR: [page, grid, mask_lsb, mask_msb] */
		if (payload_len != 4u) {
			send_error("parse", "bad-length");
			return;
		}
		if (!valid_page(payload[0])) {
			send_error("range", "page");
			return;
		}
		if (!valid_grid(payload[1])) {
			send_error("range", "grid");
			return;
		}
		enqueue_bar(payload[0], payload[1],
			    (uint16_t)payload[2] |
			    ((uint16_t)payload[3] << 8));
		break;
	case 0x10: /* MON_CTRL: [flags, page] */
		if (payload_len != 2u) {
			send_error("parse", "bad-length");
			return;
		}
		if ((payload[0] & (uint8_t)~0x03u) != 0u) {
			send_error("range", "flags");
			return;
		}
		if (!monitor_display_valid_page(payload[1])) {
			send_error("range", "page");
			return;
		}
		enqueue_monitor_control((payload[0] & 0x01u) != 0u,
					true,
					payload[1],
					(payload[0] & 0x02u) != 0u);
		break;
	case 0x11: /* MON_TIME: [hour, minute, second] */
		if (payload_len != 3u) {
			send_error("parse", "bad-length");
			return;
		}
		if (payload[0] >= 24u || payload[1] >= 60u ||
		    payload[2] >= 60u) {
			send_error("range", "time");
			return;
		}
		enqueue_monitor_time(payload[0], payload[1], payload[2]);
		break;
	case 0x12: /* MON_STATS: [cpu, mem, gpu, rx_u32_le, tx_u32_le] */
		if (payload_len != 11u) {
			send_error("parse", "bad-length");
			return;
		}
		if (!monitor_display_valid_percent(payload[0]) ||
		    !monitor_display_valid_percent(payload[1]) ||
		    !monitor_display_valid_percent(payload[2])) {
			send_error("range", "percent");
			return;
		}
		enqueue_monitor_stats(payload[0], payload[1], payload[2],
				      get_u32_le(&payload[3]),
				      get_u32_le(&payload[7]));
		break;
	case 0x13: { /* MON_DATE: [year_u16_le, month, day] */
		uint16_t frame_year;

		if (payload_len != 4u) {
			send_error("parse", "bad-length");
			return;
		}
		frame_year = (uint16_t)payload[0] |
			     ((uint16_t)payload[1] << 8);
		if (!monitor_display_valid_date(frame_year, payload[2], payload[3])) {
			send_error("range", "date");
			return;
		}
		enqueue_monitor_date(frame_year, payload[2], payload[3]);
		break;
	}
	case 0x20: /* NOTIFY: [bytes...] */
		if (payload_len == 0u) {
			send_error("parse", "bad-length");
			return;
		}
		enqueue_notify((const char *)payload, payload_len);
		break;
	case 0x21: /* NOTIFY_CLEAR: [] */
		if (payload_len != 0u) {
			send_error("parse", "bad-length");
			return;
		}
		enqueue_notify_clear();
		break;
	default:
		send_error("parse", "bad-opcode");
		break;
	}
}

static void process_binary_byte(uint8_t byte)
{
	switch (binary_state) {
	case BINARY_RX_LEN:
		binary_len = byte;
		binary_pos = 0u;
		binary_xor = byte;
		if (binary_len == 0u) {
			send_error("parse", "bad-length");
			binary_drop_remaining = 1u;
			binary_state = BINARY_RX_DROP;
		} else if (binary_len > BINARY_MAX_LEN) {
			send_error("overflow", "frame-too-long");
			binary_drop_remaining = (uint16_t)binary_len + 1u;
			binary_state = BINARY_RX_DROP;
		} else {
			binary_state = BINARY_RX_BODY;
		}
		break;
	case BINARY_RX_BODY:
		binary_buf[binary_pos++] = byte;
		binary_xor ^= byte;
		if (binary_pos == binary_len) {
			binary_state = BINARY_RX_CHECKSUM;
		}
		break;
	case BINARY_RX_CHECKSUM:
		if (byte != binary_xor) {
			send_error("checksum", "bad-checksum");
		} else {
			handle_binary_frame();
		}
		binary_state = BINARY_RX_IDLE;
		break;
	case BINARY_RX_DROP:
		if (binary_drop_remaining > 0u) {
			binary_drop_remaining--;
		}
		if (binary_drop_remaining == 0u) {
			binary_state = BINARY_RX_IDLE;
		}
		break;
	case BINARY_RX_IDLE:
	default:
		binary_state = BINARY_RX_IDLE;
		break;
	}
}

static void process_text_byte(uint8_t byte)
{
	if (line_overflow) {
		if (byte == '\n') {
			line_len = 0u;
			line_overflow = false;
		}
		return;
	}

	if (byte == '\r') {
		return;
	}

	if (byte == '\n') {
		line_buf[line_len] = '\0';
		parse_text_line(line_buf);
		line_len = 0u;
		return;
	}

	if (byte == '\t') {
		byte = ' ';
	}

	if (byte < 0x20u) {
		send_error("parse", "bad-char");
		line_len = 0u;
		return;
	}

	if (line_len >= (LINE_BUF_SIZE - 1u)) {
		send_error("overflow", "line-too-long");
		line_len = 0u;
		line_overflow = true;
		return;
	}

	line_buf[line_len++] = (char)byte;
}

static void process_rx_byte(uint8_t byte)
{
	if (binary_state != BINARY_RX_IDLE) {
		process_binary_byte(byte);
		return;
	}

	if (!line_overflow && line_len == 0u && byte == BINARY_MAGIC) {
		binary_state = BINARY_RX_LEN;
		return;
	}

	process_text_byte(byte);
}

static void display_work_handler(struct k_work *work)
{
	struct display_cmd cmd;

	ARG_UNUSED(work);

	while (k_msgq_get(&display_cmd_msgq, &cmd, K_NO_WAIT) == 0) {
		switch (cmd.type) {
		case DISPLAY_CMD_SHOW:
			vfd_page_show(cmd.page);
			break;
		case DISPLAY_CMD_CLEAR:
			vfd_page_clear(cmd.page);
			monitor_display_invalidate_page(cmd.page);
			break;
		case DISPLAY_CMD_TEXT:
			for (uint8_t i = 0u; i < cmd.text_len; i++) {
				vfd_putc(cmd.page, cmd.grid + i, cmd.text[i]);
			}
			break;
		case DISPLAY_CMD_BAR:
			vfd_bar_set(cmd.page, cmd.grid, cmd.mask);
			break;
		case DISPLAY_CMD_MONITOR_CTRL:
			monitor_display_control(cmd.monitor_enabled,
						cmd.monitor_set_page,
						cmd.page,
						cmd.monitor_show_now);
			break;
		case DISPLAY_CMD_MONITOR_SHOW:
			monitor_display_show();
			break;
		case DISPLAY_CMD_MONITOR_TIME:
			monitor_display_set_time(cmd.hour, cmd.minute, cmd.second);
			break;
		case DISPLAY_CMD_MONITOR_DATE:
			monitor_display_set_date(cmd.year, cmd.month, cmd.day);
			break;
		case DISPLAY_CMD_MONITOR_STATS:
			monitor_display_set_stats(cmd.cpu_percent,
						  cmd.mem_percent,
						  cmd.gpu_percent,
						  cmd.rx_bps,
						  cmd.tx_bps);
			break;
		case DISPLAY_CMD_NOTIFY:
			codex_notify_display_show(cmd.text, cmd.text_len);
			break;
		case DISPLAY_CMD_NOTIFY_CLEAR:
			(void)codex_notify_display_clear();
			break;
		default:
			send_error("parse", "bad-command");
			break;
		}
	}
}

static void start_advertising(void)
{
	int err = bt_le_adv_start(BT_LE_ADV_CONN_FAST_2,
				  ad, ARRAY_SIZE(ad),
				  sd, ARRAY_SIZE(sd));
	if (err) {
		printk("[BLE] adv start failed err=%d\n", err);
		return;
	}
	printk("[BLE] advertising as \"%s\"\n", DEVICE_NAME);
}

static void adv_work_handler(struct k_work *work)
{
	ARG_UNUSED(work);

	start_advertising();
}

static void advertising_start(void)
{
	k_work_submit(&adv_work);
}

static void connected(struct bt_conn *conn, uint8_t err)
{
	if (err) {
		printk("[BLE] connection failed err=%u\n", err);
		return;
	}
	current_conn = bt_conn_ref(conn);
	printk("[BLE] connected\n");
}

static void disconnected(struct bt_conn *conn, uint8_t reason)
{
	ARG_UNUSED(conn);
	printk("[BLE] disconnected reason=%u\n", reason);
	if (current_conn) {
		bt_conn_unref(current_conn);
		current_conn = NULL;
	}
}

static void recycled(void)
{
	/* The host still owns the connection object during disconnected().
	 * Restart connectable advertising only after that object returns to
	 * the pool, otherwise CONFIG_BT_MAX_CONN=1 can make adv start fail.
	 */
	advertising_start();
}

BT_CONN_CB_DEFINE(conn_callbacks) = {
	.connected = connected,
	.disconnected = disconnected,
	.recycled = recycled,
};

static void on_nus_received(struct bt_conn *conn,
			    const uint8_t *data, uint16_t len)
{
	ARG_UNUSED(conn);

	for (uint16_t i = 0; i < len; i++) {
		process_rx_byte(data[i]);
	}
}

static struct bt_nus_cb nus_cb = {
	.received = on_nus_received,
};

int ble_init(void)
{
	int err = bt_enable(NULL);
	if (err) {
		printk("[BLE] bt_enable failed err=%d\n", err);
		return err;
	}

	k_work_init(&display_work, display_work_handler);
	k_work_init(&adv_work, adv_work_handler);

	err = bt_nus_init(&nus_cb);
	if (err) {
		printk("[BLE] bt_nus_init failed err=%d\n", err);
		return err;
	}

	printk("[BLE] stack ready\n");
	return 0;
}

void ble_start(void)
{
	advertising_start();
}

int ble_send(const uint8_t *data, uint16_t len)
{
	if (!current_conn) {
		return -ENOTCONN;
	}
	return bt_nus_send(current_conn, data, len);
}
