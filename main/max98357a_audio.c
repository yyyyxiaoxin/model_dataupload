#include "max98357a_audio.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MAX98357A_BCLK_GPIO GPIO_NUM_12
#define MAX98357A_LRCLK_GPIO GPIO_NUM_13
#define MAX98357A_DIN_GPIO GPIO_NUM_14
#define MAX98357A_SD_GPIO GPIO_NUM_15
#define AUDIO_SAMPLE_RATE_HZ 16000
#define TEST_TONE_FREQUENCY_HZ 1000
#define TEST_TONE_DURATION_MS 500
#define TEST_TONE_AMPLITUDE 2000
#define TEST_TONE_FRAMES_PER_WRITE 64

static const char *TAG = "max98357a";
static i2s_chan_handle_t s_tx_channel;
static bool s_initialized;

volatile uint8_t glove_volume=12;
esp_err_t max98357a_stream_begin(void)
{
    if (!s_initialized) return ESP_ERR_INVALID_STATE;
    return gpio_set_level(MAX98357A_SD_GPIO, 1);
}

// Boost quiet speech by 12 dB. Above half scale use a smooth knee
// with unit slope at the join and full scale at the largest PCM input.
// Apply the user's volume last so mute and the output ceiling still hold.
static int16_t speech_output(int16_t sample, uint8_t volume)
{
    int32_t x = (int32_t)sample * 4;
    int32_t magnitude = x < 0 ? -x : x;
    if (magnitude > 16384) {
        int32_t over = magnitude - 16384;
        magnitude = 16384 + (uint32_t)over * 19115U / (over + 19115U);
        if (magnitude > 32767) magnitude = 32767;
    }
    return (int16_t)((x < 0 ? -magnitude : magnitude) * volume / 100);
}

static esp_err_t write_pcm(const int16_t *samples, size_t count, bool speech)
{
    if (!s_initialized || !samples) return ESP_ERR_INVALID_ARG;
    int16_t stereo[256];
    for (size_t pos = 0; pos < count;) {
        size_t frames = count-pos;
        if (frames > 128) frames = 128;
        uint8_t volume = glove_volume;
        for (size_t i = 0; i < frames; ++i) {
            int16_t sample = samples[pos+i];
            stereo[2*i] = stereo[2*i+1] = speech ? speech_output(sample, volume)
                                                : (int32_t)sample * volume / 100;
        }
        size_t sent = 0, bytes = frames * 4;
        while (sent < bytes) {
            size_t written = 0;
            esp_err_t err = i2s_channel_write(s_tx_channel, (uint8_t *)stereo+sent, bytes-sent, &written, 1000);
            if (err != ESP_OK || written == 0) return err == ESP_OK ? ESP_FAIL : err;
            sent += written;
        }
        pos += frames;
    }
    return ESP_OK;
}

esp_err_t max98357a_stream_pcm(const int16_t *samples, size_t count)
{
    return write_pcm(samples, count, true);
}

esp_err_t max98357a_prompt_pcm(const int16_t *samples, size_t count)
{
    return write_pcm(samples, count, false);
}

void max98357a_stream_end(void)
{
    if (!s_initialized) return;
    int16_t silence[1024] = {0};
    size_t written = 0;
    i2s_channel_write(s_tx_channel, silence, sizeof(silence), &written, 1000);
    vTaskDelay(pdMS_TO_TICKS(40));
    gpio_set_level(MAX98357A_SD_GPIO, 0);
}

static uint16_t le16(const uint8_t *p){return p[0]|((uint16_t)p[1]<<8);}
static uint32_t le32(const uint8_t *p){return p[0]|((uint32_t)p[1]<<8)|((uint32_t)p[2]<<16)|((uint32_t)p[3]<<24);}

esp_err_t max98357a_play_wav(const uint8_t *data,size_t length)
{
    if(!s_initialized||!data||length<44||memcmp(data,"RIFF",4)||memcmp(data+8,"WAVE",4))return ESP_ERR_INVALID_ARG;
    if((uint64_t)le32(data+4)+8>length)return ESP_ERR_INVALID_SIZE;
    size_t offset=12,pcm_size=0;const uint8_t *pcm=NULL;bool format=false;
    while(offset+8<=length){
        uint32_t size=le32(data+offset+4);size_t begin=offset+8;
        if((uint64_t)begin+size>length)return ESP_ERR_INVALID_SIZE;
        if(!memcmp(data+offset,"fmt ",4)){
            if(size<16||le16(data+begin)!=1||le16(data+begin+2)!=1||le32(data+begin+4)!=16000||
               le32(data+begin+8)!=32000||le16(data+begin+12)!=2||le16(data+begin+14)!=16)return ESP_ERR_NOT_SUPPORTED;
            format=true;
        }else if(!memcmp(data+offset,"data",4)){pcm=data+begin;pcm_size=size;}
        offset=begin+size+(size&1);
    }
    if(!format||!pcm||!pcm_size||(pcm_size&1)||pcm_size>16000*2*5)return ESP_ERR_INVALID_SIZE;
    ESP_RETURN_ON_ERROR(gpio_set_level(MAX98357A_SD_GPIO,1),TAG,"Enable amplifier failed");
    int16_t stereo[128*2];esp_err_t err=ESP_OK;
    for(size_t pos=0;pos<pcm_size;){
        size_t frames=(pcm_size-pos)/2;if(frames>128)frames=128;
        for(size_t i=0;i<frames;i++){
            int16_t sample=(int16_t)le16(pcm+pos+i*2);
            // WAV ismono, hardwareI2Sisstereo: duplicateeachsampleintobothslots.
            sample=speech_output(sample, glove_volume);stereo[i*2]=sample;stereo[i*2+1]=sample;
        }
        size_t bytes=frames*4,sent=0;
        while(sent<bytes){size_t written=0;err=i2s_channel_write(s_tx_channel,(uint8_t*)stereo+sent,bytes-sent,&written,1000);
            if(err!=ESP_OK||written==0){err=ESP_FAIL;goto done;}sent+=written;}
        pos+=frames*2;
    }
    memset(stereo,0,sizeof(stereo));
    {size_t written=0;i2s_channel_write(s_tx_channel,stereo,sizeof(stereo),&written,1000);}
    vTaskDelay(pdMS_TO_TICKS(20));
done:
    gpio_set_level(MAX98357A_SD_GPIO,0);
    ESP_LOGI(TAG,"WAV playback finished: PCM bytes=%u status=%s",(unsigned)pcm_size,esp_err_to_name(err));
    return err;
}

