/*
 * Sony VFD nRF52832 -- application entry point.
 */

#include <zephyr/kernel.h>
#include <zephyr/kernel_version.h>

#include "imu.h"
#include "chart_player.h"
#include "vfd.h"
#include "ble.h"
#include "buttons.h"
#include "monitor_display.h"
#include "char_test_display.h"
#include "codex_notify_display.h"

uint8_t vfd_page = 0;

static void print_boot_info(void)
{
	uint32_t ver = sys_kernel_version_get();

	printk("\n========================================\n");
	printk("  Sony VFD nRF52832 -- quasar chart player\n");
	printk("========================================\n");
	printk("Zephyr version: %d.%d.%d\n",
	       SYS_KERNEL_VER_MAJOR(ver),
	       SYS_KERNEL_VER_MINOR(ver),
	       SYS_KERNEL_VER_PATCHLEVEL(ver));
	printk("Build time:     %s %s\n", __DATE__, __TIME__);
	printk("Board:          %s\n", CONFIG_BOARD);
	printk("----------------------------------------\n\n");
}

int main(void)
{
	int rc;

	print_boot_info();

	rc = imu_init();
	if (rc != 0) {
		printk("[MAIN] IMU init failed: %d\n", rc);
	}

	rc = vfd_init();
	if (rc != 0) {
		printk("[MAIN] VFD init failed: %d\n", rc);
		return rc;
	}

	printk("[MAIN] Self-test: ALL ON\n");
	vfd_test_all_on();
	k_msleep(500);

	printk("[MAIN] Self-test: WIPE\n");
	vfd_wipe();
	k_msleep(200);
	vfd_scan_start();

	rc = monitor_display_init();
	if (rc != 0) {
		printk("[MAIN] Monitor display init failed (non-fatal): %d\n", rc);
	}

	rc = char_test_display_init();
	if (rc != 0) {
		printk("[MAIN] Character test display init failed (non-fatal): %d\n", rc);
	}

	rc = codex_notify_display_init();
	if (rc != 0) {
		printk("[MAIN] Codex notification display init failed (non-fatal): %d\n", rc);
	}

	/* Compose page 1: centred text "PAGE 1" across 16 GRIDs. */
	// {
	// 	static const char p1[] = "    PAGE 1     ";
	// 	for (uint8_t g = 0; g < sizeof(p1) - 1 && g < VFD_GRID_COUNT; g++) {
	// 		vfd_putc(1, g, p1[g]);
	// 	}
	// }
	// vfd_page_show(1);
	// k_msleep(500);

	/* Compose page 2: vertical bar sweep so the swap is visibly different. */
	// for (uint8_t g = 0; g < VFD_GRID_COUNT; g++) {
	// 	vfd_bar_set(2, g, (uint16_t)(1u << (g % VFD_BAR_COUNT)));
	// }
	// vfd_page_show(2);
	// k_msleep(500);

	
	chart_player_start(0);
	printk("[MAIN] Scan + chart player running\n");

	if (ble_init() == 0) {
		ble_start();
	} else {
		printk("[MAIN] BLE init failed (non-fatal)\n");
	}

	rc = buttons_init();
	if (rc != 0) {
		printk("[MAIN] Buttons init failed (non-fatal)\n");
	}

	while (1) {
		k_sleep(K_FOREVER);
	}

	return 0;
}
