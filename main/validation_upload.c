#include "validation_upload.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cJSON.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "http_transport.h"

static void put_le(uint8_t *dest, uint64_t value, size_t bytes)
{
    for (size_t i = 0; i < bytes; ++i) {
        dest[i] = (uint8_t)value;
        value >>= 8;
    }
}

void glove_gim1_finish_header(uint8_t *packet, const char *session, int64_t stop_us,
                              const uint32_t first[2], const uint32_t last[2])
{
    memcpy(packet, "GIF1", 4);
    memcpy(packet + 4, session, 16);
    put_le(packet + 20, stop_us, 8);
    put_le(packet + 28, first[0], 4);
    put_le(packet + 32, last[0], 4);
    put_le(packet + 36, first[1], 4);
    put_le(packet + 40, last[1], 4);
}

size_t glove_gim1_encode(uint8_t *packet, bool right, const imu_frame_t *frames,
                         size_t count, const char *session)
{
    const char *device = right ? "glove-right-test-001" : "glove-left-test-001";
    size_t session_len = strlen(session);
    size_t device_len = strlen(device);
    size_t length = 12 + session_len + device_len + count * GLOVE_GIM1_FRAME_BYTES;
    memset(packet, 0, length);
    memcpy(packet, "GIM1", 4);
    packet[4] = 1;
    packet[5] = right;
    packet[6] = session_len;
    packet[7] = device_len;
    put_le(packet + 8, count, 2);
    memcpy(packet + 12, session, session_len);
    memcpy(packet + 12 + session_len, device, device_len);
    uint8_t *dest = packet + 12 + session_len + device_len;
    for (size_t i = 0; i < count; ++i, dest += GLOVE_GIM1_FRAME_BYTES) {
        const imu_frame_t *frame = &frames[i];
        put_le(dest, frame->sequence, 4);
        put_le(dest + 4, frame->source_us, 8);
        put_le(dest + 12, frame->aligned_us, 8);
        put_le(dest + 20, frame->scheduled_us >= 0 ? frame->scheduled_us : 0, 8);
        put_le(dest + 28, frame->sync_valid, 2);
        uint16_t valid = 0;
        for (int ch = 0; ch < IMU_TOTAL_CHANNELS; ++ch) {
            if (frame->channel[ch].valid) valid |= 1u << ch;
        }
        put_le(dest + 30, valid, 2);
        const imu_channel_data_t *dorsal = &frame->channel[IMU_ICM20948_INDEX];
        put_le(dest + 32, dorsal->has_mag ? 1u << IMU_ICM20948_INDEX : 0, 2);
        uint8_t *values = dest + 36;
        for (int ch = 0; ch < IMU_TOTAL_CHANNELS; ++ch) {
            const imu_channel_data_t *c = &frame->channel[ch];
            const int16_t axes[] = {c->ax, c->ay, c->az, c->gx, c->gy, c->gz};
            for (size_t axis = 0; axis < sizeof(axes) / sizeof(*axes); ++axis, values += 2)
                put_le(values, (uint16_t)axes[axis], 2);
        }
        put_le(values, (uint16_t)dorsal->mx, 2);
        put_le(values + 2, (uint16_t)dorsal->my, 2);
        put_le(values + 4, (uint16_t)dorsal->mz, 2);
    }
    return length;
}

static esp_err_t request(const char *path, const void *body, size_t length, const char *type,
                         const char *session, cJSON **reply, int64_t *ack_rx_us)
{
    char short_response[512];
    const bool finish = strcmp(path, "/finish") == 0;
    const size_t response_size = finish ? 8192 : sizeof(short_response);
    char *response = finish ? heap_caps_malloc(response_size, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT) : short_response;
    if (!response) return ESP_ERR_NO_MEM;
    int status = 0;
    esp_err_t err = glove_http_validation_post(path, body, length, type, response, response_size, &status);
    if (ack_rx_us) *ack_rx_us = esp_timer_get_time();
    if (err == ESP_OK) *reply = cJSON_Parse(response);
    if (finish) free(response);
    if (err != ESP_OK) {
        ESP_LOGW("validation_upload", "%s HTTP%d %s", path, status, esp_err_to_name(err));
        return err;
    }
    const cJSON *returned = cJSON_GetObjectItemCaseSensitive(*reply, "session");
    if (!cJSON_IsString(returned) || strcmp(session, returned->valuestring) != 0) {
        cJSON_Delete(*reply);
        return ESP_ERR_INVALID_RESPONSE;
    }
    return ESP_OK;
}

