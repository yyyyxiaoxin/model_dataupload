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

typedef struct { uint8_t *data; size_t size, capacity; bool overflow; } body_t;
/* The network task reuses one connection per origin. */
static esp_http_client_handle_t s_client;
static esp_http_client_handle_t s_validation_client;
#ifdef GLOVE_MODEL_PRIVATE_CA
extern const char glove_model_ca_pem[] asm("_binary_glove_model_ca_pem_start");
#endif
static esp_err_t on_event(esp_http_client_event_t *event)
{
    body_t *body=event->user_data;
    if(event->event_id==HTTP_EVENT_ON_DATA && event->data_len>0){
        if((size_t)event->data_len>body->capacity-body->size){body->overflow=true;return ESP_FAIL;}
        memcpy(body->data+body->size,event->data,event->data_len);body->size+=event->data_len;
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

esp_err_t glove_speech(const char *text, bool translate, uint8_t *audio, size_t *bytes)
{
    char payload[1024];
    int n=snprintf(payload,sizeof(payload),"%c%s",translate?'T':'S',text);
    if(n<=1 || n>=sizeof(payload))return ESP_ERR_INVALID_SIZE;
    body_t body={.data=audio,.capacity=*bytes};
    int status=0;
    esp_err_t err=request(&s_client,TEST_SERVER_URL,TEST_TOKEN,40000,"POST","/capture/speech",
                          payload,n,"application/octet-stream",&body,&status);
    *bytes=body.size;
    if(err!=ESP_OK || !body.size || body.size%2){
        ESP_LOGW("speech","HTTP%d bytes=%u",status,(unsigned)body.size);
        return ESP_FAIL;
    }
    return ESP_OK;
}
