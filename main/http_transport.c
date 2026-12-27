#include "http_transport.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_http_client.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_crt_bundle.h"
#include "test_config.h"

#define VALIDATION_CONNECT_TIMEOUT_MS 5000
#define VALIDATION_REQUEST_TIMEOUT_MS 1500

#ifndef GLOVE_VALIDATION_URL
#define GLOVE_VALIDATION_URL "https://yeyouzzz.cn/imu/validate"
#endif
#ifndef GLOVE_VALIDATION_TOKEN
#define GLOVE_VALIDATION_TOKEN ""
#endif


#include "esp_timer.h"
#include "max98357a_audio.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <stdatomic.h>
typedef struct {
    uint8_t *data;
    size_t size,capacity;
    bool overflow,silent;
    speech_times_t *times;
    SemaphoreHandle_t wake,done;
    atomic_uint published;
    atomic_bool finished;
    esp_err_t playback;
} body_t;

// IMA ADPCM, high nibble first, one predictor per utterance.
static int16_t decode_sample(int code,int *pred,int *index)
{
    static const int step[89]={
        7,8,9,10,11,12,13,14,16,17,19,21,23,25,28,31,
        34,37,41,45,50,55,60,66,73,80,88,97,107,118,130,143,
        157,173,190,209,230,253,279,307,337,371,408,449,494,544,598,658,
        724,796,876,963,1060,1166,1282,1411,1552,1707,1878,2066,2272,2499,2749,3024,
        3327,3660,4026,4428,4871,5358,5894,6484,7132,7845,8630,9493,10442,11487,12635,
        13899,15289,16818,18500,20350,22385,24623,27086,29794,32767};
    static const int adjust[8]={-1,-1,-1,-1,2,4,6,8};
    int v=step[*index], delta=v>>3;
    if(code&4)delta+=v;
    if(code&2)delta+=v>>1;
    if(code&1)delta+=v>>2;
    *pred+=(code&8)?-delta:delta;
    if(*pred>32767)*pred=32767;
    if(*pred< -32768)*pred= -32768;
    *index+=adjust[code&7];
    if(*index<0)*index=0;
    if(*index>88)*index=88;
    return (int16_t)*pred;
}

