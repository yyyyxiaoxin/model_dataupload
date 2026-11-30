#include "serial_test.h"
#include "local_tts.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#ifndef GLOVE_HAND_RIGHT
typedef enum { IDLE, RECORDING, WAITING, SPEAKING } test_phase_t;
typedef struct { uint64_t session; int64_t stop_us; char text[721]; } test_speech_t;
static atomic_bool s_enabled;
static atomic_int s_phase;
static uint64_t s_session;
static int64_t s_stopped_us;
static QueueHandle_t s_speech;

static void event(const char *format, ...)
{
    va_list args;
    flockfile(stdout);
    fputs("[TEST]", stdout);
    va_start(args, format);
    vfprintf(stdout, format, args);
    va_end(args);
    fputc('\n', stdout);
    fflush(stdout);
    funlockfile(stdout);
}

static void speech_task(void *unused)
{
    (void)unused;
    test_speech_t speech;
    while (xQueueReceive(s_speech, &speech, portMAX_DELAY) == pdTRUE) {
        const int64_t started = esp_timer_get_time();
        local_tts_stats_t stats = {0};
        const esp_err_t status = local_tts_speak(speech.text, &stats);
        const int64_t stop_to_pcm = stats.samples ? (started - speech.stop_us) / 1000 + stats.first_pcm_ms : -1;
        atomic_store(&s_phase, IDLE);
        event("DONE,%016" PRIx64 ",%s,%" PRId64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32,
              speech.session, esp_err_to_name(status), stop_to_pcm,
              stats.first_pcm_ms, stats.synthesis_ms, stats.playback_ms);
    }
}

esp_err_t serial_test_init(void)
{
    s_speech = xQueueCreate(1, sizeof(test_speech_t));
    if (!s_speech) return ESP_ERR_NO_MEM;
    return xTaskCreate(speech_task, "test_speech", 12288, NULL, 2, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

bool serial_test_enabled(void) { return atomic_load(&s_enabled); }

/* GPIO and console callers share the mode mutex in main.c. */
void serial_test_toggle(void)
{
    const int64_t now = esp_timer_get_time();
    switch (atomic_load(&s_phase)) {
    case IDLE:
        s_session = ((uint64_t)esp_random() << 32) | esp_random();
        atomic_store(&s_phase, RECORDING);
        event("START,%016" PRIx64 ",%" PRId64, s_session, now);
        break;
    case RECORDING:
        s_stopped_us = now;
        atomic_store(&s_phase, WAITING);
        event("STOP,%016" PRIx64 ",%" PRId64, s_session, now);
        break;
    default:
        event("BUSY");
        break;
    }
}

bool serial_test_command(const char *line, bool cloud_busy)
{
    if (strncmp(line, "@TEST ", 6) != 0) return false;
    const char *command = line + 6;
    if (!strcmp(command, "ON") || !strcmp(command, "OFF")) {
        const bool enabled = !strcmp(command, "ON");
        if (cloud_busy || atomic_load(&s_phase) == SPEAKING) event("BUSY");
        else {
            atomic_store(&s_phase, IDLE);
            atomic_store(&s_enabled, enabled);
            event("MODE,%s", enabled ? "ON" : "OFF");
        }
        return true;
    }
    if (!strcmp(command, "STATUS")) {
        event("MODE,%s", serial_test_enabled() ? "ON" : "OFF");
        return true;
    }
    if (!serial_test_enabled()) return true;
    char session[17];
    snprintf(session, sizeof(session), "%016" PRIx64, s_session);
    if (!strncmp(command, "CANCEL ", 7) && !strcmp(command + 7, session)) {
        if (atomic_load(&s_phase) != SPEAKING) atomic_store(&s_phase, IDLE);
        return true;
    }
    if (!strncmp(command, "RESULT ", 7) && atomic_load(&s_phase) == WAITING) {
        if (strncmp(command + 7, session, 16) || command[23] != ' ') return true;
        const char *text = command + 24;
        const size_t length = strlen(text);
        if (length == 0 || length > 720) return true;
        test_speech_t speech = {.session = s_session, .stop_us = s_stopped_us};
        memcpy(speech.text, text, length + 1);
        atomic_store(&s_phase, SPEAKING);
        event("PLAYING,%016" PRIx64 ",%" PRId64, s_session, (esp_timer_get_time() - s_stopped_us) / 1000);
        xQueueSend(s_speech, &speech, 0);
    }
    return true;
}
#else
esp_err_t serial_test_init(void) { return ESP_OK; }
bool serial_test_enabled(void) { return false; }
void serial_test_toggle(void) {}
bool serial_test_command(const char *line, bool cloud_busy) { (void)line; (void)cloud_busy; return false; }
#endif