esp_err_t max98357a_audio_init(void)
{
    if (s_initialized) return ESP_OK;

    gpio_config_t sd_config = {
        .pin_bit_mask = 1ULL << MAX98357A_SD_GPIO,
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_RETURN_ON_ERROR(gpio_config(&sd_config), TAG, "配置SD引脚失败");
    ESP_RETURN_ON_ERROR(gpio_set_level(MAX98357A_SD_GPIO, 0), TAG, "关闭功放失败");

    i2s_chan_config_t channel_config =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_AUTO, I2S_ROLE_MASTER);
    channel_config.auto_clear_after_cb=true;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&channel_config, &s_tx_channel, NULL),
                        TAG, "创建I2S发送通道失败");

    i2s_std_config_t standard_config = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_SAMPLE_RATE_HZ),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = MAX98357A_BCLK_GPIO,
            .ws = MAX98357A_LRCLK_GPIO,
            .dout = MAX98357A_DIN_GPIO,
            .din = I2S_GPIO_UNUSED,
        },
    };

    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_tx_channel, &standard_config),
                        TAG, "初始化I2S失败");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_tx_channel), TAG, "启用I2S失败");

    s_initialized = true;
    ESP_LOGI(TAG, "I2S已初始化: BCLK=%d LRCLK=%d DIN=%d SD=%d",
             MAX98357A_BCLK_GPIO, MAX98357A_LRCLK_GPIO,
             MAX98357A_DIN_GPIO, MAX98357A_SD_GPIO);
    return ESP_OK;
}

esp_err_t max98357a_play_test_tone(void)
{
    ESP_RETURN_ON_FALSE(s_initialized, ESP_ERR_INVALID_STATE,
                        TAG, "音频模块尚未初始化");

    static const int16_t sine_cycle[16] = {
        0, 765, 1414, 1848, 2000, 1848, 1414, 765,
        0, -765, -1414, -1848, -2000, -1848, -1414, -765,
    };
    int16_t stereo[TEST_TONE_FRAMES_PER_WRITE * 2];

    ESP_RETURN_ON_ERROR(gpio_set_level(MAX98357A_SD_GPIO, 1),
                        TAG, "启用功放失败");
    vTaskDelay(pdMS_TO_TICKS(10));

    size_t total_frames = AUDIO_SAMPLE_RATE_HZ * TEST_TONE_DURATION_MS / 1000;
    size_t sent_frames = 0;
    while (sent_frames < total_frames) {
        size_t frames = total_frames - sent_frames;
        if (frames > TEST_TONE_FRAMES_PER_WRITE) frames = TEST_TONE_FRAMES_PER_WRITE;
        for (size_t frame = 0; frame < frames; ++frame) {
            int16_t sample = (int32_t)sine_cycle[(sent_frames + frame) % 16] *
                             TEST_TONE_AMPLITUDE / 2000;
            stereo[frame * 2] = sample;
            stereo[frame * 2 + 1] = sample;
        }

        size_t written = 0;
        esp_err_t ret = i2s_channel_write(s_tx_channel, stereo,
                                          frames * 2 * sizeof(int16_t),
                                          &written, portMAX_DELAY);
        if (ret != ESP_OK) {
            gpio_set_level(MAX98357A_SD_GPIO, 0);
            return ret;
        }
        sent_frames += written / (2 * sizeof(int16_t));
        if (written == 0) {
            gpio_set_level(MAX98357A_SD_GPIO, 0);
            return ESP_FAIL;
        }
    }

    memset(stereo, 0, sizeof(stereo));
    for (int i = 0; i < 4; ++i) {
        size_t written = 0;
        i2s_channel_write(s_tx_channel, stereo, sizeof(stereo), &written, 1000);
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_RETURN_ON_ERROR(gpio_set_level(MAX98357A_SD_GPIO, 0),
                        TAG, "关闭功放失败");

    ESP_LOGI(TAG, "已发送%d Hz测试音，持续%d ms，请确认扬声器是否发声",
             TEST_TONE_FREQUENCY_HZ, TEST_TONE_DURATION_MS);
    return ESP_OK;
}