// Single writer, single reader. The immutable prefix stays in PSRAM until
// both network and I2S have finished. Hold back eight bytes for the trailer.
static void play_stream(void *arg)
{
    body_t *b=arg;
    size_t pos=0;
    bool started=false;
    int16_t frame[320];
    int pred=0,index=0;
    while(true){
        bool end=atomic_load(&b->finished);
        size_t count=atomic_load(&b->published);
        if(!pos && count>=2){
            unsigned len=b->data[0]+256u*b->data[1];
            if(!len || len>2048){b->playback=ESP_ERR_INVALID_RESPONSE;break;}
            pos=len+2;
        }
        size_t available=pos && count>pos+8 ? (count-pos-8) : 0;
        if(!available || (!end && available<160)){
            if(end)break;
            xSemaphoreTake(b->wake,pdMS_TO_TICKS(100));
            continue;
        }
        size_t n=available>160?160:available;
        for(size_t i=0;i<n;i++){
            uint8_t v=b->data[pos+i];
            frame[2*i]=decode_sample(v>>4,&pred,&index);
            frame[2*i+1]=decode_sample(v&15,&pred,&index);
        }
        if(!started){
            if(!b->silent && (b->playback=max98357a_stream_begin())!=ESP_OK)break;
            started=true;
            b->times->first_write=esp_timer_get_time();
            ESP_LOGI("live","first I2S buffered=%u silent=%d",(unsigned)available,b->silent);
        }
        if(b->silent)memset(frame,0,n*4); // amp stays disabled in diagnostics
        int64_t prev=b->times->last_write;
        if(prev && esp_timer_get_time()-prev>40000)b->times->gaps++;
        b->playback=max98357a_stream_pcm(frame,n*2);
        if(b->playback!=ESP_OK)break;
        pos+=n;
        if(!b->times->played && !b->silent){
            extern void demo_stream_started(void);
            demo_stream_started();
        }
        b->times->played+=n;
        b->times->last_write=esp_timer_get_time();
    }
    if(started)max98357a_stream_end();
    xSemaphoreGive(b->done);
    vTaskDelete(NULL);
}
/* The network task reuses one connection per origin. */
static esp_http_client_handle_t s_client;
static esp_http_client_handle_t s_validation_client;
#ifdef GLOVE_MODEL_PRIVATE_CA
extern const char glove_model_ca_pem[] asm("_binary_glove_model_ca_pem_start");
#endif
static esp_err_t on_event(esp_http_client_event_t *event)
{
    body_t *body=event->user_data;
    if(!body)return ESP_OK;
    if(body->times){
        if(event->event_id==HTTP_EVENT_HEADERS_SENT)body->times->sent=esp_timer_get_time();
        if(event->event_id==HTTP_EVENT_ON_HEADERS_COMPLETE)body->times->headers=esp_timer_get_time();
    }
    if(event->event_id==HTTP_EVENT_ON_DATA && event->data_len>0){
        if(body->times && esp_http_client_get_status_code(event->client)!=200)return ESP_OK;
        if(body->times && !body->size)body->times->first_data=esp_timer_get_time();
        if((size_t)event->data_len>body->capacity-body->size){body->overflow=true;return ESP_FAIL;}
        memcpy(body->data+body->size,event->data,event->data_len);body->size+=event->data_len;
        if(body->times){
            atomic_store(&body->published,body->size);
            xSemaphoreGive(body->wake);
        }
    }
    return ESP_OK;
}
static esp_err_t request(esp_http_client_handle_t *cached, const char *origin, const char *token,
                         int timeout_ms, const char *method, const char *path, const void *payload,
                         size_t payload_size, const char *content_type, body_t *body, int *status)
{
    if(!path||path[0]!='/'||strstr(path,"://"))return ESP_ERR_INVALID_ARG;
    if (token[0] && strncmp(origin, "https://", 8) != 0) return ESP_ERR_INVALID_ARG;
    char url[256];
    if(snprintf(url,sizeof(url),"%s%s",origin,path)>=(int)sizeof(url))return ESP_ERR_INVALID_SIZE;
    if(!*cached){
        esp_http_client_config_t cfg={.url=url,.timeout_ms=timeout_ms,.event_handler=on_event,
            .buffer_size=2048,.buffer_size_tx=2048,.keep_alive_enable=true};
        cfg.disable_auto_redirect = true;
        if (strncmp(origin, "https://", 8) == 0) {
#ifdef GLOVE_MODEL_PRIVATE_CA
            if (cached == &s_client) {
                cfg.cert_pem = glove_model_ca_pem;
            } else
#endif
            {
                cfg.crt_bundle_attach = esp_crt_bundle_attach;
            }
        }
        *cached=esp_http_client_init(&cfg);
    }
    esp_http_client_handle_t client=*cached;if(!client)return ESP_ERR_NO_MEM;
    esp_http_client_set_timeout_ms(client,timeout_ms);
    char authorization[192];
    if (token[0]) {
        int written = snprintf(authorization, sizeof(authorization), "Bearer %s", token);
        if (written < 0 || (size_t)written >= sizeof(authorization)) return ESP_ERR_INVALID_SIZE;
        esp_err_t err = esp_http_client_set_header(client, "Authorization", authorization);
        if (err != ESP_OK) return err;
    }
    esp_http_client_set_url(client,url);
    esp_http_client_set_method(client,strcmp(method,"POST")==0?HTTP_METHOD_POST:HTTP_METHOD_GET);
    esp_http_client_set_user_data(client,body);
    esp_http_client_set_post_field(client,payload,payload_size);
    esp_http_client_set_header(client,"Connection","keep-alive");
    if(payload)esp_http_client_set_header(client,"Content-Type",content_type);
    esp_err_t err=esp_http_client_perform(client);
    if (err != ESP_OK && cached == &s_validation_client) {
        int tls_code = 0, tls_flags = 0;
        esp_err_t tls_error = esp_http_client_get_and_clear_last_tls_error(client, &tls_code, &tls_flags);
        ESP_LOGW("http_transport", "validation connection err=%s errno=%d tls=%s code=%d flags=%d",
                 esp_err_to_name(err), esp_http_client_get_errno(client),
                 esp_err_to_name(tls_error), tls_code, tls_flags);
    }
    int code=esp_http_client_get_status_code(client);if(status)*status=code;
    if(err==ESP_OK&&(code<200||code>=300))err=ESP_FAIL;
    if(body->overflow)err=ESP_ERR_INVALID_SIZE;
    esp_http_client_set_post_field(client,NULL,0);
    esp_http_client_set_user_data(client,NULL);
    if(err!=ESP_OK){esp_http_client_cleanup(client);*cached=NULL;}
    return err;
}
esp_err_t glove_http_json(const char *method,const char *path,const char *json,char *response,size_t size,int *status)
{
    if(!response||size<2)return ESP_ERR_INVALID_ARG;
    body_t body={.data=(uint8_t*)response,.capacity=size-1};
    esp_err_t err=request(&s_client,TEST_SERVER_URL,TEST_TOKEN,5000,method,path,json,json?strlen(json):0,"application/json",&body,status);
    response[body.size]='\0';return err;
}
esp_err_t glove_http_wav(const char *path,uint8_t **data,size_t *length)
{
    // 5s of16kHzmonoPCM16 plusheader fits160KiB. Rejectoversizedstreams.
    const size_t limit=16000*2*5+4096;
    uint8_t *buffer=heap_caps_malloc(limit,MALLOC_CAP_SPIRAM|MALLOC_CAP_8BIT);if(!buffer)return ESP_ERR_NO_MEM;
    body_t body={.data=buffer,.capacity=limit};int status=0;
    esp_err_t err=request(&s_client,TEST_SERVER_URL,TEST_TOKEN,5000,"GET",path,NULL,0,NULL,&body,&status);
    if(err!=ESP_OK){free(buffer);return err;}
    *data=buffer;*length=body.size;return ESP_OK;
}
esp_err_t glove_http_binary(const char *path,const uint8_t *data,size_t length,char *response,size_t size,int *status)
{
    if(!response||size<2)return ESP_ERR_INVALID_ARG;
    body_t body={.data=(uint8_t*)response,.capacity=size-1};
    esp_err_t err=request(&s_client,TEST_SERVER_URL,TEST_TOKEN,5000,"POST",path,data,length,"application/octet-stream",&body,status);
    response[body.size]='\0';return err;
}

