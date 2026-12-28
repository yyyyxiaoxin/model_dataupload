#include "local_tts.h"
#include "max98357a_audio.h"
#include "esp_timer.h"
#include "esp_log.h"
#include <string.h>

volatile uint8_t local_speed=2, local_timbre=0, local_dual=0;
#ifndef GLOVE_HAND_RIGHT
#include "esp_partition.h"
#include "esp_tts.h"
#include "esp_tts_voice_template.h"

static const char *TAG = "local_tts";
static esp_tts_handle_t engines[2];
static esp_partition_mmap_handle_t mappings[2];

static esp_err_t load_voice(unsigned id)
{
    const esp_partition_t *part=esp_partition_find_first(ESP_PARTITION_TYPE_DATA,
        ESP_PARTITION_SUBTYPE_DATA_FAT,id?"voice_xiaole":"voice_data");
    if(!part)return ESP_ERR_NOT_FOUND;
    const void *data=NULL;
    esp_err_t err=esp_partition_mmap(part,0,part->size,ESP_PARTITION_MMAP_DATA,&data,&mappings[id]);
    if(err!=ESP_OK)return err;
    if(!memcmp(data,id?"xiaole_":"xiaoxin_",id?7:8)){
        esp_tts_voice_t *voice=esp_tts_voice_set_init(&esp_tts_voice_template,(void*)data);
        if(voice){
            engines[id]=esp_tts_create(voice);
            if(engines[id])return ESP_OK;
            esp_tts_voice_set_free(voice);
        }
    }
    esp_partition_munmap(mappings[id]);
    return ESP_ERR_INVALID_RESPONSE;
}

esp_err_t local_tts_init(void)
{
    if(engines[0])return ESP_OK;
    esp_err_t err=load_voice(0);
    if(err!=ESP_OK)return err;
    local_dual=load_voice(1)==ESP_OK;
    ESP_LOGI(TAG,"TTS_READY xiaoxin_small=1 xiaole=%d",local_dual);
    return ESP_OK;
}

// Return pause in milliseconds and consume only recognized punctuation.
static unsigned boundary(const char *s, size_t i, size_t *width)
{
    const char *p=s+i;
    *width=1;
    if(*p=='.' && i && s[i-1]>='0' && s[i-1]<='9' && p[1]>='0' && p[1]<='9')return 0;
    if(strchr(".!?\n\r",*p))return 260;
    if(strchr(",;:",*p))return 140;
    *width=3;
    if(!strncmp(p,"。",3)||!strncmp(p,"！",3)||!strncmp(p,"？",3)||!strncmp(p,"…",3))return 260;
    if(!strncmp(p,"、",3))return 90;
    if(!strncmp(p,"，",3)||!strncmp(p,"；",3)||!strncmp(p,"：",3))return 140;
    *width=1;
    return 0;
}

static esp_err_t speak(unsigned id,const char *text,local_tts_stats_t *stats)
{
    if(!text || !*text || strlen(text)>720 || !stats || id>1)return ESP_ERR_INVALID_ARG;
    memset(stats,0,sizeof(*stats));
    esp_err_t err=local_tts_init();
    if(err!=ESP_OK)return err;
    esp_tts_handle_t tts=engines[id];
    if(!tts)return ESP_ERR_NOT_FOUND;
    const unsigned speed=local_speed;
    char buf[721];
    strcpy(buf,text);
    int64_t started=esp_timer_get_time(), synth=0;
    unsigned pause=0;
    bool active=false;
    static const int16_t silence[160]={0};
    size_t n=strlen(buf),start=0;
    for(size_t i=0;i<=n;){
        size_t width=1;
        unsigned gap=i<n?boundary(buf,i,&width):0;
        if(i<n && !gap){++i;continue;}
        buf[i]=0;
        char *phrase=buf+start;
        while(*phrase==' '||*phrase=='\t')++phrase;
        if(*phrase){
            int64_t before=esp_timer_get_time();
            esp_tts_stream_reset(tts);
            if(!esp_tts_parse_chinese(tts,phrase)){err=ESP_ERR_INVALID_ARG;break;}
            synth+=esp_timer_get_time()-before;
            for(;;){
                int len=0;
                before=esp_timer_get_time();
                short *pcm=esp_tts_stream_play(tts,&len,speed);
                synth+=esp_timer_get_time()-before;
                if(!len)break;
                if(!pcm || len<0 || (uint32_t)len>16000*30-stats->samples){err=ESP_ERR_INVALID_SIZE;goto done;}
                if(!active){
                    stats->first_pcm_ms=(esp_timer_get_time()-started)/1000;
                    err=max98357a_stream_begin();
                    if(err!=ESP_OK)goto done;
                    active=true;
                    stats->first_i2s_us=esp_timer_get_time();
                }else while(pause>=10){
                    err=max98357a_stream_pcm(silence,160);
                    if(err!=ESP_OK)goto done;
                    pause-=10;
                }
                pause=0;
                err=max98357a_stream_pcm(pcm,len);
                if(err!=ESP_OK)goto done;
                stats->samples+=len;
            }
        }
        if(gap>pause)pause=gap;
        start=i+=width;
    }
done:
    if(active)max98357a_stream_end();
    esp_tts_stream_reset(tts);
    stats->synthesis_ms=synth/1000;
    stats->playback_ms=(esp_timer_get_time()-started)/1000;
    if(!stats->samples && err==ESP_OK)err=ESP_FAIL;
    ESP_LOGI(TAG,"LOCAL_TTS_DONE voice=%u speed=%u first=%lu play=%lu status=%s",id,speed,
        (unsigned long)stats->first_pcm_ms,(unsigned long)stats->playback_ms,esp_err_to_name(err));
    return err;
}
esp_err_t local_tts_speak(const char *text, local_tts_stats_t *stats)
{
    return speak(local_timbre && local_dual,text,stats);
}
esp_err_t local_tts_preview(unsigned voice,local_tts_stats_t *stats)
{
    return speak(voice,"你好，请问车站在哪里？谢谢你的帮助。",stats);
}
#else
esp_err_t local_tts_preview(unsigned voice,local_tts_stats_t *stats){return ESP_ERR_NOT_SUPPORTED;}
esp_err_t local_tts_init(void) { return ESP_ERR_NOT_SUPPORTED; }
esp_err_t local_tts_speak(const char *text, local_tts_stats_t *stats) { (void)text; (void)stats; return ESP_ERR_NOT_SUPPORTED; }
#endif
