#pragma once
#include "esp_err.h"
#include <stdint.h>

typedef struct {
    uint32_t first_pcm_ms;
    uint32_t synthesis_ms;
    uint32_t playback_ms;
    uint32_t samples;
    int64_t first_i2s_us;
} local_tts_stats_t;

esp_err_t local_tts_init(void);
esp_err_t local_tts_speak(const char *text, local_tts_stats_t *stats);

extern volatile uint8_t local_speed, local_timbre, local_dual;
esp_err_t local_tts_preview(unsigned voice, local_tts_stats_t *stats);
