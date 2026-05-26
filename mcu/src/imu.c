/*
 * BMI270 IMU module.
 *
 * Responsibilities:
 *   1. Verify BMI270 device readiness.
 *   2. Enable accel / gyro via sensor_attr_set (ODR).
 *   3. Periodic accel/gyro telemetry via RTT (1 s).
 *   4. Hardware single / double tap detection via native BMI270 tap triggers.
 */

#include <zephyr/kernel.h>
#include <zephyr/drivers/sensor.h>
#include <zephyr/device.h>

#include "codex_notify_display.h"
#include "imu.h"
#include "monitor_display.h"
#include "vfd.h"

#include <errno.h>
#include <stdint.h>

/* --------------------------------------------------------------------------
 * Periodic telemetry
 * -------------------------------------------------------------------------- */

#define TELEMETRY_PERIOD_MS 1000

static struct k_work_delayable telemetry_work;

static __maybe_unused void telemetry_handler(struct k_work *work)
{
	const struct device *bmi = DEVICE_DT_GET(DT_NODELABEL(bmi270));
	struct sensor_value acc[3], gyro[3];
	int rc;

	if (!device_is_ready(bmi)) {
		goto reschedule;
	}

	rc = sensor_sample_fetch(bmi);
	if (rc != 0) {
		goto reschedule;
	}

	sensor_channel_get(bmi, SENSOR_CHAN_ACCEL_XYZ, acc);
	sensor_channel_get(bmi, SENSOR_CHAN_GYRO_XYZ, gyro);

	printk("[IMU] a=%d.%02d %d.%02d %d.%02d g=%d.%02d %d.%02d %d.%02d\n",
	       acc[0].val1, acc[0].val2 / 10000,
	       acc[1].val1, acc[1].val2 / 10000,
	       acc[2].val1, acc[2].val2 / 10000,
	       gyro[0].val1, gyro[0].val2 / 10000,
	       gyro[1].val1, gyro[1].val2 / 10000,
	       gyro[2].val1, gyro[2].val2 / 10000);

reschedule:
	k_work_schedule(&telemetry_work, K_MSEC(TELEMETRY_PERIOD_MS));
}

/* --------------------------------------------------------------------------
 * Hardware tap detection (native BMI270 tap trigger)
 * -------------------------------------------------------------------------- */

static void imu_tap_handler(const struct device *dev,
			    const struct sensor_trigger *trig)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(trig);
	if (codex_notify_display_clear()) {
		printk("[TAP] SINGLE TAP clear notification\n");
		return;
	}
	if (monitor_display_is_enabled() &&
	    vfd_page_get_active() == monitor_display_get_page()) {
		monitor_display_toggle_view();
		printk("[TAP] SINGLE TAP monitor view\n");
		return;
	}
	printk("[TAP] SINGLE TAP\n");
	//vfd_osd_enable(!vfd_osd_is_enabled());
}

static void imu_double_tap_handler(const struct device *dev,
				   const struct sensor_trigger *trig)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(trig);
	if (codex_notify_display_clear()) {
		printk("[TAP] DOUBLE TAP clear notification\n");
		return;
	}
	printk("[TAP] DOUBLE TAP\n");
	//vfd_osd_enable(!vfd_osd_is_enabled());
}

static int imu_tap_init(const struct device *bmi)
{
	static struct sensor_trigger tap_trig = {
		.type = SENSOR_TRIG_TAP,
		.chan = SENSOR_CHAN_ALL,
	};
	static struct sensor_trigger double_tap_trig = {
		.type = SENSOR_TRIG_DOUBLE_TAP,
		.chan = SENSOR_CHAN_ALL,
	};
	int rc;

	rc = sensor_trigger_set(bmi, &tap_trig, imu_tap_handler);
	if (rc != 0) {
		printk("[IMU] ERROR: sensor_trigger_set(TAP) failed: %d\n", rc);
		return rc;
	}
	printk("[IMU] tap trigger registered\n");

	rc = sensor_trigger_set(bmi, &double_tap_trig, imu_double_tap_handler);
	if (rc != 0) {
		printk("[IMU] ERROR: sensor_trigger_set(DOUBLE_TAP) failed: %d\n", rc);
		return rc;
	}
	printk("[IMU] double-tap trigger registered\n");
	return 0;
}

/* --------------------------------------------------------------------------
 * Public API
 * -------------------------------------------------------------------------- */

int imu_init(void)
{
	const struct device *bmi = DEVICE_DT_GET(DT_NODELABEL(bmi270));
	int rc;

	if (!device_is_ready(bmi)) {
		printk("[IMU] ERROR: bmi270 NOT ready\n");
		return -ENODEV;
	}
	printk("[IMU] bmi270 ready\n");

	/* Enable accel / gyro by setting non-zero sampling frequencies.
	 * BMI270 driver automatically sets PWR_CTRL_ACC_EN / PWR_CTRL_GYR_EN.
	 */
	struct sensor_value odr = { .val1 = 200, .val2 = 0 };
	rc = sensor_attr_set(bmi, SENSOR_CHAN_ACCEL_XYZ,
			     SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
	if (rc != 0) {
		printk("[IMU] WARN: accel ODR set failed: %d\n", rc);
	} else {
		printk("[IMU] accel enabled @ %d Hz\n", odr.val1);
	}

	odr.val1 = 200;
	rc = sensor_attr_set(bmi, SENSOR_CHAN_GYRO_XYZ,
			     SENSOR_ATTR_SAMPLING_FREQUENCY, &odr);
	if (rc != 0) {
		printk("[IMU] WARN: gyro ODR set failed: %d\n", rc);
	} else {
		printk("[IMU] gyro enabled @ %d Hz\n", odr.val1);
	}

	rc = imu_tap_init(bmi);
	if (rc != 0) {
		return rc;
	}

	// k_work_init_delayable(&telemetry_work, telemetry_handler);
	// k_work_schedule(&telemetry_work, K_MSEC(TELEMETRY_PERIOD_MS));

	return 0;
}

int imu_get_temperature_c10(int16_t *out)
{
	const struct device *bmi = DEVICE_DT_GET(DT_NODELABEL(bmi270));
	struct sensor_value temp;
	int32_t value_c10;
	int rc;

	if (out == NULL) {
		return -EINVAL;
	}

	if (!device_is_ready(bmi)) {
		return -ENODEV;
	}

	rc = sensor_sample_fetch_chan(bmi, SENSOR_CHAN_DIE_TEMP);
	if (rc != 0) {
		return rc;
	}

	rc = sensor_channel_get(bmi, SENSOR_CHAN_DIE_TEMP, &temp);
	if (rc != 0) {
		return rc;
	}

	value_c10 = temp.val1 * 10 + temp.val2 / 100000;
	if (value_c10 < INT16_MIN || value_c10 > INT16_MAX) {
		return -ERANGE;
	}

	*out = (int16_t)value_c10;
	return 0;
}
