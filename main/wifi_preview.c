#include "local_tts.h"
#include "wifi_preview.h"
#include "nvs.h"
extern volatile uint8_t glove_volume,demo_local;
extern int demo_event(char *);
extern void demo_input(int);
static char state_packet[1304];
#include "glove_identity.h"
#include "validation_upload.h"
#include "board_config.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_timer.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/sockets.h"

#define PREVIEW_PORT 48150


static QueueHandle_t frames;
static const char *TAG = "wifi_preview";

// Owned exclusively by the preview task. Never sample on the IMU task.
static adc_oneshot_unit_handle_t adc;
static adc_cali_handle_t calibration;
static adc_channel_t channel;

static esp_err_t battery_init(void)
{
    adc_unit_t unit;
    esp_err_t err = adc_oneshot_io_to_channel(BATTERY_ADC_GPIO, &unit, &channel);
    if (err != ESP_OK || unit != ADC_UNIT_1) return ESP_ERR_INVALID_ARG;
    const adc_oneshot_unit_init_cfg_t cfg = {.unit_id = unit};
    err = adc_oneshot_new_unit(&cfg, &adc);
    if (err != ESP_OK) return err;
    const adc_oneshot_chan_cfg_t input = {
        .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT
    };
    err = adc_oneshot_config_channel(adc, channel, &input);
    if (err == ESP_OK) {
        const adc_cali_curve_fitting_config_t curve = {
            .unit_id = unit, .chan = channel, .atten = input.atten, .bitwidth = input.bitwidth
        };
        err = adc_cali_create_scheme_curve_fitting(&curve, &calibration);
    }
    if (err != ESP_OK) {
        adc_oneshot_del_unit(adc);
        adc = NULL;
    }
    return err;
}

static uint16_t battery_mv(void)
{
    int raw, mv;
    if (!adc || !calibration || adc_oneshot_read(adc, channel, &raw) != ESP_OK)
        return 0; // discard the first conversion after idle
    unsigned sum = 0;
    for (unsigned i = 0; i < BATTERY_FILTER_SIZE; ++i) {
        if (adc_oneshot_read(adc, channel, &raw) != ESP_OK ||
            adc_cali_raw_to_voltage(calibration, raw, &mv) != ESP_OK || mv <= 0)
            return 0;
        sum += mv;
    }
    return sum * BATTERY_DIVIDER_NUMERATOR / (BATTERY_FILTER_SIZE * BATTERY_DIVIDER_DENOMINATOR);
}

