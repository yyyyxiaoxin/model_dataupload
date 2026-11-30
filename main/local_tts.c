#include "local_tts.h"
#include "max98357a_audio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <string.h>

#ifndef GLOVE_HAND_RIGHT
#include "esp_partition.h"
#include "esp_tts.h"
#include "esp_tts_voice_template.h"

static const char *TAG = "local_tts";
static esp_tts_handle_t s_tts;
static esp_tts_voice_t *s_voice;
static esp_partition_mmap_handle_t s_mapping;

esp_err_t local_tts_init(void)
{
    if (s_tts) return ESP_OK;
    const esp_partition_t *part = esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
                                                        ESP_PARTITION_SUBTYPE_DATA_FAT, "voice_data");
    if (!part) return ESP_ERR_NOT_FOUND;
    const void *data = NULL;
    esp_err_t err = esp_partition_mmap(part, 0, part->size, ESP_PARTITION_MMAP_DATA, &data, &s_mapping);
    if (err != ESP_OK) return err;
    s_voice = esp_tts_voice_set_init(&esp_tts_voice_template, (void *)data);
    if (!s_voice) { esp_partition_munmap(s_mapping); return ESP_FAIL; }
    s_tts = esp_tts_create(s_voice);
    if (!s_tts) { esp_tts_voice_set_free(s_voice); s_voice = NULL; esp_partition_munmap(s_mapping); return ESP_ERR_NO_MEM; }
    ESP_LOGI(TAG, "TTS_READY backend=esp32_esp_tts voice=xiaoxin_small PCM16LE/16000/mono");
    return ESP_OK;
}

esp_err_t local_tts_speak(const char *text, local_tts_stats_t *stats)
{
    if (!text || !text[0] || strlen(text) > 720 || !stats) return ESP_ERR_INVALID_ARG;
    memset(stats, 0, sizeof(*stats));
    esp_err_t err = local_tts_init();
    if (err != ESP_OK) return err;
    int64_t started = esp_timer_get_time();
    esp_tts_stream_reset(s_tts);
    if (!esp_tts_parse_chinese(s_tts, text)) { esp_tts_stream_reset(s_tts); return ESP_ERR_INVALID_ARG; }
    int64_t synthesis_us = esp_timer_get_time()-started;
    err = max98357a_stream_begin();
    if (err != ESP_OK) { esp_tts_stream_reset(s_tts); return err; }
    for (;;) {
        int length = 0;
        int64_t before = esp_timer_get_time();
        short *pcm = esp_tts_stream_play(s_tts, &length, 3);
        synthesis_us += esp_timer_get_time()-before;
        if (length == 0) break;
        if (!pcm || length < 0 || stats->samples+(uint32_t)length > 16000*10) { err = ESP_ERR_INVALID_SIZE; break; }
        if (!stats->samples) stats->first_pcm_ms = (uint32_t)((esp_timer_get_time()-started)/1000);
        int64_t write_started = esp_timer_get_time();
        err = max98357a_stream_pcm(pcm, (size_t)length);
        if (err != ESP_OK) break;
        if (!stats->samples) stats->first_i2s_us = write_started;
        stats->samples += (uint32_t)length;
    }
    max98357a_stream_end();
    esp_tts_stream_reset(s_tts);
    if (!stats->samples && err == ESP_OK) err = ESP_FAIL;
    stats->synthesis_ms = (uint32_t)(synthesis_us/1000);
    stats->playback_ms = (uint32_t)((esp_timer_get_time()-started)/1000);
    ESP_LOGI(TAG, "LOCAL_TTS_DONE first_pcm_ms=%lu synthesis_ms=%lu playback_ms=%lu samples=%lu status=%s",
             (unsigned long)stats->first_pcm_ms, (unsigned long)stats->synthesis_ms,
             (unsigned long)stats->playback_ms, (unsigned long)stats->samples, esp_err_to_name(err));
    return err;
}
#else
esp_err_t local_tts_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t local_tts_speak(const char *text, local_tts_stats_t *stats) { (void)text; (void)stats; return ESP_ERR_NOT_SUPPORTED; }
#endif
