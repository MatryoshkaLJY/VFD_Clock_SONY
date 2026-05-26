/*
 * BMI270 IMU module — init, periodic telemetry, any-motion tap detection.
 */

#ifndef IMU_H
#define IMU_H

#include <stdint.h>

int imu_init(void);
int imu_get_temperature_c10(int16_t *out);

#endif
