#include "serial_stream.h"
#include "glove_identity.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdio.h>

#define SERIAL_QUEUE_FRAMES 32
static QueueHandle_t s_frames;
static volatile bool s_enabled = true;
static unsigned s_dropped;
static const char *TAG = "serial_stream";

static void output_frame(const imu_frame_t *frame)
{
    /* EspCollector accepts exactly 71 fields: timestamp, hand and 69 integers.
       DATA uses the actual common scheduled grid. Original read timestamps and
       validity bits are retained separately, never repaired or normalized. */
    char output[896];
    int count = snprintf(output, sizeof(output), "[DATA]%" PRId64 ",%s",
                         frame->scheduled_us / 1000, GLOVE_HAND_NAME);
    if (count < 0 || (size_t)count >= sizeof(output)) return;
    size_t used = (size_t)count;
    uint16_t valid = 0;
    for (int index = 0; index < IMU_TOTAL_CHANNELS; ++index) {
        const imu_channel_data_t *c = &frame->channel[index];
        if (c->valid) valid |= (uint16_t)(1u << index);
        count = snprintf(output+used, sizeof(output)-used, ",%d,%d,%d,%d,%d,%d",
                         c->ax, c->ay, c->az, c->gx, c->gy, c->gz);
        if (count < 0 || (size_t)count >= sizeof(output)-used) return;
        used += (size_t)count;
    }
    const imu_channel_data_t *c = &frame->channel[IMU_ICM20948_INDEX];
    count = snprintf(output+used, sizeof(output)-used,
        ",%d,%d,%d\n[FRAME_META]%s,%" PRIu32 ",%" PRId64 ",%" PRId64 ",%" PRId64 ",%d,%u,%u,%u\n",
        c->mx, c->my, c->mz, GLOVE_HAND_NAME, frame->sequence,
        frame->source_us, frame->aligned_us, frame->scheduled_us,
        frame->sync_valid, valid, c->has_mag, s_dropped);
    if (count < 0 || (size_t)count >= sizeof(output)-used) return;
    used += (size_t)count;
    /* One low-priority serialized write avoids logs inside a measurement row.
       Never perform UART I/O in the acquisition task or ESP-NOW callback. */
    flockfile(stdout);
    fwrite(output, 1, used, stdout);
    fflush(stdout);
    funlockfile(stdout);
}

static void stream_task(void *unused)
{
    (void)unused;
    imu_frame_t frame;
    ESP_LOGI(TAG, "SERIAL_READY hand=%s baud=921600 format=DATA71 hz=50 timestamp=scheduled_common_ms", GLOVE_HAND_NAME);
    for (;;) {
        if (xQueueReceive(s_frames, &frame, portMAX_DELAY) == pdTRUE && s_enabled) output_frame(&frame);
    }
}

esp_err_t serial_stream_init(void)
{
    if (s_frames) return ESP_OK;
    s_frames = xQueueCreate(SERIAL_QUEUE_FRAMES, sizeof(imu_frame_t));
    if (!s_frames) return ESP_ERR_NO_MEM;
    if (xTaskCreate(stream_task, "serial_stream", 4096, NULL, 3, NULL) != pdPASS) {
        vQueueDelete(s_frames); s_frames = NULL; return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void serial_stream_push(const imu_frame_t *frame)
{
    if (!s_enabled || !s_frames || !frame->sync_valid || frame->scheduled_us < 0) return;
    if (xQueueSend(s_frames, frame, 0) != pdTRUE) {
        ++s_dropped;
        if (s_dropped == 1 || s_dropped % 50 == 0)
            ESP_LOGW(TAG, "SERIAL_OVERRUN dropped=%u; sampling continues", s_dropped);
    }
}

void serial_stream_enable(bool enabled)
{
    s_enabled = enabled;
    ESP_LOGI(TAG, "SERIAL_STREAM %s hand=%s dropped=%u", enabled ? "on" : "off", GLOVE_HAND_NAME, s_dropped);
}
