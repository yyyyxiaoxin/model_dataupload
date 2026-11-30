#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include <stdatomic.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "http_transport.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "imu_acquisition.h"
#include "imu_calibration.h"
#include "glove_sync.h"
#include "glove_link.h"
#include "glove_recording.h"

#include "cJSON.h"
#include "esp_check.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "test_config.h"
#include "max98357a_audio.h"
#include "local_tts.h"
#include "serial_stream.h"
#include "validation_upload.h"

#ifndef GLOVE_VALIDATE_CAPTURE
#define GLOVE_VALIDATE_CAPTURE 0
#endif

#ifdef GLOVE_HAND_RIGHT
#define ROLE "right"
#define DEVICE "glove-right-test-001"
#define HAS_SPEAKER 0
#else
#define ROLE "left"
#define DEVICE "glove-left-test-001"
#define HAS_SPEAKER 1
#endif
#define SAMPLE_COUNT 100
#define PERIOD_US 20000
static const char *TAG = "glove_model_test";
static void *json_allocate(size_t size){return heap_caps_malloc(size,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);}
typedef struct {char text[160];} command_t;
static QueueHandle_t s_commands;
static const char *volatile s_phase="idle",*volatile s_error="";
static volatile uint32_t s_uploaded;
static local_tts_stats_t s_tts_stats;
static void report_state(void);
static atomic_bool s_got_ip;

static void wifi_event_handler(void *arg, esp_event_base_t base,
                               int32_t id, void *data)
{
    (void)arg;
    (void)data;
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        s_got_ip = true;
        ip_event_got_ip_t *event = data;
        ESP_LOGI(TAG, "获得局域网IP: " IPSTR, IP2STR(&event->ip_info.ip));
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_got_ip = false;
        if (GLOVE_VALIDATE_CAPTURE) {
            static uint8_t last_reason;
            const wifi_event_sta_disconnected_t *event = data;
            if (event->reason != last_reason) {
                last_reason = event->reason;
                ESP_LOGW(TAG, "WIFI_DISCONNECTED role=%s reason=%u", ROLE, (unsigned)event->reason);
            }
        }
        esp_wifi_connect();
    }
}

