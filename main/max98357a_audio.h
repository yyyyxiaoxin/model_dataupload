#pragma once

#include "esp_err.h"
#include <stddef.h>
#include <stdint.h>

esp_err_t max98357a_audio_init(void);
esp_err_t max98357a_play_test_tone(void);
esp_err_t max98357a_play_wav(const uint8_t *data, size_t length);
esp_err_t max98357a_stream_begin(void);
esp_err_t max98357a_stream_pcm(const int16_t *samples, size_t count);
esp_err_t max98357a_prompt_pcm(const int16_t *samples, size_t count);
void max98357a_stream_end(void);
