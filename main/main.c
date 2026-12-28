#include <inttypes.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <math.h>
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "board_config.h"
#include "http_transport.h"
#include "driver/gpio.h"
#include "driver/uart.h"
#include "esp_heap_caps.h"
#include "imu_acquisition.h"
#include "imu_calibration.h"
#include "glove_sync.h"
#include "glove_link.h"
#include "glove_wifi.h"
#include "glove_recording.h"

#include "cJSON.h"
#include "esp_err.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#include "max98357a_audio.h"
#include "local_tts.h"
#include "serial_stream.h"
#include "wifi_preview.h"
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
static bool s_frame_confirmed[2][GLOVE_RECORD_BUFFER_FRAMES];
#define STAGED_FRAMES (GLOVE_VALIDATE_CAPTURE ? GLOVE_VALIDATION_BATCH_FRAMES : GLOVE_MODEL_BATCH_FRAMES)
static imu_frame_t (*s_staged_frames)[STAGED_FRAMES];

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
        if(s_right_count<GLOVE_RECORD_BUFFER_FRAMES){
            memmove(&s_right_frames[position+1],&s_right_frames[position],(s_right_count-position)*sizeof(*frame));
            memmove(&s_frame_confirmed[1][position + 1], &s_frame_confirmed[1][position],
                    (s_right_count - position) * sizeof(s_frame_confirmed[1][0]));
            s_frame_confirmed[1][position] = false;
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
            if (expected == 0 || expected > GLOVE_RECORD_BUFFER_FRAMES || s_overflow || s_right_count > expected) {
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
        capture_bounds(first, last);
    }
    portEXIT_CRITICAL(&s_capture_lock);

    if (complete || error) {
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
    if(!HAS_SPEAKER){ESP_LOGW(TAG,"Recording is controlled by LEFT GPIO4 only");return;}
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
    memset(s_frame_confirmed, 0, sizeof(s_frame_confirmed));
    memset(&s_tts_stats,0,sizeof(s_tts_stats));
    portEXIT_CRITICAL(&s_capture_lock);
    printf("[CAPTURE_START]%016" PRIx64 ",%" PRId64 "\n", s_capture_session, s_capture_started_us);
    wake_network_task();
    ESP_LOGI(TAG, "RECORD_START session=%016" PRIx64 " press GPIO4 again to stop; limit_ms=%u",
             s_capture_session, GLOVE_RECORD_LIMIT_MS);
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

#include "voice_wire.h"
#include "esp_now.h"
#include "esp_random.h"
#include "test_config.h"
extern volatile uint8_t glove_volume;
static volatile bool translation, sentence, waiting, speaking;
static volatile int selected=-1;
static QueueHandle_t responses;
static voice_packet_t request_voice;
static int64_t deadline, retry;
static bool acknowledged;
static void show_mode(void)
{
    printf("\n[MODE]%s,%s,wifi=%d,volume=%u,selected=%d\n",translation?"TRANSLATE":"SIGN",
           sentence?"SENTENCE":"WORD",glove_wifi_has_ip(),glove_volume,selected);
    fflush(stdout);
}
void voice_receive(const uint8_t *data)
{
    if(responses)xQueueSend(responses,data,0);
}
#include "nvs.h"
volatile uint8_t demo_local;
#include "freertos/semphr.h"
static volatile bool online;
static bool trial_silent;
static QueueHandle_t inputs, utterances;
static SemaphoreHandle_t state_mutex, notice_gate;
#include <stdatomic.h>
typedef struct {
    bool up;
    int64_t changed;
    atomic_int pending;
} link_watch_t;
static atomic_int preview_id;
static link_watch_t peer_watch, wifi_watch;

// Only the button task updates the debounce state. A later edge replaces
// a stale pending message if the network task is still playing speech.
static void watch_edge(link_watch_t *w, bool raw, int64_t now, int64_t delay,
                       bool announce_up, const char *name)
{
    if(raw == w->up){w->changed=0;return;}
    if(!w->changed)w->changed=now;
    if(now-w->changed < delay)return;
    w->up=raw;
    w->changed=0;
    int event=raw?1:-1;
    if(raw && !announce_up)event=0;
    atomic_store(&w->pending, event);
    ESP_LOGI(TAG,"LINK %s %s",name,raw?"up":"down");
}

static void monitor_links(void)
{
    static bool wifi_seen;
    int64_t now=esp_timer_get_time();
    int64_t last=glove_sync_last_request_us();
    // Right sends a sync request every 250 ms even when not recording.
    bool peer=last && now-last < (peer_watch.up?2000000:450000);
    watch_edge(&peer_watch,peer,now,peer?600000:0,true,"right");
    bool wifi=glove_wifi_has_ip();
    watch_edge(&wifi_watch,wifi,now,wifi?800000:1500000,wifi_seen,"wifi");
    if(wifi_watch.up)wifi_seen=true;
}

// Run only on the existing TTS owner task. GPIO polling continues and
// button presses remain queued while a notice owns the speaker.
static bool play_link_notice(void)
{
    if(!atomic_load(&peer_watch.pending) && !atomic_load(&wifi_watch.pending))return false;
    if(xSemaphoreTake(notice_gate,0)!=pdTRUE)return false;
    bool played=false;
    if(!s_busy && !waiting && !speaking && !uxQueueMessagesWaiting(inputs)){
        int peer=atomic_exchange(&peer_watch.pending,0);
        int wifi=peer?0:atomic_exchange(&wifi_watch.pending,0);
        const char *msg=peer>0?"左右手套连接成功":peer<0?"左右手套连接已断开":NULL;
        if(wifi)msg=wifi>0?"无线网络已连接":"无线网络已断开";
        if(msg && glove_volume && !trial_silent){
            local_tts_stats_t stats={0};
            esp_err_t err=local_tts_speak(msg,&stats);
            ESP_LOGI(TAG,"LINK_NOTICE %s %s",msg,esp_err_to_name(err));
            played=true;
        }
    }
    xSemaphoreGive(notice_gate);
    return played;
}
static char event_data[1304], turn[17]="0000000000000000";
static portMUX_TYPE event_lock=portMUX_INITIALIZER_UNLOCKED;
static cJSON *last_result;
static int64_t voice_end;

int demo_event(char *dst)
{
    portENTER_CRITICAL(&event_lock);
    int n=strlen(event_data);
    memcpy(dst,event_data,n);
    portEXIT_CRITICAL(&event_lock);
    return n;
}
void demo_input(int key)
{
    if(!inputs || speaking || (s_busy && !glove_recording_active())){
        ESP_LOGW(TAG,"KEY_BUSY key=%d phase=%s wifi=%d",key,s_phase,glove_wifi_has_ip());
        return;
    }
    xQueueSend(inputs,&key,0);
}
static void publish(void)
{
    cJSON *root=cJSON_CreateObject();
    if(!root)return;
    xSemaphoreTake(state_mutex,portMAX_DELAY);
    cJSON_AddBoolToObject(root,"ready",online);
    cJSON_AddStringToObject(root,"phase",s_phase);
    cJSON_AddStringToObject(root,"error",s_error);
    cJSON_AddStringToObject(root,"session",turn);
    cJSON_AddBoolToObject(root,"busy",s_busy || waiting || speaking);
    cJSON_AddBoolToObject(root,"translate",translation);
    cJSON_AddBoolToObject(root,"sentence",sentence);
    cJSON_AddNumberToObject(root,"voice",demo_local);
    cJSON_AddNumberToObject(root,"speed",local_speed);
    cJSON_AddNumberToObject(root,"timbre",local_timbre);
    cJSON_AddBoolToObject(root,"dual",local_dual);
    cJSON_AddNumberToObject(root,"button_version",2);
    cJSON_AddItemToObject(root,"buttons",cJSON_CreateIntArray((int[]){1,2,3},3));
    if(last_result)cJSON_AddItemReferenceToObject(root,"result",last_result);
    char buf[1304]="GCL1";
    if(!cJSON_PrintPreallocated(root,buf+4,1300,false)){
        cJSON_DeleteItemFromObject(root,"result");
        cJSON_AddStringToObject(root,"notice","RESULT_TOO_LONG");
        cJSON_PrintPreallocated(root,buf+4,1300,false);
    }
    portENTER_CRITICAL(&event_lock);
    memcpy(event_data,buf,sizeof(buf));
    portEXIT_CRITICAL(&event_lock);
    cJSON_Delete(root);
    xSemaphoreGive(state_mutex);
}
static void reset_result(uint64_t id)
{
    xSemaphoreTake(state_mutex,portMAX_DELAY);
    cJSON_Delete(last_result);last_result=NULL;
    snprintf(turn,sizeof(turn),"%016" PRIx64,id);
    s_error="";xSemaphoreGive(state_mutex);
}
static void cue(int first,int second)
{
    if(!glove_volume || trial_silent || max98357a_stream_begin()!=ESP_OK)return;
    int16_t wave[128];
    for(int k=0;k<(second?2:1);k++){
        int hz=k?second:first;
        for(int offset=0;offset<896;offset+=128){
            for(int i=0;i<128;i++){
                int j=offset+i;
                float gain=j<80?j/80.f:j>815?(895-j)/80.f:1.f;
                wave[i]=(int16_t)(gain*1750.f*sinf(6.2831853f*hz*j/16000.f));
            }
            max98357a_prompt_pcm(wave,128);
        }
        if(!k && second){memset(wave,0,sizeof(wave));max98357a_prompt_pcm(wave,128);}
    }
    max98357a_stream_end();
}
static void metric(cJSON *obj,const char *key,int64_t us)
{
    if(us>=0)cJSON_AddNumberToObject(obj,key,us/1000);
}
void demo_stream_started(void)
{
    s_phase="playing";
    publish();
}
static esp_err_t render(const char *input,bool translate,bool silent,int64_t stopped,cJSON *model)
{
    int64_t received=esp_timer_get_time();
    speaking=true;s_phase="synth";publish();
    bool local=demo_local && !translate;
    uint8_t *pcm=NULL;
    size_t bytes=242100;
    speech_times_t live={0};
    esp_err_t err=ESP_OK;
    cJSON *result=cJSON_CreateObject(),*timing=cJSON_AddObjectToObject(result,"timing"),*meta=NULL;
    const char *out=input;
    if(stopped>0)metric(result,"latency_ms",received-stopped);
    if(model){
        const char *names[]={"perception_ms","rerank_ms","llm_generation_ms","model_pipeline_ms","tcn_ms","decode_ms"};
        for(int i=0;i<6;i++){
            cJSON *value=cJSON_GetObjectItem(model,names[i]);
            if(cJSON_IsNumber(value))cJSON_AddNumberToObject(timing,names[i],value->valuedouble);
        }
    }
    if(!local){
        pcm=heap_caps_malloc(bytes,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        int64_t before=esp_timer_get_time();
        err=pcm?glove_speech(input,translate?(demo_local?'f':'e'):'d',pcm,&bytes,silent || !glove_volume,&live):ESP_ERR_NO_MEM;
        metric(timing,"request_ms",live.received-before);
        metric(timing,"connect_ms",live.sent-before);
        metric(timing,"header_ms",live.headers-before);
        metric(timing,"board_first_ms",live.first_data-before);
        metric(timing,"write_ms",live.first_write-before);
        if(live.first_write){
            if(stopped)metric(timing,"start_ms",live.first_write-stopped);
            metric(timing,"play_ms",live.last_write-live.first_write);
            cJSON_AddNumberToObject(timing,"gaps",live.gaps);
        }
        ESP_LOGI(TAG,"LIVE http=%d played=%u",live.status,(unsigned)live.played);
        if(err==ESP_OK){
            size_t n=bytes>=2?(pcm[0]|(pcm[1]<<8)):0;
            if(n && n+10<=bytes)meta=cJSON_ParseWithLength((char*)pcm+2,n);
            cJSON *text=cJSON_GetObjectItem(meta,"text");
            if(!cJSON_IsString(text))err=ESP_ERR_INVALID_RESPONSE;
            else{
                out=text->valuestring;
                local=cJSON_IsTrue(cJSON_GetObjectItem(meta,"local"));
                uint32_t cloud_ms=0;
                memcpy(&cloud_ms,pcm+bytes-4,4);
                if(!local)cJSON_AddNumberToObject(timing,"cloud_ms",cloud_ms);
                bytes-=n+10;
                if(!local && (!bytes || live.played!=bytes))err=ESP_ERR_INVALID_SIZE;
                const char *names[]={"first_ms","cloud_ms","translate_ms"};
                for(int i=0;i<3;i++){
                    cJSON *v=cJSON_GetObjectItem(meta,names[i]);
                    if(cJSON_IsNumber(v))cJSON_AddNumberToObject(timing,names[i],v->valuedouble);
                }
            }
        }
        if(err!=ESP_OK && !live.first_write && !translate && !silent){local=true;err=ESP_OK;}
    }
    if(translate)cJSON_AddStringToObject(result,"source",input);
    cJSON_AddStringToObject(result,"text",out);
    cJSON_AddStringToObject(result,"voice_name",local?(demo_local?"ESP 本地":"ESP 本地（回退）"):(demo_local?"千夏（英文）":"千夏"));
    if(err==ESP_OK && local && !silent && glove_volume){
        s_phase="playing";publish();
        int64_t first=0;
        if(local){
            memset(&s_tts_stats,0,sizeof(s_tts_stats));
            err=local_tts_speak(out,&s_tts_stats);
            first=s_tts_stats.first_i2s_us;
            cJSON_AddNumberToObject(timing,"local_ms",s_tts_stats.synthesis_ms);
        }
        if(first){
            if(stopped)metric(timing,"start_ms",first-stopped);
            metric(timing,"play_ms",esp_timer_get_time()-first);
        }
    }
    if(stopped)metric(timing,"total_ms",esp_timer_get_time()-stopped);
    char *diag=cJSON_PrintUnformatted(timing);
    ESP_LOGI(TAG,"VOICE_RESULT local=%d silent=%d status=%s timing=%s",local,silent,esp_err_to_name(err),diag?diag:"");
    cJSON_free(diag);
    cJSON_Delete(meta);free(pcm);
    speaking=false;
    if(silent)cJSON_Delete(result);
    else{
        xSemaphoreTake(state_mutex,portMAX_DELAY);
        cJSON_Delete(last_result);last_result=result;
        xSemaphoreGive(state_mutex);
        s_phase=err==ESP_OK?"done":"error";
        if(err!=ESP_OK)s_error="SPEECH_FAILED";
    }
    publish();
    return err;
}
static void key_action(int key)
{
    if(speaking || (s_busy && key!=4))return;
    if(key==4 && !translation){
        bool stop=glove_recording_active();
        if(stop || selected==(int)sentence)toggle_recording();
        if(stop)cue(1040,590);
        else if(glove_recording_active()){reset_result(s_capture_session);cue(590,1040);}
        else cue(260,260);
        publish();
        return;
    }
    if(key==4 || key==7){
        if(!waiting){
            request_voice.id=esp_random()|1;
            request_voice.op=key==7?V_PING:V_START;
            waiting=true;
        }else if(key==4 && request_voice.op==V_START)request_voice.op=V_STOP;
        else return;
        if(key==4){
            if(request_voice.op==V_START){
                reset_result(request_voice.id);voice_end=0;s_phase="connecting";cue(700,0);
            }else{voice_end=esp_timer_get_time();s_phase="draining";cue(1040,590);}
            publish();
        }
        request_voice.magic=VOICE_MAGIC;
        deadline=esp_timer_get_time()+(request_voice.op==V_PING?4000000:request_voice.op==V_STOP?26000000:45000000);
        retry=0;
        acknowledged=false;
    }else if(!waiting){
        if(key==5){sentence=!sentence;cue(930,sentence?930:0);}
        if(key==6){translation=!translation;cue(520,translation?520:0);}
        publish();
        show_mode();
    }
}
static void service_voice(int64_t now)
{
#ifdef DEMO_RADIO_KEY
    static const uint8_t target[6]=DEMO_GLASS_MAC;
    voice_packet_t r;
    while(xQueueReceive(responses,&r,0)==pdTRUE){
        if(!waiting || r.id!=request_voice.id)continue;
        ESP_LOGI(TAG,"EYE_REPLY op=%u",(unsigned)r.op);
        if(r.op==V_RECORDING){
            if(request_voice.op==V_START && !acknowledged){
                acknowledged=true;s_phase="recording";publish();cue(590,1040);
            }
            continue;
        }
        waiting=false;
        r.text[sizeof(r.text)-1]=0;
        if(r.op==V_DONE && r.text[0]){
            speaking=true;s_phase="synth";publish();
            xQueueOverwrite(utterances,&r);
            wake_network_task();
        }
        else if(r.op!=V_PONG){s_phase="error";s_error="ASR_EMPTY";publish();cue(260,260);}
    }
    if(waiting && now>=deadline){
        if(request_voice.op==V_START){key_action(4);return;}
        waiting=false;
        s_phase="error";s_error="EYE_TIMEOUT";publish();
        ESP_LOGW(TAG,"EYE_TIMEOUT");
    }
    if(waiting && !acknowledged && now>=retry){
        esp_now_send(target,(uint8_t*)&request_voice,sizeof(request_voice));
        retry=now+500000;
    }
#endif
}
static void button_task(void *unused)
{
    (void)unused;
    if(!HAS_SPEAKER){vTaskDelete(NULL);return;}
    const gpio_num_t pins[] = {BUTTON_INFERENCE_GPIO, BUTTON_OPERATION_MODE_GPIO, GPIO_NUM_6};
#ifdef GLOVE_DEMO
    ESP_LOGI(TAG,"DEMO_READY GPIO4 start/stop cloud translation");
#else
    const char *events[] = {"[COLLECTOR]TOGGLE\n", "[COLLECTOR]MODE\n"};
#endif
    gpio_config_t config = {
        .pin_bit_mask=(1ULL<<pins[0]) | (1ULL<<pins[1]) | (1ULL<<pins[2]),
        .mode=GPIO_MODE_INPUT, .pull_up_en=GPIO_PULLUP_ENABLE
    };
    ESP_ERROR_CHECK(gpio_config(&config));
    // Require a stable release to arm each key, including at power-up.
    bool armed[3]={false,false};
    int last[3]={-1,-1,-1}, count[3]={0,0};
#ifndef GLOVE_DEMO
    ESP_LOGI(TAG,"COLLECTOR_READY GPIO4 toggle GPIO5 mode");
#endif
    for (;;) {
        for (int i=0; i<3; ++i) {
            int level=gpio_get_level(pins[i]);
            if (last[i]!=level) { last[i]=level; count[i]=0; }
            if (count[i]*BUTTON_POLL_INTERVAL_MS<BUTTON_DEBOUNCE_MS) ++count[i];
            if (count[i]*BUTTON_POLL_INTERVAL_MS<BUTTON_DEBOUNCE_MS) continue;
            if (level) { armed[i]=true; continue; }
            if (!armed[i]) continue;
            armed[i]=false;
#ifdef GLOVE_DEMO
            demo_input(i+4);
#else
            // Keep the control event separate from each complete DATA/FRAME_META pair.
            flockfile(stdout);
            if(i<2)fputs(events[i],stdout);
            fflush(stdout);
            funlockfile(stdout);
#endif
        }
#ifdef GLOVE_DEMO
        monitor_links();
        if(xSemaphoreTake(notice_gate,0)!=pdTRUE){
            vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_INTERVAL_MS));
            continue;
        }
        int key;
        if(xQueueReceive(inputs,&key,0)==pdTRUE && !speaking){
            if(key>=18 && key<=19){
                if(!s_busy && !waiting && glove_volume && (key==18 || local_dual)){
                    speaking=true;
                    atomic_store(&preview_id,key-17);
                    wake_network_task();
                }
            }else if(key>=10 && key<=17){
                if(!s_busy && !waiting && (key!=11 || local_dual)){
                    bool speed=key>=12;
                    uint8_t value=speed?key-12:key-10;
                    nvs_handle_t h;
                    if(nvs_open("speaker",NVS_READWRITE,&h)==ESP_OK){
                        if(nvs_set_u8(h,speed?"speed":"timbre",value)==ESP_OK && nvs_commit(h)==ESP_OK){
                            if(speed)local_speed=value;
                            else local_timbre=value;
                        }
                        nvs_close(h);
                    }
                    publish();
                }
            }else if(key==8 || key==9){
                if(!s_busy && !waiting){
                    demo_local=key==9;
                    nvs_handle_t h;
                    if(nvs_open("speaker",NVS_READWRITE,&h)==ESP_OK){
                        nvs_set_u8(h,"local",demo_local);nvs_commit(h);nvs_close(h);
                    }
                    publish();
                }
            }else key_action(key);
        }
        service_voice(esp_timer_get_time());
        xSemaphoreGive(notice_gate);
#endif
        vTaskDelay(pdMS_TO_TICKS(BUTTON_POLL_INTERVAL_MS));
    }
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
        wifi_preview_push(&frame);
        if(HAS_SPEAKER){
            bool limit_reached=false;
            portENTER_CRITICAL(&s_capture_lock);
            if(s_busy&&!s_stop_requested_us&&frame.scheduled_us>=s_capture_started_us){
                s_left_frames[s_left_count++]=frame;
                limit_reached=s_left_count==GLOVE_RECORD_LIMIT_FRAMES;
            }
            portEXIT_CRITICAL(&s_capture_lock);
            if(limit_reached){
                request_recording_stop();
                service_left_recording(esp_timer_get_time());
                ESP_LOGW(TAG, "Recording limit reached (%u ms); automatically stopped", GLOVE_RECORD_LIMIT_MS);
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
static size_t stage_batch(bool flush, size_t threshold, size_t limit, size_t staged[2])
{
    portENTER_CRITICAL(&s_capture_lock);
    const uint32_t counts[2] = {s_left_count, s_right_count};
    imu_frame_t *const frames[2] = {s_left_frames, s_right_frames};
    size_t pending[2] = {0};
    for (int hand = 0; hand < 2; ++hand)
        for (uint32_t i = 0; i < counts[hand]; ++i)
            pending[hand] += !s_frame_confirmed[hand][i];

    if (flush || pending[0] >= threshold || pending[1] >= threshold) {
        for (int hand = 0; hand < 2; ++hand)
            for (uint32_t i = 0; i < counts[hand] && staged[hand] < limit; ++i)
                if (!s_frame_confirmed[hand][i])
                    s_staged_frames[hand][staged[hand]++] = frames[hand][i];
    }
    portEXIT_CRITICAL(&s_capture_lock);
    return pending[0] + pending[1];
}

static void confirm_batch(const size_t staged[2])
{
    portENTER_CRITICAL(&s_capture_lock);
    const uint32_t counts[2] = {s_left_count, s_right_count};
    imu_frame_t *const frames[2] = {s_left_frames, s_right_frames};
    for (int hand = 0; hand < 2; ++hand) {
        size_t n = 0;
        for (uint32_t i = 0; i < counts[hand] && n < staged[hand]; ++i) {
            if (frames[hand][i].sequence == s_staged_frames[hand][n].sequence) {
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
            if (stop_us && !stop_confirmed && !expired && glove_wifi_has_ip() && now >= stop_retry_at) {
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
            size_t pending = stage_batch(stop_us != 0,
                                         frame_requests == 0 ? 4 : GLOVE_VALIDATION_BATCH_FRAMES,
                                         GLOVE_VALIDATION_BATCH_FRAMES, staged);
            if (pending > pending_peak) pending_peak = pending;
            if (!expired && glove_wifi_has_ip() && now >= frames_retry_at && (staged[0] || staged[1])) {
                ++frame_requests;
                esp_err_t err = glove_validation_send_frames(id, s_staged_frames[0], staged[0],
                                                             s_staged_frames[1], staged[1]);
                if (err == ESP_OK) {
                    confirm_batch(staged);
                    s_uploaded += staged[0] + staged[1];
                } else frames_retry_at = esp_timer_get_time() + 150000;
                continue;
            }
            if (sealed && (expired || (!pending && stop_confirmed && now >= finish_retry_at))) {
                uint32_t first[2], last[2];
                capture_bounds(first, last);
                const char *error = validation_capture_error(stop_confirmed, pending);
                int64_t ack_us = 0;
                esp_err_t err = glove_wifi_has_ip() ? glove_validation_finish(id, first, last, error, &ack_us) : ESP_ERR_TIMEOUT;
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
                         (unsigned)pending_peak, frame_requests, (unsigned)pending, (bool)glove_wifi_has_ip(),
                         stop_confirmed, error ? error : esp_err_to_name(err));
                portENTER_CRITICAL(&s_capture_lock);
                s_phase = err == ESP_OK ? "done" : "error";
                s_busy = false;
                s_upload_ready = false;
                portEXIT_CRITICAL(&s_capture_lock);
            }
        } else if (!waiting && !speaking && glove_wifi_has_ip() && now >= health_at) {
            const esp_err_t err = glove_http_validation_health();
            if (!cloud_ready && err == ESP_OK) ESP_LOGI(TAG, "VALIDATION_READY HTTPS connection ready");
            cloud_ready = err == ESP_OK;
            health_at = esp_timer_get_time() + (cloud_ready ? 20000000 : 3000000);
        }
        command_t wake;
        (void)xQueueReceive(s_commands, &wake, pdMS_TO_TICKS(20));
    }
}

#define MODEL_BATCH_THRESHOLD 14
#define MODEL_FRAME_TIMEOUT_MS 1000
#define MODEL_FINISH_TIMEOUT_MS 2000
#define MODEL_HEALTH_TIMEOUT_MS 2500
#define MODEL_RESULT_TIMEOUT_MS 1550
#define MODEL_RECOVERY_US 8000000

static void capture_done(esp_err_t err)
{
    s_phase = err == ESP_OK ? "done" : "error";
    if (err != ESP_OK && !s_error[0]) s_error = esp_err_to_name(err);
    portENTER_CRITICAL(&s_capture_lock);
    s_busy = false;
    s_upload_ready = false;
    portEXIT_CRITICAL(&s_capture_lock);
}

static esp_err_t play_model_result(cJSON *result, const char *session, int64_t stop_us)
{
    const cJSON *state = cJSON_GetObjectItemCaseSensitive(result, "status");
    const cJSON *text = cJSON_GetObjectItemCaseSensitive(result, "text");
    if (!cJSON_IsString(state)) return ESP_ERR_INVALID_RESPONSE;
    if (!strcmp(state->valuestring, "error")) {
        const cJSON *code = cJSON_GetObjectItemCaseSensitive(result, "code");
        const cJSON *message = cJSON_GetObjectItemCaseSensitive(result, "message");
        static char model_error[80];
        snprintf(model_error, sizeof(model_error), "%s",
                 cJSON_IsString(code) ? code->valuestring : "MODEL_ERROR");
        s_error = model_error;
        ESP_LOGW(TAG, "MODEL_ERROR session=%s code=%s message=%s", session, s_error,
                 cJSON_IsString(message) ? message->valuestring : "?");
        return ESP_FAIL;
    }
    if (strcmp(state->valuestring, "done")) return ESP_ERR_NOT_FINISHED;
    if (!cJSON_IsString(text) || !text->valuestring[0]) return ESP_ERR_INVALID_RESPONSE;
    int64_t received_us = esp_timer_get_time();
    ESP_LOGI(TAG, "MODEL_TEXT session=%s stop_to_text_ms=%" PRId64 " text=%s",
             session, (received_us - stop_us) / 1000, text->valuestring);
    s_phase = "playing";
    esp_err_t err = render(text->valuestring,false,false,stop_us,cJSON_GetObjectItem(result,"timing"));
    if (err != ESP_OK) s_error = "LOCAL_TTS_FAILED";
    if (s_tts_stats.first_i2s_us)
        ESP_LOGI(TAG, "MODEL_AUDIO session=%s stop_to_first_i2s_ms=%" PRId64
                 " text_to_first_i2s_ms=%" PRId64 " samples=%" PRIu32,
                 session, (s_tts_stats.first_i2s_us - stop_us) / 1000,
                 (s_tts_stats.first_i2s_us - received_us) / 1000, s_tts_stats.samples);
    return err;
}

static esp_err_t model_request(const char *path, const void *packet, size_t length,
                               int timeout, int *http_status, cJSON **reply)
{
    esp_err_t err = glove_http_model_capture(path, packet, length, s_reply, 32768, timeout, http_status);
    if (err == ESP_OK) {
        *reply = cJSON_Parse(s_reply);
        if (!*reply) err = ESP_ERR_INVALID_RESPONSE;
    }
    if (err != ESP_OK)
        ESP_LOGW(TAG, "MODEL_HTTP %s HTTP%d %s", path, *http_status, esp_err_to_name(err));
    return err;
}

static bool model_retryable(int http_status)
{
    return http_status <= 0 || http_status == 408 || http_status == 429 || http_status >= 500;
}

static void model_network_loop(uint8_t *packet)
{
    uint64_t last_session = 0;
    int64_t retry_at = 0, health_at = 0;
    bool ready = false;
    esp_err_t upload_failure = ESP_OK;
    size_t pending_peak = 0;
    unsigned uploads = 0;
    char task_path[64] = {0};
    for (;;) {
        portENTER_CRITICAL(&s_capture_lock);
        bool busy = s_busy;
        bool sealed = s_upload_ready;
        uint64_t session = s_capture_session;
        int64_t stopped = s_stop_requested_us;
        int64_t sealed_at = s_stop_sealed_us;
        portEXIT_CRITICAL(&s_capture_lock);
        int64_t now = esp_timer_get_time();

        static int64_t next_event;
        if(!glove_wifi_has_ip())online=ready=false;
        if(now>=next_event){online=ready;publish();next_event=now+200000;}
        voice_packet_t utterance;
        if(xQueueReceive(utterances,&utterance,0)==pdTRUE){
            render(utterance.text,true,false,voice_end,NULL);
            continue;
        }
        int preview=atomic_exchange(&preview_id,0);
        if(preview){
            publish();
            local_tts_stats_t stats={0};
            if(glove_volume)local_tts_preview(preview-1,&stats);
            speaking=false;
            publish();
            continue;
        }
        if(play_link_notice())continue;
        static int64_t refresh=0, attempt=0;
        if(!busy && !translation && glove_wifi_has_ip() && now>=attempt &&
           (selected!=(int)sentence || now>=refresh)){
            bool desired=sentence;
            const char *body=desired?"{\"mode\":\"continuous\"}":"{\"mode\":\"50\"}";
            int status=0;
            esp_err_t mode_err=glove_http_json("POST","/capture/mode",body,s_reply,32768,&status);
            ESP_LOGI(TAG,"DEMO_MODE sentence=%d http=%d",desired,status);
            if(mode_err==ESP_OK){selected=desired;online=ready=true;refresh=now+1200000000LL;}
            attempt=mode_err==ESP_OK?0:now+4000000;
            continue;
        }
        if (session != last_session) {
            last_session = session;
            pending_peak = 0;
            uploads = 0;
            retry_at = 0;
            task_path[0] = '\0';
            upload_failure = ESP_OK;
        }
        if (busy) {
            char id[17];
            snprintf(id, sizeof(id), "%016" PRIx64, session);
            esp_err_t err = ESP_ERR_NOT_FINISHED;
            if (sealed && (s_stop_error || s_overflow || !s_left_count || !s_right_count)) {
                s_error = s_stop_error ? s_stop_error : "CAPTURE_INCOMPLETE";
                err = ESP_ERR_INVALID_STATE;
            } else if (upload_failure != ESP_OK) {
                if (sealed) err = upload_failure;
            } else if (sealed && now - sealed_at >= MODEL_RECOVERY_US) {
                s_error = "MODEL_CAPTURE_TIMEOUT";
                err = ESP_ERR_TIMEOUT;
            } else if (glove_wifi_has_ip() && now >= retry_at && (!stopped || sealed)) {
                size_t staged[2] = {0};
                const size_t batch_limit = sealed ? GLOVE_MODEL_BATCH_FRAMES : GLOVE_MODEL_LIVE_BATCH_FRAMES;
                size_t pending = stage_batch(sealed, uploads ? MODEL_BATCH_THRESHOLD : 4,
                                             batch_limit, staged);
                if (pending > pending_peak) pending_peak = pending;
                bool finishing = sealed && pending == staged[0] + staged[1];
                size_t length = 0;
                if (finishing && !task_path[0]) {
                    uint32_t first[2], last[2];
                    capture_bounds(first, last);
#ifdef GLOVE_DEMO
                    length = head_encode(packet, s_capture_started_us, stopped);
#endif
                    glove_gim1_finish_header(packet + length, id, stopped, first, last);
                    length += GLOVE_MODEL_FINISH_BYTES;
                }
                if (!task_path[0]) {
                    for (int hand = 0; hand < 2; ++hand)
                        if (staged[hand])
                            length += glove_gim1_encode(packet + length, hand != 0,
                                                         s_staged_frames[hand], staged[hand], id);
                }
                if (length || task_path[0]) {
                    const char *path = task_path[0] ? task_path : finishing ? "/capture/finish" : "/capture/binary";
                    cJSON *reply = NULL;
                    int status = 0;
                    int timeout_ms = MODEL_FRAME_TIMEOUT_MS;
                    if (task_path[0]) timeout_ms = MODEL_RESULT_TIMEOUT_MS;
                    else if (finishing) timeout_ms = MODEL_FINISH_TIMEOUT_MS;
                    int64_t sent_at = esp_timer_get_time();
                    esp_err_t sent = model_request(path, length ? packet : NULL, length,
                                                   timeout_ms, &status, &reply);
                    int64_t response_ms = (esp_timer_get_time() - sent_at) / 1000;
                    if (!finishing && !task_path[0]) {
                        ESP_LOGI(TAG, "MODEL_BATCH session=%s sealed=%d left=%u right=%u pending=%u "
                                 "response_ms=%" PRId64 " http=%d status=%s",
                                 id, sealed, (unsigned)staged[0], (unsigned)staged[1], (unsigned)pending,
                                 response_ms, status, esp_err_to_name(sent));
                    }
                    if (sent != ESP_OK) {
                        if (model_retryable(status)) retry_at = esp_timer_get_time() + 75000;
                        else {
                            cJSON *problem = cJSON_Parse(s_reply);
                            const cJSON *code = cJSON_GetObjectItemCaseSensitive(problem, "code");
                            static char capture_error[80];
                            snprintf(capture_error, sizeof(capture_error), "%s",
                                     cJSON_IsString(code) ? code->valuestring : "MODEL_CAPTURE_REJECTED");
                            s_error = capture_error;
                            cJSON_Delete(problem);
                            err = sent;
                        }
                    } else {
                        const cJSON *reply_id = cJSON_GetObjectItemCaseSensitive(reply, "session");
                        if (!cJSON_IsString(reply_id) || strcmp(reply_id->valuestring, id)) {
                            err = ESP_ERR_INVALID_RESPONSE;
                        } else if (!finishing && !task_path[0]) {
                            const cJSON *l = cJSON_GetObjectItemCaseSensitive(reply, "left_count");
                            const cJSON *r = cJSON_GetObjectItemCaseSensitive(reply, "right_count");
                            if (!cJSON_IsNumber(l) || !cJSON_IsNumber(r) ||
                                l->valuedouble != staged[0] || r->valuedouble != staged[1]) {
                                err = ESP_ERR_INVALID_RESPONSE;
                            } else {
                                confirm_batch(staged);
                                s_uploaded += staged[0] + staged[1];
                                ++uploads;
                            }
                        } else {
                            if (!task_path[0]) {
                                const cJSON *job = cJSON_GetObjectItemCaseSensitive(reply, "id");
                                if (!cJSON_IsString(job) || strlen(job->valuestring) != 32 ||
                                    strspn(job->valuestring, "0123456789abcdef") != 32) {
                                    err = ESP_ERR_INVALID_RESPONSE;
                                } else {
                                    confirm_batch(staged);
                                    s_uploaded += staged[0] + staged[1];
                                    snprintf(task_path, sizeof(task_path), "/capture/result/%s", job->valuestring);
                                    ESP_LOGI(TAG, "MODEL_SUBMIT session=%s task=%s stop_to_submit_ms=%" PRId64
                                             " response_ms=%" PRId64 " final_left=%u final_right=%u",
                                             id, job->valuestring, (sent_at - stopped) / 1000,
                                             response_ms,
                                             (unsigned)staged[0], (unsigned)staged[1]);
                                }
                            }
                            if (err == ESP_ERR_NOT_FINISHED) err = play_model_result(reply, id, stopped);
                        }
                    }
                    cJSON_Delete(reply);
                }
            }
            if (err != ESP_ERR_NOT_FINISHED && !sealed) {
                upload_failure = err;
            } else if (err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGI(TAG, "MODEL_DONE session=%s status=%s uploaded=%" PRIu32
                         " peak_pending=%u frame_requests=%u error=%s",
                         id, esp_err_to_name(err), s_uploaded, (unsigned)pending_peak, uploads,
                         s_error[0] ? s_error : "-");
                capture_done(err);
                report_state();
            }
        } else if (!waiting && !speaking && glove_wifi_has_ip() && now >= health_at) {
            cJSON *reply = NULL;
            int status = 0;
            esp_err_t err = model_request("/capture/health", NULL, 0, MODEL_HEALTH_TIMEOUT_MS, &status, &reply);
            if (err == ESP_OK && !ready) ESP_LOGI(TAG, "MODEL_READY capture=1");
            ready = err == ESP_OK;
            cJSON_Delete(reply);
            health_at = esp_timer_get_time() + (ready ? 10000000 : 5000000);
        }

        command_t command;
        if (xQueueReceive(s_commands, &command, pdMS_TO_TICKS(busy ? 10 : 40)) != pdTRUE ||
            !command.text[0])continue;
        if(!strcmp(command.text,"keys")){
            show_mode();char buf[1305];int len=demo_event(buf);buf[len]=0;printf("[APP]%s\n",buf);continue;
        }
        if(!strncmp(command.text,"key",3) && strlen(command.text)==4){
            int k=command.text[3]-'0';
            if(k>=4 && k<=9)demo_input(k);
            continue;
        }
        if(busy)continue;
        if(!strcmp(command.text,"eyecheck")){demo_input(7);continue;}
        if(!strcmp(command.text,"livecheck")){
            if(waiting || speaking || demo_local)continue;
            render("你好，请问附近的地铁站应该怎么走？",false,true,0,NULL);
            s_phase="idle";publish();continue;
        }
        if(!strcmp(command.text,"speechcheck")){
            render("hello",true,true,0,NULL);
            render("你好",true,true,0,NULL);
            render("你好",false,true,0,NULL);
            s_phase="idle";publish();
            continue;
        }
        char action[16] = {0}, value[81] = {0};
        int fields = sscanf(command.text, "%15s %80s", action, value);
        esp_err_t err = ESP_ERR_INVALID_ARG;
        if (fields >= 1 && !strcmp(action, "ping")) {
            cJSON *response = NULL;
            err = get_json("/health", &response);
            if (err == ESP_OK) ESP_LOGI(TAG, "HEALTH %s", s_reply);
            cJSON_Delete(response);
        } else if (fields == 2 && !strcmp(action, "play")) {
            err = query_result(value);
        } else if (fields == 2 && !strcmp(action, "speak")) {
            err = local_tts_speak(value, &s_tts_stats);
        }
        ESP_LOGI(TAG, "COMMAND_DONE action=%s status=%s", action, esp_err_to_name(err));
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
    if (!HAS_SPEAKER) {
        vTaskDelete(NULL);
        return;
    }
    s_reply = malloc(32768);
    uint8_t *packet = heap_caps_malloc(GLOVE_MODEL_FINISH_BYTES +
#ifdef GLOVE_DEMO
        HEAD_MAX_BYTES +
#endif
        2 * (GLOVE_GIM1_MAX_HEADER_BYTES + GLOVE_MODEL_BATCH_FRAMES * GLOVE_GIM1_FRAME_BYTES),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!s_reply || !packet) {
        free(s_reply);
        free(packet);
        ESP_LOGE(TAG, "Cannot allocate model HTTP buffers");
        vTaskDelete(NULL);
        return;
    }
    model_network_loop(packet);
}

void app_main(void)
{
    ESP_LOGI(TAG,"Glove firmware r12 role=%s device=%s capture=%s",ROLE,DEVICE,
             GLOVE_VALIDATE_CAPTURE ? "recorder" : "inference");
    ESP_LOGI(TAG,"SENSOR_RANGE CH0-9 accel=+-8g gyro=+-2000dps; CH10 accel=+-4g gyro=+-2000dps; raw int16 upload");
    ESP_LOGI(TAG,"CALIBRATION profile=%s measured=left_CH0-10,right_CH0-10; diagnostic only",imu_calibration_version());
    cJSON_Hooks json_hooks={.malloc_fn=json_allocate,.free_fn=free};cJSON_InitHooks(&json_hooks);
    ESP_LOGI(TAG,"RESET_REASON=%d",(int)esp_reset_reason());
    notice_gate=xSemaphoreCreateMutex();
    ESP_ERROR_CHECK(notice_gate?ESP_OK:ESP_ERR_NO_MEM);
    state_mutex=xSemaphoreCreateMutex();
    inputs=xQueueCreate(5,sizeof(int));
    utterances=xQueueCreate(1,sizeof(voice_packet_t));
    ESP_ERROR_CHECK(state_mutex && inputs && utterances?ESP_OK:ESP_ERR_NO_MEM);
    responses=xQueueCreate(6,sizeof(voice_packet_t));
    ESP_ERROR_CHECK(responses?ESP_OK:ESP_ERR_NO_MEM);
    s_commands=xQueueCreate(8,sizeof(command_t));ESP_ERROR_CHECK(s_commands?ESP_OK:ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(uart_driver_install(UART_NUM_0,1024,4096,0,NULL,0));
    ESP_ERROR_CHECK(serial_stream_init());
    if(HAS_SPEAKER){
        s_left_frames=heap_caps_calloc(GLOVE_RECORD_BUFFER_FRAMES,sizeof(imu_frame_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        s_right_frames=heap_caps_calloc(GLOVE_RECORD_BUFFER_FRAMES,sizeof(imu_frame_t),MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);
        ESP_ERROR_CHECK(s_left_frames&&s_right_frames?ESP_OK:ESP_ERR_NO_MEM);
        s_staged_frames = heap_caps_malloc(2 * sizeof(*s_staged_frames), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
        ESP_ERROR_CHECK(s_staged_frames ? ESP_OK : ESP_ERR_NO_MEM);
        esp_err_t audio=max98357a_audio_init();ESP_LOGI(TAG,"Speaker init=%s",esp_err_to_name(audio));
        esp_err_t tts=local_tts_init();ESP_LOGI(TAG,"Local TTS init=%s",esp_err_to_name(tts));
    }
    ESP_ERROR_CHECK(glove_wifi_init());
    if (wifi_preview_init() != ESP_OK) ESP_LOGW(TAG, "Wi-Fi preview unavailable");
    ESP_ERROR_CHECK(glove_link_init());
    if(HAS_SPEAKER)glove_link_register_rx_cb(remote_frame);
    xTaskCreate(acquisition_task,"acquisition",8192,NULL,6,NULL);
    xTaskCreate(network_task,"network",HAS_SPEAKER?26624:12288,NULL,2,NULL);
    xTaskCreate(console_task,"console",4096,NULL,3,NULL);
    xTaskCreate(button_task,"record_button",9216,NULL,3,NULL);
}
