#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
esp_err_t glove_http_json(const char *method, const char *path, const char *json,
                          char *response, size_t response_size, int *status);
esp_err_t glove_http_wav(const char *path, uint8_t **data, size_t *length);
esp_err_t glove_http_binary(const char *path,const uint8_t *data,size_t length,char *response,size_t response_size,int *status);
esp_err_t glove_http_validation_post(const char *path, const void *payload, size_t length,
                                     const char *content_type, char *response, size_t response_size,
                                     int *status);
esp_err_t glove_http_validation_health(void);
esp_err_t glove_http_model_capture(const char *path, const void *data, size_t length,
                                    char *response, size_t size, int timeout_ms, int *status);

#include <stdbool.h>
typedef struct {
    int64_t sent, headers, first_data, received, first_write, last_write;
    unsigned gaps;
    size_t played;
    int status;
} speech_times_t;
esp_err_t glove_speech(const char *text, char mode, uint8_t *audio, size_t *bytes, bool silent, speech_times_t *times);
