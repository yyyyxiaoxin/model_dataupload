#pragma once

#include <stddef.h>
#include <stdint.h>

#include "imu_acquisition.h"

#define GLOVE_GIM1_FRAME_BYTES 174
#define GLOVE_GIM1_MAX_HEADER_BYTES 48
#define GLOVE_VALIDATION_BATCH_FRAMES 20
#define GLOVE_MODEL_LIVE_BATCH_FRAMES 50
#define GLOVE_MODEL_BATCH_FRAMES 100
#define GLOVE_MODEL_FINISH_BYTES 44

size_t glove_gim1_encode(uint8_t *packet, bool right, const imu_frame_t *frames,
                         size_t count, const char *session);
void glove_gim1_finish_header(uint8_t *packet, const char *session, int64_t stop_us,
                              const uint32_t first[2], const uint32_t last[2]);
esp_err_t glove_validation_send_frames(const char *session, const imu_frame_t *left,
                                       size_t left_count, const imu_frame_t *right,
                                       size_t right_count);
esp_err_t glove_validation_send_stop(const char *session, int64_t left_stop_us,
                                     int64_t *ack_rx_us, uint64_t *server_stop_rx_us);
esp_err_t glove_validation_finish(const char *session, const uint32_t first[2],
                                  const uint32_t last[2], const char *capture_error,
                                  int64_t *ack_rx_us);