static esp_err_t wifi_init(void)
{
    esp_err_t nvs=nvs_flash_init();
    if(nvs==ESP_ERR_NVS_NO_FREE_PAGES||nvs==ESP_ERR_NVS_NEW_VERSION_FOUND){ESP_ERROR_CHECK(nvs_flash_erase());nvs=nvs_flash_init();}
    ESP_RETURN_ON_ERROR(nvs,TAG,"NVS init failed");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "网络接口初始化失败");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "事件循环初始化失败");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Wi-Fi初始化失败");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(WIFI_EVENT,
                        ESP_EVENT_ANY_ID, wifi_event_handler, NULL, NULL),
                        TAG, "注册Wi-Fi事件失败");
    ESP_RETURN_ON_ERROR(esp_event_handler_instance_register(IP_EVENT,
                        IP_EVENT_STA_GOT_IP, wifi_event_handler, NULL, NULL),
                        TAG, "注册IP事件失败");

    wifi_config_t config = {0};
    strncpy((char *)config.sta.ssid, TEST_WIFI_SSID,
            sizeof(config.sta.ssid) - 1);
    strncpy((char *)config.sta.password, TEST_WIFI_PASSWORD,
            sizeof(config.sta.password) - 1);
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.pmf_cfg.capable = true;
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "设置STA失败");
    ESP_RETURN_ON_ERROR(esp_wifi_set_config(WIFI_IF_STA, &config),
                        TAG, "设置Wi-Fi失败");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "启动Wi-Fi失败");
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));

    for (int i = 0; i < 100; ++i) {
        if (esp_netif_get_handle_from_ifkey("WIFI_STA_DEF") &&
            esp_netif_get_ip_info(esp_netif_get_handle_from_ifkey("WIFI_STA_DEF"),
                                  &(esp_netif_ip_info_t){0}) == ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    ESP_LOGI(TAG, "Wi-Fi初始化完成，等待热点连接");
    return ESP_OK;
}

static char *s_reply;
static esp_err_t get_json(const char *path,cJSON **out)
{
    int code=0;esp_err_t err=glove_http_json("GET",path,NULL,s_reply,32768,&code);
    if(err!=ESP_OK){ESP_LOGE(TAG,"GET %s status=%d error=%s",path,code,esp_err_to_name(err));return err;}
    *out=cJSON_Parse(s_reply);return *out?ESP_OK:ESP_FAIL;
}
static esp_err_t post_json(const char *path,cJSON *body,cJSON **out)
{
    char *text=cJSON_PrintUnformatted(body);if(!text)return ESP_ERR_NO_MEM;
    int status=0;esp_err_t err=glove_http_json("POST",path,text,s_reply,32768,&status);cJSON_free(text);
    ESP_LOGI(TAG,"POST %s HTTP%d %s",path,status,err==ESP_OK?"OK":s_reply);
    if(err!=ESP_OK)return err;
    if(out){*out=cJSON_Parse(s_reply);if(!*out)return ESP_FAIL;}
    return ESP_OK;
}
static esp_err_t query_result(const char *id)
{
    if(strlen(id)!=32)return ESP_ERR_INVALID_ARG;
    for(size_t i=0;i<32;i++)if(!((id[i]>='0'&&id[i]<='9')||(id[i]>='a'&&id[i]<='f')))return ESP_ERR_INVALID_ARG;
    char path[80];snprintf(path,sizeof(path),"/result/%s",id);
    for(int attempt=0;attempt<45;attempt++){
        cJSON *result=NULL;if(get_json(path,&result)!=ESP_OK){vTaskDelay(pdMS_TO_TICKS(1000));continue;}
        cJSON *state=cJSON_GetObjectItem(result,"status"),*text=cJSON_GetObjectItem(result,"text");
        const char *status=cJSON_IsString(state)?state->valuestring:"unknown";
        if(cJSON_IsString(text)&&text->valuestring[0])ESP_LOGI(TAG,"TRANSLATION role=%s text=%s",ROLE,text->valuestring);
        if(!strcmp(status,"error")){
            cJSON *code=cJSON_GetObjectItem(result,"code"),*message=cJSON_GetObjectItem(result,"message");
            ESP_LOGW(TAG,"RESULT_ERROR code=%s message=%s",cJSON_IsString(code)?code->valuestring:"?",cJSON_IsString(message)?message->valuestring:"?");
            if(cJSON_IsString(code)){static char error_copy[80];snprintf(error_copy,sizeof(error_copy),"%s",code->valuestring);s_error=error_copy;}
            cJSON_Delete(result);return ESP_FAIL;
        }
        if(!strcmp(status,"done")){
            if(cJSON_IsString(text)&&text->valuestring[0]){
                if(!HAS_SPEAKER){cJSON_Delete(result);return ESP_OK;}
                s_phase="playing";report_state();
                esp_err_t err=local_tts_speak(text->valuestring,&s_tts_stats);
                cJSON_Delete(result);
                if(err!=ESP_OK)s_error="LOCAL_TTS_FAILED";
                return err;
            }
            cJSON_Delete(result);return ESP_ERR_INVALID_RESPONSE;
        }
        cJSON_Delete(result);vTaskDelay(pdMS_TO_TICKS(500));
    }
    return ESP_ERR_TIMEOUT;
}

#define MAX_RECORD_FRAMES 250
#define RIGHT_STOP_RETRY_US 40000
#define RIGHT_STOP_DEADLINE_US 300000
static imu_frame_t *s_left_frames,*s_right_frames;
static uint32_t s_left_count,s_right_count;
static uint64_t s_capture_session;
static volatile bool s_busy,s_upload_ready;
static bool s_overflow;
static int64_t s_capture_started_us;
static portMUX_TYPE s_capture_lock=portMUX_INITIALIZER_UNLOCKED;
static int64_t s_stop_requested_us, s_stop_sealed_us;
static const char *s_stop_error;
static glove_link_stop_ack_t s_right_stop_ack;
static bool s_frame_confirmed[2][MAX_RECORD_FRAMES];
static imu_frame_t (*s_validation_batch)[GLOVE_VALIDATION_BATCH_FRAMES];

static void wake_network_task(void)
{
    const command_t wake = {0};
    (void)xQueueSend(s_commands, &wake, 0);
}

static void remote_frame(const uint8_t mac[6],uint64_t session,const imu_frame_t *frame)
{
    (void)mac;
    portENTER_CRITICAL(&s_capture_lock);
    if(s_busy&&session==s_capture_session&&!s_upload_ready){
        uint32_t position=0;
        while(position<s_right_count && (int32_t)(s_right_frames[position].sequence-frame->sequence)<0)position++;
        if(position<s_right_count && s_right_frames[position].sequence==frame->sequence){
            portEXIT_CRITICAL(&s_capture_lock);return;
        }
        if(s_right_count<MAX_RECORD_FRAMES){
            memmove(&s_right_frames[position+1],&s_right_frames[position],(s_right_count-position)*sizeof(*frame));
            if (GLOVE_VALIDATE_CAPTURE) {
                memmove(&s_frame_confirmed[1][position + 1], &s_frame_confirmed[1][position],
                        (s_right_count - position) * sizeof(s_frame_confirmed[1][0]));
                s_frame_confirmed[1][position] = false;
            }
            s_right_frames[position]=*frame;s_right_count++;
        }else s_overflow=true;
    }
    portEXIT_CRITICAL(&s_capture_lock);
}

static void request_recording_stop(void)
{
    const int64_t now = esp_timer_get_time();
    portENTER_CRITICAL(&s_capture_lock);
    const bool stopping = s_busy && s_stop_requested_us == 0;
    const uint64_t session = s_capture_session;
    if (stopping) {
        s_stop_requested_us = now;
        s_phase = "draining";
    }
    portEXIT_CRITICAL(&s_capture_lock);
    if (stopping) {
        glove_recording_stop();
        if (GLOVE_VALIDATE_CAPTURE)
            printf("[CAPTURE_STOP]%016" PRIx64 ",%" PRId64 "\n", session, now);
        wake_network_task();
    }
}

/* Called after sealing, while the network task still owns this session. */
static void capture_bounds(uint32_t first[2], uint32_t last[2])
{
    first[0] = s_left_count ? s_left_frames[0].sequence : 0;
    last[0] = s_left_count ? s_left_frames[s_left_count - 1].sequence : 0;
    first[1] = s_right_count ? s_right_frames[0].sequence : 0;
    last[1] = s_right_count ? s_right_frames[s_right_count - 1].sequence : 0;
    if (s_right_stop_ack.has_frames) {
        first[1] = s_right_stop_ack.first_sequence;
        last[1] = s_right_stop_ack.last_sequence;
    }
}

static void service_left_recording(int64_t now)
{
    static uint64_t last_session;
    static int64_t last_start_us, last_stop_us, last_replay_us;
    static unsigned replay_requests;
    portENTER_CRITICAL(&s_capture_lock);
    const bool busy = s_busy && !s_upload_ready;
    const uint64_t session = s_capture_session;
    const int64_t stopping = s_stop_requested_us;
    const bool remote_started = s_right_count != 0;
    portEXIT_CRITICAL(&s_capture_lock);
    if (!busy) return;

    if (last_session != session) {
        last_session = session;
        last_start_us = 0;
        last_stop_us = 0;
        last_replay_us = 0;
        replay_requests = 0;
    }
    if (stopping == 0) {
        const int64_t interval = remote_started ? 500000 : RIGHT_STOP_RETRY_US;
        if (last_start_us == 0 || now - last_start_us >= interval) {
            if (glove_link_send_recording(true, session) == ESP_OK) last_start_us = now;
        }
        return;
    }

    glove_link_stop_ack_t ack = {0};
    const bool got_ack = glove_link_get_stop_ack(session, &ack);
    const char *error = NULL;
    bool complete = false;
    uint32_t first[2], last[2];
    uint32_t replay_base = 0, replay_mask = 0;
    portENTER_CRITICAL(&s_capture_lock);
    if (got_ack) {
        s_right_stop_ack = ack;
        if (!ack.has_frames) {
            error = "RIGHT_NO_FRAMES";
        } else {
            const uint32_t expected = ack.last_sequence - ack.first_sequence + 1;
            if (expected == 0 || expected > MAX_RECORD_FRAMES || s_overflow || s_right_count > expected) {
                error = "RIGHT_FRAME_RANGE";
            } else {
                uint32_t observed = 0;
                for (uint32_t i = 0; i < expected; ++i) {
                    uint32_t sequence = ack.first_sequence + i;
                    while (observed < s_right_count &&
                           (int32_t)(s_right_frames[observed].sequence - sequence) < 0) ++observed;
                    if (observed < s_right_count && s_right_frames[observed].sequence == sequence) {
                        ++observed;
                        continue;
                    }
                    if (!replay_mask) replay_base = sequence;
                    uint32_t bit = sequence - replay_base;
                    if (bit >= 32) break;
                    replay_mask |= UINT32_C(1) << bit;
                }
                complete = !replay_mask && s_right_count == expected;
            }
        }
    }
    if (!complete && !error && now - stopping >= RIGHT_STOP_DEADLINE_US) {
        error = got_ack ? "RIGHT_FRAME_GAP" : "RIGHT_STOP_ACK_TIMEOUT";
    }
    if (complete || error) {
        s_stop_error = error;
        s_stop_sealed_us = now;
        s_upload_ready = true;
        if (GLOVE_VALIDATE_CAPTURE) capture_bounds(first, last);
    }
    portEXIT_CRITICAL(&s_capture_lock);

    if (complete || error) {
        if (GLOVE_VALIDATE_CAPTURE)
            printf("[CAPTURE_TAIL]%016" PRIx64 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 ",%" PRIu32 "\n",
                   session, first[0], last[0], first[1], last[1]);
        ESP_LOGI(TAG, "RIGHT_STOP session=%016" PRIx64 " ack=%d first=%" PRIu32
                " last=%" PRIu32 " elapsed_us=%" PRId64 " replay_requests=%u status=%s",
                session, got_ack, ack.first_sequence, ack.last_sequence, now - stopping,
                replay_requests, error ? error : "OK");
        wake_network_task();
    } else if (got_ack && replay_mask) {
        if (last_replay_us == 0 || now - last_replay_us >= RIGHT_STOP_RETRY_US) {
            if (glove_link_request_replay(session, replay_base, replay_mask) == ESP_OK) ++replay_requests;
            last_replay_us = now;
        }
    } else if (!got_ack && (last_stop_us == 0 || now - last_stop_us >= RIGHT_STOP_RETRY_US)) {
        (void)glove_link_send_recording(false, session);
        last_stop_us = now;
    }
}

static void toggle_recording(void)
{
    if(!HAS_SPEAKER){ESP_LOGW(TAG,"Recording is controlled by LEFT GPIO5 only");return;}
    if(glove_recording_active()){
        request_recording_stop();
        return;
    }
    if(s_busy){ESP_LOGW(TAG,"Previous recording still processing; phase=%s",s_phase);return;}
    uint16_t local_detected=0,local_live=0,remote_detected=0,remote_live=0;
    imu_get_health_masks(&local_detected,&local_live);
    bool online=glove_link_check_remote_imus(&remote_detected,&remote_live,1200);
    ESP_LOGI(TAG,"HEALTH left=%03X/%03X right_online=%d right=%03X/%03X",local_detected,local_live,online,remote_detected,remote_live);
    if(!online){s_phase="error";s_error="RIGHT_OFFLINE";ESP_LOGW(TAG,"Right glove not reachable yet; keepbothon sameWiFichannel and waitforclock sync");return;}
    if(!glove_recording_start())return;
    portENTER_CRITICAL(&s_capture_lock);
    s_capture_session=glove_recording_id();s_left_count=s_right_count=0;s_overflow=false;s_upload_ready=false;s_busy=true;
    s_stop_requested_us=0;s_stop_sealed_us=0;s_stop_error=NULL;s_right_stop_ack=(glove_link_stop_ack_t){0};
    s_capture_started_us=esp_timer_get_time();s_phase="recording";s_error="";s_uploaded=0;
    if (GLOVE_VALIDATE_CAPTURE) memset(s_frame_confirmed, 0, sizeof(s_frame_confirmed));
    memset(&s_tts_stats,0,sizeof(s_tts_stats));
    portEXIT_CRITICAL(&s_capture_lock);
    if (GLOVE_VALIDATE_CAPTURE)
        printf("[CAPTURE_START]%016" PRIx64 ",%" PRId64 "\n", s_capture_session, s_capture_started_us);
    wake_network_task();
    ESP_LOGI(TAG,"RECORD_START session=%016"PRIx64" GPIO5togglesagain tostop;max5seconds",s_capture_session);
}
static void report_state(void)
{
    if(!HAS_SPEAKER)return;
    char session[32];snprintf(session,sizeof(session),"%016"PRIx64,s_capture_session);
    cJSON *root=cJSON_CreateObject();
    cJSON_AddStringToObject(root,"device_id",DEVICE);cJSON_AddStringToObject(root,"hand",ROLE);
    cJSON_AddStringToObject(root,"phase",s_phase);cJSON_AddStringToObject(root,"error",s_error);
    cJSON_AddStringToObject(root,"session",session);
    cJSON_AddNumberToObject(root,"frames_left",s_left_count);cJSON_AddNumberToObject(root,"frames_right",s_right_count);
    cJSON_AddNumberToObject(root,"uploaded_frames",s_uploaded);
    cJSON_AddStringToObject(root,"tts_backend",HAS_SPEAKER?"esp32":"none");
    if(s_tts_stats.samples){
        cJSON_AddNumberToObject(root,"tts_first_pcm_ms",s_tts_stats.first_pcm_ms);
        cJSON_AddNumberToObject(root,"tts_synthesis_ms",s_tts_stats.synthesis_ms);
        cJSON_AddNumberToObject(root,"tts_playback_ms",s_tts_stats.playback_ms);
        cJSON_AddNumberToObject(root,"tts_samples",s_tts_stats.samples);
    }
    (void)post_json("/device/status",root,NULL);cJSON_Delete(root);
}
static void button_task(void *unused)
{
    (void)unused;
    if(!HAS_SPEAKER){vTaskDelete(NULL);return;}
    gpio_config_t config={.pin_bit_mask=1ULL<<5,.mode=GPIO_MODE_INPUT,.pull_up_en=GPIO_PULLUP_ENABLE};
    ESP_ERROR_CHECK(gpio_config(&config));
    ESP_LOGI(TAG,"BUTTON_READY GPIO5 active_low initial=%d",gpio_get_level(5));
    int stable=1,last=1,count=0;
    for(;;){
        int level=gpio_get_level(5);
        if(level==last)count++;else{last=level;count=1;}
        if(count>=3&&stable!=level){stable=level;ESP_LOGI(TAG,"GPIO5_EDGE level=%d",level);if(level==0)toggle_recording();}
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}
static esp_err_t upload_hand(const char *hand,const imu_frame_t *frames,uint32_t count,const char *session)
{
    const char *device=!strcmp(hand,"left")?"glove-left-test-001":"glove-right-test-001";
    const uint32_t batch_size=50;
    for(uint32_t start=0;start<count;start+=batch_size){
        uint32_t end=start+batch_size;if(end>count)end=count;
        uint8_t *packet=heap_caps_malloc(GLOVE_GIM1_MAX_HEADER_BYTES+(end-start)*GLOVE_GIM1_FRAME_BYTES,
                                         MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        if(!packet)return ESP_ERR_NO_MEM;
        size_t length=glove_gim1_encode(packet,!strcmp(hand,"right"),frames+start,end-start,session);
        esp_err_t err=ESP_FAIL;int status=0;
        for(int retry=0;retry<3;retry++){
            err=glove_http_binary("/frames/binary",packet,length,s_reply,32768,&status);
            if(err==ESP_OK){break;}
            vTaskDelay(pdMS_TO_TICKS(150));
        }
        ESP_LOGI(TAG,"POST /frames/binary HTTP%d bytes=%u status=%s",status,(unsigned)length,esp_err_to_name(err));
        free(packet);if(err!=ESP_OK)return err;
        s_uploaded+=end-start;
    }
    cJSON *root=cJSON_CreateObject();cJSON_AddStringToObject(root,"device_id",device);cJSON_AddStringToObject(root,"hand",hand);
    cJSON_AddStringToObject(root,"session",session);cJSON_AddNumberToObject(root,"last_sequence",frames[count-1].sequence);
    esp_err_t err=post_json("/end",root,NULL);cJSON_Delete(root);return err;
}
static esp_err_t finish_recording(void)
{
    if (s_stop_error) {
        s_error = s_stop_error;
        return ESP_ERR_INVALID_STATE;
    }
    char session[32];snprintf(session,sizeof(session),"%016"PRIx64,s_capture_session);
    ESP_LOGI(TAG,"RECORD_FRAMES session=%s left=%"PRIu32" right=%"PRIu32" overflow=%d",session,s_left_count,s_right_count,s_overflow);
    uint32_t left_rails = 0, right_rails = 0;
    for (uint32_t i = 0; i < s_left_count; ++i) left_rails += imu_calibration_count_rails(&s_left_frames[i]);
    for (uint32_t i = 0; i < s_right_count; ++i) right_rails += imu_calibration_count_rails(&s_right_frames[i]);
    ESP_LOGI(TAG,"CAPTURE_SATURATION session=%s left_raw_axes=%"PRIu32" right_raw_axes=%"PRIu32" calibration=%s",
             session,left_rails,right_rails,imu_calibration_version());
    if(s_overflow||s_left_count<16||s_right_count<16){s_error="CAPTURE_INCOMPLETE";return ESP_ERR_INVALID_SIZE;}
    for(int hand=0;hand<2;hand++){
        const imu_frame_t *frames=hand?s_right_frames:s_left_frames;
        uint32_t count=hand?s_right_count:s_left_count;
        for(uint32_t i=0;i<count;i++){
            if(!frames[i].sync_valid||frames[i].scheduled_us<0){
                s_error="SYNC_INVALID";
                ESP_LOGW(TAG,"Capture rejected beforeupload: %s clock sync expired",hand?"right":"left");
                return ESP_ERR_INVALID_STATE;
            }
        }
    }
    // Trimonlyunpairedstart/endboundaries; neverbridge missinginteriorslots.
    int64_t first=s_left_frames[0].scheduled_us>s_right_frames[0].scheduled_us?s_left_frames[0].scheduled_us:s_right_frames[0].scheduled_us;
    int64_t last=s_left_frames[s_left_count-1].scheduled_us<s_right_frames[s_right_count-1].scheduled_us?s_left_frames[s_left_count-1].scheduled_us:s_right_frames[s_right_count-1].scheduled_us;
    uint32_t begin=0,end=s_left_count;
    while(begin<end&&s_left_frames[begin].scheduled_us<first)begin++;
    while(end>begin&&s_left_frames[end-1].scheduled_us>last)end--;
    if(end-begin<80){s_error="TOO_SHORT";ESP_LOGW(TAG,"Too few common50Hzframes: %u; recordatleast1.6seconds",(unsigned)(end-begin));return ESP_ERR_INVALID_SIZE;}
    int64_t upload_started=esp_timer_get_time();
    esp_err_t err=upload_hand("left",s_left_frames,s_left_count,session);if(err!=ESP_OK)return err;
    err=upload_hand("right",s_right_frames,s_right_count,session);if(err!=ESP_OK)return err;
    ESP_LOGI(TAG,"UPLOAD_TIMING frames=%"PRIu32" requests=%"PRIu32" elapsed_ms=%"PRId64,s_left_count+s_right_count,
        (s_left_count+49)/50+(s_right_count+49)/50,(esp_timer_get_time()-upload_started)/1000);
    s_phase="processing";
    report_state();
    cJSON *infer=cJSON_CreateObject();cJSON_AddStringToObject(infer,"session",session);
    cJSON_AddNumberToObject(infer,"start_sequence",s_left_frames[begin].sequence);
    cJSON_AddNumberToObject(infer,"end_sequence",s_left_frames[end-1].sequence);
    cJSON *reply=NULL;err=post_json("/infer",infer,&reply);cJSON_Delete(infer);
    if(err!=ESP_OK)return err;
    cJSON *id=cJSON_GetObjectItem(reply,"id");char task_id[33]={0};
    if(cJSON_IsString(id)&&strlen(id->valuestring)==32)strcpy(task_id,id->valuestring);
    cJSON_Delete(reply);if(!task_id[0])return ESP_FAIL;
    ESP_LOGI(TAG,"TASK_ID %s",task_id);return query_result(task_id);
}
static void acquisition_task(void *unused)
{
    (void)unused;esp_err_t err=imu_acquisition_init();
    ESP_LOGI(TAG,"IMU_INIT role=%s detected=%u/11 status=%s",ROLE,imu_get_detected_count(),esp_err_to_name(err));
    if(err!=ESP_OK){ESP_LOGE(TAG,"No IMUs: checkwiring; nofakeframeswillbegenerated");vTaskDelete(NULL);return;}
    ESP_ERROR_CHECK(glove_sync_init());
    for(;;){
        imu_frame_t frame;glove_sync_wait_frame(&frame);err=imu_acquisition_read_frame(&frame);
        if(HAS_SPEAKER)service_left_recording(esp_timer_get_time());
        else glove_link_service_recording();
        if(err!=ESP_OK)continue;
        serial_stream_push(&frame);
        if(HAS_SPEAKER){
            bool limit_reached=false;
            portENTER_CRITICAL(&s_capture_lock);
            if(s_busy&&!s_stop_requested_us&&frame.scheduled_us>=s_capture_started_us){
                s_left_frames[s_left_count++]=frame;
                limit_reached=s_left_count==MAX_RECORD_FRAMES-5;
            }
            portEXIT_CRITICAL(&s_capture_lock);
            if(limit_reached){
                request_recording_stop();
                service_left_recording(esp_timer_get_time());
                ESP_LOGW(TAG,"Max 5 seconds capture reached; automatically stopped");
            }
        }else glove_link_send_frame(&frame);
        if(frame.sequence%250==0){uint16_t detected=0,live=0;imu_get_health_masks(&detected,&live);
            float calibrated[6];
            bool cal_ok=imu_calibration_apply(0,&frame.channel[0],calibrated);
            ESP_LOGI(TAG,"SENSOR_STATUS role=%s seq=%"PRIu32" detected=%03X live=%03X sync=%d scan_us=%"PRIu32" raw_rail_axes=%"PRIu32" cal=%s ch0_accel_z_ms2=%.3f",
                     ROLE,frame.sequence,detected,live,frame.sync_valid,frame.scan_us,
                     imu_get_saturation_count(),imu_calibration_version(),cal_ok?calibrated[2]:0.0f);}

    }
}
static void console_task(void *unused)
{
    (void)unused;char line[160];size_t used=0;
    for(;;){uint8_t byte;if(uart_read_bytes(UART_NUM_0,&byte,1,pdMS_TO_TICKS(50))<=0)continue;
        if(byte=='\r'){continue;}
        if(byte!='\n'){if(used<sizeof(line)-1)line[used++]=byte;continue;}
        line[used]=0;used=0;
        if(!strcmp(line,"stream on")){serial_stream_enable(true);continue;}
        if(!strcmp(line,"stream off")){serial_stream_enable(false);continue;}
        if(!strcmp(line,"record")||!strcmp(line,"toggle")){toggle_recording();continue;}
        command_t c={0};strncpy(c.text,line,sizeof(c.text)-1);xQueueSend(s_commands,&c,0);
    }
}

/* Keep frames until the cloud confirms the batch. A late right frame can
   change array positions, so confirmation is applied by sequence. */
static size_t stage_validation_batch(bool flush, bool first_batch, size_t staged[2])
{
    portENTER_CRITICAL(&s_capture_lock);
    const uint32_t counts[2] = {s_left_count, s_right_count};
    imu_frame_t *const frames[2] = {s_left_frames, s_right_frames};
    size_t pending[2] = {0};
    for (int hand = 0; hand < 2; ++hand)
        for (uint32_t i = 0; i < counts[hand]; ++i)
            pending[hand] += !s_frame_confirmed[hand][i];

    const size_t threshold = first_batch ? 4 : GLOVE_VALIDATION_BATCH_FRAMES;
    if (flush || pending[0] >= threshold || pending[1] >= threshold) {
        for (int hand = 0; hand < 2; ++hand)
            for (uint32_t i = 0; i < counts[hand] && staged[hand] < GLOVE_VALIDATION_BATCH_FRAMES; ++i)
                if (!s_frame_confirmed[hand][i])
                    s_validation_batch[hand][staged[hand]++] = frames[hand][i];
    }
    portEXIT_CRITICAL(&s_capture_lock);
    return pending[0] + pending[1];
}

static void confirm_validation_batch(const size_t staged[2])
{
    portENTER_CRITICAL(&s_capture_lock);
    const uint32_t counts[2] = {s_left_count, s_right_count};
    imu_frame_t *const frames[2] = {s_left_frames, s_right_frames};
    for (int hand = 0; hand < 2; ++hand) {
        size_t n = 0;
        for (uint32_t i = 0; i < counts[hand] && n < staged[hand]; ++i) {
            if (frames[hand][i].sequence == s_validation_batch[hand][n].sequence) {
                s_frame_confirmed[hand][i] = true;
                ++n;
            }
        }
    }
    portEXIT_CRITICAL(&s_capture_lock);
}

static const char *validation_capture_error(bool stop_confirmed, size_t pending)
{
    if (s_stop_error) return s_stop_error;
    if (s_overflow) return "CAPTURE_OVERFLOW";
    if (!stop_confirmed) return "CLOUD_STOP_UNCONFIRMED";
    if (pending) return "CLOUD_FRAMES_UNCONFIRMED";
    const uint32_t counts[2] = {s_left_count, s_right_count};
    imu_frame_t *const frames[2] = {s_left_frames, s_right_frames};
    for (int hand = 0; hand < 2; ++hand)
        for (uint32_t i = 0; i < counts[hand]; ++i)
            if (!frames[hand][i].sync_valid || frames[hand][i].scheduled_us < 0) return "SYNC_INVALID";
    return NULL;
}

static void validation_network_loop(void)
{
    uint64_t previous_session = 0;
    bool stop_confirmed = false;
    int64_t stop_retry_at = 0, frames_retry_at = 0, finish_retry_at = 0;
    int64_t health_at = 0;
    bool cloud_ready = false;
    size_t pending_peak = 0;
    unsigned frame_requests = 0;
    for (;;) {
        portENTER_CRITICAL(&s_capture_lock);
        const bool busy = s_busy;
        const bool sealed = s_upload_ready;
        const uint64_t session = s_capture_session;
        const int64_t stop_us = s_stop_requested_us;
        const int64_t seal_us = s_stop_sealed_us;
        portEXIT_CRITICAL(&s_capture_lock);
        const int64_t now = esp_timer_get_time();
        if (session != previous_session) {
            previous_session = session;
            stop_confirmed = false;
            stop_retry_at = frames_retry_at = finish_retry_at = 0;
            pending_peak = 0;
            frame_requests = 0;
        }
        if (busy) {
            char id[17];
            snprintf(id, sizeof(id), "%016" PRIx64, session);
            const bool expired = sealed && now - seal_us >= 15000000;
            if (stop_us && !stop_confirmed && !expired && s_got_ip && now >= stop_retry_at) {
                int64_t ack_us;
                uint64_t server_us;
                if (glove_validation_send_stop(id, stop_us, &ack_us, &server_us) == ESP_OK) {
                    stop_confirmed = true;
                    printf("[SERVER_STOP_ACK]%s,%" PRId64 ",%" PRId64 ",%" PRIu64 "\n",
                           id, stop_us, ack_us, server_us);
                } else stop_retry_at = esp_timer_get_time() + 150000;
                continue;
            }
            size_t staged[2] = {0};
            size_t pending = stage_validation_batch(stop_us != 0, frame_requests == 0, staged);
            if (pending > pending_peak) pending_peak = pending;
            if (!expired && s_got_ip && now >= frames_retry_at && (staged[0] || staged[1])) {
                ++frame_requests;
                esp_err_t err = glove_validation_send_frames(id, s_validation_batch[0], staged[0],
                                                             s_validation_batch[1], staged[1]);
                if (err == ESP_OK) {
                    confirm_validation_batch(staged);
                    s_uploaded += staged[0] + staged[1];
                } else frames_retry_at = esp_timer_get_time() + 150000;
                continue;
            }
            if (sealed && (expired || (!pending && stop_confirmed && now >= finish_retry_at))) {
                uint32_t first[2], last[2];
                capture_bounds(first, last);
                const char *error = validation_capture_error(stop_confirmed, pending);
                int64_t ack_us = 0;
                esp_err_t err = s_got_ip ? glove_validation_finish(id, first, last, error, &ack_us) : ESP_ERR_TIMEOUT;
                if (err != ESP_OK && err != ESP_ERR_NOT_FINISHED && !expired) {
                    finish_retry_at = esp_timer_get_time() + 150000;
                    continue;
                }
                const char *status = err == ESP_OK ? "complete" :
                                     err == ESP_ERR_NOT_FINISHED ? "incomplete" : "unconfirmed";
                if (err == ESP_OK || err == ESP_ERR_NOT_FINISHED)
                    printf("[SERVER_CAPTURE_ACK]%s,%" PRId64 ",%s\n", id, ack_us, status);
                ESP_LOGI(TAG, "VALIDATION_DONE session=%s status=%s pending_peak=%u frame_requests=%u "
                         "unconfirmed=%u ip=%d stop_confirmed=%d error=%s", id, status,
                         (unsigned)pending_peak, frame_requests, (unsigned)pending, (bool)s_got_ip,
                         stop_confirmed, error ? error : esp_err_to_name(err));
                portENTER_CRITICAL(&s_capture_lock);
                s_phase = err == ESP_OK ? "done" : "error";
                s_busy = false;
                s_upload_ready = false;
                portEXIT_CRITICAL(&s_capture_lock);
            }
        } else if (s_got_ip && now >= health_at) {
            const esp_err_t err = glove_http_validation_health();
            if (!cloud_ready && err == ESP_OK) ESP_LOGI(TAG, "VALIDATION_READY HTTPS connection ready");
            cloud_ready = err == ESP_OK;
            health_at = esp_timer_get_time() + (cloud_ready ? 20000000 : 3000000);
        }
        command_t wake;
        (void)xQueueReceive(s_commands, &wake, pdMS_TO_TICKS(20));
    }
}

static void network_task(void *unused)
{
    (void)unused;
    if (GLOVE_VALIDATE_CAPTURE) {
        if (HAS_SPEAKER) validation_network_loop();
        vTaskDelete(NULL);
        return;
    }
    s_reply=malloc(32768);if(!s_reply){ESP_LOGE(TAG,"NoHTTPbuffer");vTaskDelete(NULL);return;}
    while(!s_got_ip)vTaskDelay(pdMS_TO_TICKS(100));
    ESP_LOGI(TAG,"READY role=%s device=%s server=%s; LEFT GPIO5pressstart/pressstop; serial: ping,record,play<id>",ROLE,DEVICE,TEST_SERVER_URL);
    cJSON *health=NULL;if(get_json("/health",&health)==ESP_OK){ESP_LOGI(TAG,"HEALTH %s",s_reply);cJSON_Delete(health);}
    const char *last_phase=NULL;int64_t last_report=0;
    for(;;){
        if(HAS_SPEAKER&&s_upload_ready){
            s_phase="uploading";
            esp_err_t err=finish_recording();ESP_LOGI(TAG,"RECORD_DONE status=%s",esp_err_to_name(err));
            s_phase=err==ESP_OK?"done":"error";
            if(err!=ESP_OK&&!s_error[0])s_error=esp_err_to_name(err);
            portENTER_CRITICAL(&s_capture_lock);s_busy=false;s_upload_ready=false;portEXIT_CRITICAL(&s_capture_lock);
            report_state();
            last_phase=s_phase;last_report=esp_timer_get_time();
        } else if(HAS_SPEAKER && strcmp(s_phase,"draining") &&
                  (s_phase!=last_phase||esp_timer_get_time()-last_report>2000000)){
            report_state();last_phase=s_phase;last_report=esp_timer_get_time();}
        command_t command;if(xQueueReceive(s_commands,&command,pdMS_TO_TICKS(50))==pdTRUE){
            if(!command.text[0])continue;
            char action[16]={0},value[81]={0};int fields=sscanf(command.text,"%15s %80s",action,value);esp_err_t err=ESP_OK;
            if(fields>=1&&!strcmp(action,"ping")){cJSON *response=NULL;err=get_json("/health",&response);
                if(err==ESP_OK){ESP_LOGI(TAG,"HEALTH %s",s_reply);cJSON_Delete(response);}}
            else if(fields==2&&!strcmp(action,"play"))err=query_result(value);
            else if(fields==2&&!strcmp(action,"speak")&&HAS_SPEAKER)err=local_tts_speak(value,&s_tts_stats);
            else err=ESP_ERR_INVALID_ARG;
            if(fields==2&&HAS_SPEAKER&&(!strcmp(action,"play")||!strcmp(action,"speak"))){
                s_phase=err==ESP_OK?"done":"error";
                if(err!=ESP_OK&&!s_error[0])s_error=esp_err_to_name(err);
                report_state();
            }
            ESP_LOGI(TAG,"COMMAND_DONE action=%s status=%s",action,esp_err_to_name(err));
        }
    }
}
void app_main(void)
{
    ESP_LOGI(TAG,"Glove firmware r11 role=%s device=%s capture=%s",ROLE,DEVICE,
             GLOVE_VALIDATE_CAPTURE ? "recorder" : "inference");
    ESP_LOGI(TAG,"SENSOR_RANGE CH0-9 accel=+-8g gyro=+-2000dps; CH10 accel=+-4g gyro=+-2000dps; raw int16 upload");
    ESP_LOGI(TAG,"CALIBRATION profile=%s measured=left_CH0-7 nominal=left_CH8-10,right_CH0-10; diagnostic only",imu_calibration_version());
    cJSON_Hooks json_hooks={.malloc_fn=json_allocate,.free_fn=free};cJSON_InitHooks(&json_hooks);
    s_commands=xQueueCreate(4,sizeof(command_t));ESP_ERROR_CHECK(s_commands?ESP_OK:ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0,1024,4096,0,NULL,0));
    ESP_ERROR_CHECK(serial_stream_init());
    if(HAS_SPEAKER){
        s_left_frames=heap_caps_calloc(MAX_RECORD_FRAMES,sizeof(imu_frame_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        s_right_frames=heap_caps_calloc(MAX_RECORD_FRAMES,sizeof(imu_frame_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        ESP_ERROR_CHECK(s_left_frames&&s_right_frames?ESP_OK:ESP_ERR_NO_MEM);
        if (GLOVE_VALIDATE_CAPTURE) {
            s_validation_batch = heap_caps_malloc(2 * sizeof(*s_validation_batch),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
            ESP_ERROR_CHECK(s_validation_batch ? ESP_OK : ESP_ERR_NO_MEM);
        }
        esp_err_t audio=max98357a_audio_init();ESP_LOGI(TAG,"Speaker init=%s",esp_err_to_name(audio));
        esp_err_t tts=local_tts_init();ESP_LOGI(TAG,"Local TTS init=%s",esp_err_to_name(tts));
    }
    ESP_ERROR_CHECK(wifi_init());ESP_ERROR_CHECK(glove_link_init());
    if(HAS_SPEAKER)glove_link_register_rx_cb(remote_frame);
    xTaskCreate(acquisition_task,"acquisition",8192,NULL,6,NULL);
    xTaskCreate(network_task,"network",HAS_SPEAKER?20480:12288,NULL,2,NULL);
    xTaskCreate(console_task,"console",4096,NULL,3,NULL);
    xTaskCreate(button_task,"record_button",4096,NULL,3,NULL);
}
