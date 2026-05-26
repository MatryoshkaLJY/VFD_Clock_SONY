/*
 * buttons.c -- GPIO key input (P0.23 / P0.24), active-low with pull-up.
 *
 * Design:
 *   - ISR on both edges submits a single system-work item.
 *   - Work handler debounces (50 ms) and runs a state machine per key.
 *   - Hold detection uses a k_work_delayable per key (700 ms).
 *   - key1 short release toggles between chart page 0 and monitor page.
 *   - key2 short release opens the scrolling character-test page.
 *   - Other events remain printk-only diagnostics.
 */

#include "buttons.h"
#include "char_test_display.h"
#include "codex_notify_display.h"
#include "monitor_display.h"
#include "vfd.h"

#include <zephyr/kernel.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/device.h>

#define DEBOUNCE_MS  50
#define HOLD_MS     700

enum btn_state {
	BTN_IDLE,
	BTN_PRESSED,
	BTN_HELD,
};

struct btn_ctx {
	const struct gpio_dt_spec *spec;
	bool stable_pressed;
	int64_t last_transition_ms;
	enum btn_state state;
	const char *name;
	struct k_work_delayable hold_work;
};

static const struct gpio_dt_spec key1_spec =
	GPIO_DT_SPEC_GET(DT_NODELABEL(key1), gpios);
static const struct gpio_dt_spec key2_spec =
	GPIO_DT_SPEC_GET(DT_NODELABEL(key2), gpios);

static struct btn_ctx key1_ctx = { .spec = &key1_spec, .name = "key1" };
static struct btn_ctx key2_ctx = { .spec = &key2_spec, .name = "key2" };

static struct k_work btn_work;

static void update_button(struct btn_ctx *ctx)
{
	bool raw_pressed = (gpio_pin_get_dt(ctx->spec) != 0);
	int64_t now = k_uptime_get();

	if (raw_pressed == ctx->stable_pressed) {
		return;
	}

	if ((now - ctx->last_transition_ms) < DEBOUNCE_MS) {
		return;
	}

	ctx->stable_pressed = raw_pressed;
	ctx->last_transition_ms = now;

	if (raw_pressed) {
		ctx->state = BTN_PRESSED;
		printk("[BTN] %s pressed\n", ctx->name);
		k_work_reschedule(&ctx->hold_work, K_MSEC(HOLD_MS));
	} else {
		k_work_cancel_delayable(&ctx->hold_work);
		if (ctx->state == BTN_HELD) {
			printk("[BTN] %s released (held)\n", ctx->name);
		} else {
			printk("[BTN] %s released\n", ctx->name);
			if (codex_notify_display_clear()) {
				printk("[BTN] %s clear notification\n", ctx->name);
			} else if (ctx == &key1_ctx) {
				uint8_t monitor_page = monitor_display_get_page();
				uint8_t active_page = vfd_page_get_active();
				uint8_t next_page = (active_page == monitor_page) ? 0u : monitor_page;

				vfd_page_show(next_page);
				printk("[BTN] key1 show page %u\n", next_page);
			} else if (ctx == &key2_ctx) {
				char_test_display_show();
				printk("[BTN] key2 show char test page %u\n",
				       char_test_display_get_page());
			}
		}
		ctx->state = BTN_IDLE;
	}
}

static void btn_work_handler(struct k_work *work)
{
	(void)work;
	update_button(&key1_ctx);
	update_button(&key2_ctx);
}

static void hold_work_handler(struct k_work *work)
{
	struct k_work_delayable *dwork = k_work_delayable_from_work(work);
	struct btn_ctx *ctx = CONTAINER_OF(dwork, struct btn_ctx, hold_work);

	if (ctx->state == BTN_PRESSED && gpio_pin_get_dt(ctx->spec) != 0) {
		ctx->state = BTN_HELD;
		printk("[BTN] %s held\n", ctx->name);
	}
}

static void gpio_callback(const struct device *dev,
			  struct gpio_callback *cb, uint32_t pins)
{
	(void)dev;
	(void)cb;
	(void)pins;
	k_work_submit(&btn_work);
}

static struct gpio_callback btn_cb;

int buttons_init(void)
{
	int rc;

	if (!gpio_is_ready_dt(&key1_spec) || !gpio_is_ready_dt(&key2_spec)) {
		printk("[BTN] GPIO device not ready\n");
		return -ENODEV;
	}

	rc = gpio_pin_configure_dt(&key1_spec, GPIO_INPUT);
	if (rc != 0) {
		printk("[BTN] key1 configure failed: %d\n", rc);
		return rc;
	}

	rc = gpio_pin_configure_dt(&key2_spec, GPIO_INPUT);
	if (rc != 0) {
		printk("[BTN] key2 configure failed: %d\n", rc);
		return rc;
	}

	key1_ctx.stable_pressed = (gpio_pin_get_dt(&key1_spec) != 0);
	key2_ctx.stable_pressed = (gpio_pin_get_dt(&key2_spec) != 0);
	key1_ctx.last_transition_ms = 0;
	key2_ctx.last_transition_ms = 0;

	gpio_init_callback(&btn_cb, gpio_callback,
			   BIT(key1_spec.pin) | BIT(key2_spec.pin));

	rc = gpio_add_callback(key1_spec.port, &btn_cb);
	if (rc != 0) {
		printk("[BTN] callback add failed: %d\n", rc);
		return rc;
	}

	k_work_init(&btn_work, btn_work_handler);
	k_work_init_delayable(&key1_ctx.hold_work, hold_work_handler);
	k_work_init_delayable(&key2_ctx.hold_work, hold_work_handler);

	rc = gpio_pin_interrupt_configure_dt(&key1_spec, GPIO_INT_EDGE_BOTH);
	if (rc != 0) {
		printk("[BTN] key1 irq config failed: %d\n", rc);
		return rc;
	}

	rc = gpio_pin_interrupt_configure_dt(&key2_spec, GPIO_INT_EDGE_BOTH);
	if (rc != 0) {
		printk("[BTN] key2 irq config failed: %d\n", rc);
		return rc;
	}

	printk("[BTN] init ok (key1=P0.23 key2=P0.24)\n");
	return 0;
}