esp_err_t glove_validation_send_frames(const char *session, const imu_frame_t *left, size_t left_count,
                                       const imu_frame_t *right, size_t right_count)
{
    uint8_t packet[2 * (GLOVE_GIM1_MAX_HEADER_BYTES +
                        GLOVE_VALIDATION_BATCH_FRAMES * GLOVE_GIM1_FRAME_BYTES)];
    size_t length = 0;
    if (left_count) length += glove_gim1_encode(packet, false, left, left_count, session);
    if (right_count) length += glove_gim1_encode(packet + length, true, right, right_count, session);
    cJSON *reply;
    esp_err_t err = request("/frames", packet, length, "application/octet-stream", session, &reply, NULL);
    if (err == ESP_OK) {
        const cJSON *l = cJSON_GetObjectItemCaseSensitive(reply, "left_count");
        const cJSON *r = cJSON_GetObjectItemCaseSensitive(reply, "right_count");
        if (!cJSON_IsNumber(l) || !cJSON_IsNumber(r) ||
            l->valuedouble != left_count || r->valuedouble != right_count) err = ESP_ERR_INVALID_RESPONSE;
        cJSON_Delete(reply);
    }
    return err;
}

esp_err_t glove_validation_send_stop(const char *session, int64_t left_stop_us,
                                     int64_t *ack_rx_us, uint64_t *server_stop_rx_us)
{
    char body[96];
    int length = snprintf(body, sizeof(body), "{\"session\":\"%s\",\"left_stop_us\":%" PRId64 "}",
                          session, left_stop_us);
    cJSON *reply;
    esp_err_t err = request("/stop", body, length, "application/json", session, &reply, ack_rx_us);
    if (err == ESP_OK) {
        const cJSON *stamp = cJSON_GetObjectItemCaseSensitive(reply, "server_stop_rx_us");
        if (cJSON_IsString(stamp)) {
            char *end;
            *server_stop_rx_us = strtoull(stamp->valuestring, &end, 10);
            if (!*server_stop_rx_us || *end) err = ESP_ERR_INVALID_RESPONSE;
        } else err = ESP_ERR_INVALID_RESPONSE;
        cJSON_Delete(reply);
    }
    return err;
}

esp_err_t glove_validation_finish(const char *session, const uint32_t first[2],
                                  const uint32_t last[2], const char *capture_error,
                                  int64_t *ack_rx_us)
{
    cJSON *body = cJSON_CreateObject();
    if (!body) return ESP_ERR_NO_MEM;
    cJSON_AddStringToObject(body, "session", session);
    cJSON_AddNumberToObject(body, "left_first_seq", first[0]);
    cJSON_AddNumberToObject(body, "left_last_seq", last[0]);
    cJSON_AddNumberToObject(body, "right_first_seq", first[1]);
    cJSON_AddNumberToObject(body, "right_last_seq", last[1]);
    if (capture_error) cJSON_AddStringToObject(body, "capture_error", capture_error);
    char *payload = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);
    if (!payload) return ESP_ERR_NO_MEM;
    cJSON *reply;
    esp_err_t err = request("/finish", payload, strlen(payload), "application/json", session, &reply, ack_rx_us);
    cJSON_free(payload);
    if (err == ESP_OK) {
        const cJSON *status = cJSON_GetObjectItemCaseSensitive(reply, "status");
        if (!cJSON_IsString(status)) err = ESP_ERR_INVALID_RESPONSE;
        else if (!strcmp(status->valuestring, "incomplete")) err = ESP_ERR_NOT_FINISHED;
        else if (strcmp(status->valuestring, "complete")) err = ESP_ERR_INVALID_RESPONSE;
        cJSON_Delete(reply);
    }
    return err;
}
