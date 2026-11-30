#pragma once
#include "esp_err.h"
#include "imu_acquisition.h"
#include <stdbool.h>

esp_err_t serial_stream_init(void);
void serial_stream_push(const imu_frame_t *frame);
void serial_stream_enable(bool enabled);
