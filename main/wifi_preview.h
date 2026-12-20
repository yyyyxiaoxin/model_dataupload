#pragma once

#include "imu_acquisition.h"

esp_err_t wifi_preview_init(void);
void wifi_preview_push(const imu_frame_t *frame);
