#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "imu_acquisition.h"

/* Acceleration in m/s^2, angular velocity in degrees/s. Raw frame is unchanged. */
bool imu_calibration_apply(int channel, const imu_channel_data_t *raw, float output[6]);
bool imu_calibration_apply_hand(int channel, const imu_channel_data_t *raw,
                                float output[6], bool left);
const char *imu_calibration_version(void);
/* Counts raw axes at the int16 rails; invalid channels and absent magnetometers are skipped. */
uint32_t imu_calibration_count_rails(const imu_frame_t *frame);