static void preview_task(void *unused)
{
    (void)unused;
    esp_netif_t *sta = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    nvs_handle_t store=0;
    uint8_t saved=12;
    if(GLOVE_HAND_ID==0 && nvs_open("speaker",NVS_READWRITE,&store)==ESP_OK){
        if(nvs_get_u8(store,"volume",&saved)==ESP_OK && saved<=100) glove_volume=saved;
    }
    if(store && nvs_get_u8(store,"local",&saved)==ESP_OK && saved<2)demo_local=saved;
    if(store && nvs_get_u8(store,"speed",&saved)==ESP_OK && saved<=5)local_speed=saved;
    if(store && local_dual && nvs_get_u8(store,"timbre",&saved)==ESP_OK && saved<2)local_timbre=saved;
    int64_t next_state=0;
    int64_t dirty=0;
    char session[17];
    snprintf(session, sizeof(session), "preview-%08" PRIx32, esp_random());
    esp_err_t init = battery_init();
    ESP_LOGI(TAG, "BATTERY_INIT gpio=%d status=%s", BATTERY_ADC_GPIO, esp_err_to_name(init));
    int64_t next_sample = 0;
    unsigned reports = 0;
    int fd = -1;
    unsigned sent = 0, failed = 0;
    uint8_t packet[GLOVE_GIM1_MAX_HEADER_BYTES + GLOVE_GIM1_FRAME_BYTES];
    imu_frame_t frame;
    while (xQueueReceive(frames, &frame, portMAX_DELAY) == pdTRUE) {
        esp_netif_ip_info_t address;
        if (!sta || esp_netif_get_ip_info(sta, &address) != ESP_OK
            || !address.ip.addr || !address.gw.addr || !esp_netif_is_netif_up(sta)) {
            if (fd >= 0) {
                close(fd);
                fd = -1;
            }
            continue;
        }
        if (fd < 0) {
            fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (fd < 0)
                continue;
            ESP_LOGI(TAG, "WIFI_PREVIEW hand=%s gateway=" IPSTR " port=%d",
                     GLOVE_HAND_NAME, IP2STR(&address.gw), PREVIEW_PORT);
        }
        const struct sockaddr_in target = {
            .sin_family = AF_INET, .sin_port = htons(PREVIEW_PORT),
            .sin_addr.s_addr = address.gw.addr,
        };
        const size_t length = glove_gim1_encode(packet, GLOVE_HAND_ID == GLOVE_HAND_ID_RIGHT,
                                               &frame, 1, session);
        int result = sendto(fd, packet, length, MSG_DONTWAIT,
                            (const struct sockaddr *)&target, sizeof(target));
        if (result == (int)length) {
            ++sent;
        } else {
            ++failed;
            if (errno != EAGAIN && errno != EWOULDBLOCK && errno != ENOMEM) {
                close(fd);
                fd = -1;
            }
        }
        const int64_t now = esp_timer_get_time();
        if(fd>=0 && GLOVE_HAND_ID==0){
            uint8_t cmd[22];
            struct sockaddr_in from={0}; socklen_t len=sizeof(from);
            int n=recvfrom(fd,cmd,sizeof(cmd),MSG_DONTWAIT,(struct sockaddr*)&from,&len);
            bool accepted=n==21 && from.sin_addr.s_addr==address.gw.addr && from.sin_port==target.sin_port
                && !memcmp(cmd+4,session,16);
            if(accepted && !memcmp(cmd,"GVP1",4) && cmd[20]<10)demo_input(10+cmd[20]);
            if(accepted && !memcmp(cmd,"GVT1",4) && cmd[20]<2)demo_input(8+cmd[20]);
            if(accepted && !memcmp(cmd,"GVK1",4) && cmd[20]>=4 && cmd[20]<=6)demo_input(cmd[20]);
            accepted=accepted && !memcmp(cmd,"GVS1",4) && cmd[20]<=100;
            if(now>=next_state){
                int size=demo_event(state_packet);
                if(size)sendto(fd,state_packet,size,MSG_DONTWAIT,(const struct sockaddr*)&target,sizeof(target));
                next_state=now+300000;
            }
            if(accepted && glove_volume!=cmd[20]){
                glove_volume=cmd[20];dirty=now+800000;
                ESP_LOGI(TAG,"VOLUME=%u",glove_volume);
            }
            if(dirty && now>=dirty && store){
                if(nvs_set_u8(store,"volume",glove_volume)==ESP_OK)nvs_commit(store);
                dirty=0;
            }
            if(accepted || now>=next_sample){
                memcpy(cmd,"GVL1",4); memcpy(cmd+4,session,16);cmd[20]=glove_volume;
                sendto(fd,cmd,21,MSG_DONTWAIT,(const struct sockaddr*)&target,sizeof(target));
            }
        }
        if (fd >= 0 && now >= next_sample) {
            next_sample = now + BATTERY_SAMPLE_INTERVAL_MS * 1000LL;
            const uint16_t mv = battery_mv();
            // GBV1, hand, matching GIM1 session, little-endian battery millivolts.
            uint8_t status[23] = {'G','B','V','1', GLOVE_HAND_ID};
            memcpy(status + 5, session, 16);
            status[21] = mv & 0xff;
            status[22] = mv >> 8;
            int n = sendto(fd, status, sizeof(status), MSG_DONTWAIT,
                           (const struct sockaddr *)&target, sizeof(target));
            if (reports++ % 10 == 0 || n != (int)sizeof(status))
                ESP_LOGI(TAG, "BATTERY hand=%s mv=%u udp_bytes=%d", GLOVE_HAND_NAME, (unsigned)mv, n);
        }
        if ((sent + failed) % 500 == 0 || sent + failed == 1)
            ESP_LOGI(TAG, "UDP_PREVIEW hand=%s port=%d sent=%u failed=%u",
                     GLOVE_HAND_NAME, PREVIEW_PORT, sent, failed);
    }
    vTaskDelete(NULL);
}

esp_err_t wifi_preview_init(void)
{
    if (frames)
        return ESP_OK;
    frames = xQueueCreate(1, sizeof(imu_frame_t));
    if (!frames)
        return ESP_ERR_NO_MEM;
    if (xTaskCreate(preview_task, "wifi_preview", 4096, NULL, 3, NULL) != pdPASS) {
        vQueueDelete(frames);
        frames = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void wifi_preview_push(const imu_frame_t *frame)
{
    if (frames)
        xQueueOverwrite(frames, frame);
}