esp_err_t glove_http_validation_post(const char *path, const void *payload, size_t length,
                                     const char *content_type, char *response, size_t size,
                                     int *status)
{
    if (!response || size < 2) return ESP_ERR_INVALID_ARG;
    response[0] = '\0';
    if (!GLOVE_VALIDATION_TOKEN[0]) return ESP_ERR_INVALID_STATE;
    body_t body = {.data = (uint8_t *)response, .capacity = size - 1};
    int timeout_ms = s_validation_client ? VALIDATION_REQUEST_TIMEOUT_MS : VALIDATION_CONNECT_TIMEOUT_MS;
    esp_err_t err = request(&s_validation_client, GLOVE_VALIDATION_URL, GLOVE_VALIDATION_TOKEN,
                            timeout_ms, "POST", path, payload, length, content_type, &body, status);
    response[body.size] = '\0';
    return err;
}

esp_err_t glove_http_validation_health(void)
{
    if (!GLOVE_VALIDATION_TOKEN[0]) return ESP_ERR_INVALID_STATE;
    uint8_t response[128];
    body_t body = {.data = response, .capacity = sizeof(response)};
    return request(&s_validation_client, GLOVE_VALIDATION_URL, GLOVE_VALIDATION_TOKEN,
                   VALIDATION_CONNECT_TIMEOUT_MS, "GET", "/health", NULL, 0, NULL, &body, NULL);
}

esp_err_t glove_http_model_capture(const char *path, const void *data, size_t length,
                                    char *response, size_t size, int timeout_ms, int *status)
{
    if (!response || size < 2) return ESP_ERR_INVALID_ARG;
    body_t body = {.data = (uint8_t *)response, .capacity = size - 1};
    esp_err_t err = request(&s_client, TEST_SERVER_URL, TEST_TOKEN, timeout_ms,
                            data ? "POST" : "GET", path, data, length,
                            "application/octet-stream", &body, status);
    response[body.size] = '\0';
    return err;
}

esp_err_t glove_speech(const char *text, char mode, uint8_t *audio, size_t *bytes,
                       bool silent,speech_times_t *times)
{
    char payload[1024];
    int n=snprintf(payload,sizeof(payload),"%c%s",mode,text);
    if(n<=1 || n>=sizeof(payload))return ESP_ERR_INVALID_SIZE;
    body_t b={.data=audio,.capacity=*bytes,.times=times,.silent=silent};
    b.wake=xSemaphoreCreateBinary();
    b.done=xSemaphoreCreateBinary();
    esp_err_t err=ESP_ERR_NO_MEM;
    if(b.wake && b.done && xTaskCreate(play_stream,"speech_i2s",6144,&b,5,NULL)==pdPASS){
        err=request(&s_client,TEST_SERVER_URL,
                    TEST_TOKEN,12000,"POST","/capture/speech",
                    payload,n,"application/octet-stream",&b,&times->status);
        times->received=esp_timer_get_time();
        atomic_store(&b.finished,true);
        xSemaphoreGive(b.wake);
        xSemaphoreTake(b.done,portMAX_DELAY);
        *bytes=b.size;
        if(err==ESP_OK)err=b.playback;
        if(err==ESP_OK && (b.size<10 || memcmp(audio+b.size-8,"END1",4)))err=ESP_ERR_INVALID_RESPONSE;
    }
    if(b.wake)vSemaphoreDelete(b.wake);
    if(b.done)vSemaphoreDelete(b.done);
    return err;
}
