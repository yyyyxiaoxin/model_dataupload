#include "imu_calibration.h"
#include "imu_calibration_coefficients.h"
#include <limits.h>

const char *imu_calibration_version(void)
{
    return IMU_CALIBRATION_VERSION;
}

bool imu_calibration_apply(int channel, const imu_channel_data_t *raw, float output[6])
{
#ifdef GLOVE_HAND_RIGHT
    return imu_calibration_apply_hand(channel, raw, output, false);
#else
    return imu_calibration_apply_hand(channel, raw, output, true);
#endif
}

bool imu_calibration_apply_hand(int channel, const imu_channel_data_t *raw,
                                float output[6], bool left)
{
    if (channel < 0 || channel >= IMU_TOTAL_CHANNELS || !raw || !raw->valid || !output) return false;
    const int hand = left ? 0 : 1;
    const float gyro_lsb = 16.4f; /* MPU6050 and ICM20948 both configured at +/-2000 dps. */
    const float a[3] = {raw->ax, raw->ay, raw->az};
    const float g[3] = {raw->gx, raw->gy, raw->gz};
    for (int axis = 0; axis < 3; ++axis) {
        output[axis] = (a[axis] - s_cal_accel_bias[hand][channel][axis]) /
                       s_cal_accel_sensitivity[hand][channel][axis] * 9.80665f;
        output[axis + 3] = (g[axis] - s_cal_gyro_bias[hand][channel][axis]) / gyro_lsb;
    }
    return true;
}

uint32_t imu_calibration_count_rails(const imu_frame_t *frame)
{
    if (!frame) return 0;
    uint32_t count = 0;
    for (int ch = 0; ch < IMU_TOTAL_CHANNELS; ++ch) {
        const imu_channel_data_t *d = &frame->channel[ch];
        if (!d->valid) continue;
        const int16_t axes[] = {d->ax, d->ay, d->az, d->gx, d->gy, d->gz,
                                d->mx, d->my, d->mz};
        const int total = ch == IMU_ICM20948_INDEX && d->has_mag ? 9 : 6;
        for (int axis = 0; axis < total; ++axis) {
            if (axes[axis] >= INT16_MAX || axes[axis] <= -INT16_MAX) ++count;
        }
    }
    return count;
}
