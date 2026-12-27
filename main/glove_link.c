#include "glove_link.h"
#ifdef GLOVE_DEMO
#include "test_config.h"
#ifndef DEMO_GLASS_MAC
#define DEMO_GLASS_MAC {0}
#endif
#endif

#include <inttypes.h>
#include <stddef.h>
#include <string.h>

#include "board_config.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_now.h"
#include "voice_wire.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "glove_identity.h"
#include "glove_recording.h"
#include "glove_sync.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

/*
 * 左右手 ESP-NOW 帧格式（v2，232 字节，小于 250 字节上限）：
 *   magic/version/hand/session/sequence/timestamp_ms/valid_mask/mag_mask
 *   + 11 路原始 int16 数据。
 *
 * 数据排列与云端 frames 数组完全一致：
 *   CH0..CH9 : ax,ay,az,gx,gy,gz
 *   CH10     : ax,ay,az,gx,gy,gz,mx,my,mz
 */
#define GL_LINK_MAGIC    0x314C5647u   /* "GVL1" */
#define GL_LINK_VERSION  2u
#define GL_VALUE_COUNT   (IMU_MPU6050_COUNT * 6 + 9)

/* 控制包：左手 -> 右手，开始/停止录制；录制期间每秒一次心跳。 */
#define GL_CONTROL_MAGIC   0x324C5647u   /* "GVL2" */
#define GL_CONTROL_VERSION 1u
#define GL_CONTROL_START   1u
#define GL_CONTROL_STOP    2u
#define GL_CONTROL_IMU_CHECK 3u
#define GL_CONTROL_IMU_CHECK_ACK 4u
#define GL_CONTROL_STOP_ACK 5u
#define GL_CONTROL_REPLAY 6u
#define GL_CONTROL_TIMEOUT_MS 5000u
#define GL_REPLAY_PER_SCAN 8u
#define GL_REPLAY_MAX_SCANS 4u

typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  type;
    uint8_t  hand;       /* 发送方手别，右手只接受 left */
    uint8_t  reserved;
    uint64_t recording;
    uint32_t heartbeat;
    uint32_t reserved2;
} glove_link_control_t;

_Static_assert(offsetof(glove_link_control_t, recording) == 8,
               "unexpected control packet layout");
_Static_assert(sizeof(glove_link_control_t) == 24,
               "unexpected control packet size");

/*
 * 不强制 packed：字段顺序已按自然对齐排列（无内部填充），左右手固件使用
 * 同一编译器和目标平台，布局一致；这样也能安全地把 values 的地址传给
 * 解包函数（GCC 12+ 对 packed 成员取地址会报 -Werror=address-of-packed-member）。
 */
typedef struct {
    uint32_t magic;
    uint8_t  version;
    uint8_t  hand;
    uint16_t reserved;
    uint64_t session;
    uint32_t sequence;
    uint32_t valid_mask;
    int64_t  timestamp_ms;
    uint32_t mag_mask;
    int64_t source_us, aligned_us, scheduled_us, clock_offset_us;
    uint32_t scan_us, sync_rtt_us, sync_age_ms;
    uint32_t sync_valid;
    int16_t  values[GL_VALUE_COUNT];
} glove_link_packet_t;

_Static_assert(offsetof(glove_link_packet_t, values) == 88,
               "unexpected ESP-NOW packet layout");
_Static_assert(sizeof(glove_link_packet_t) == 232,
               "unexpected ESP-NOW packet size");
_Static_assert(sizeof(glove_link_packet_t) <= ESP_NOW_MAX_DATA_LEN,
               "ESP-NOW frame exceeds v1 payload limit");

#if CONFIG_GLOVE_HAND_LEFT
#define GL_EXPECTED_HAND      GLOVE_HAND_ID_RIGHT
#define GL_EXPECTED_HAND_NAME "right"
#else
#define GL_EXPECTED_HAND      GLOVE_HAND_ID_LEFT
#define GL_EXPECTED_HAND_NAME "left"
#endif

static const char *TAG = "glove_link";

static const uint8_t s_broadcast[ESP_NOW_ETH_ALEN] = {
    0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
};

static bool s_ready;
static glove_link_rx_cb_t s_rx_cb;

#if CONFIG_GLOVE_HAND_RIGHT
static uint32_t s_tx_frames;
static uint32_t s_tx_errors;
static glove_link_packet_t s_previous_packet;
static glove_link_packet_t *s_replay_frames;
static uint32_t s_first_sequence;
static glove_link_control_t s_stop_reply;
#endif
static uint32_t s_rx_frames;
static uint32_t s_rx_gaps;
static uint32_t s_rx_invalid;
static uint32_t s_last_sequence;
static bool s_have_last_sequence;
static uint64_t s_last_frame_session;

#if CONFIG_GLOVE_HAND_LEFT
static uint32_t s_control_sequence;
static bool s_last_control_active;
static uint64_t s_last_control_id;
static portMUX_TYPE s_health_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_health_request_id;
static uint32_t s_health_expected_id;
static uint16_t s_remote_detected_mask;
static uint16_t s_remote_live_mask;
static bool s_health_reply_ready;
static portMUX_TYPE s_stop_lock = portMUX_INITIALIZER_UNLOCKED;
static uint64_t s_expected_stop_session;
static bool s_stop_ack_received;
static glove_link_stop_ack_t s_stop_ack;
#else
static portMUX_TYPE s_control_lock = portMUX_INITIALIZER_UNLOCKED;
static uint32_t s_last_control_ms;
static uint64_t s_requested_session;
static uint64_t s_pending_stop;
static uint64_t s_last_stopped_session;
static glove_link_control_t s_pending_replay;
#endif

#if CONFIG_GLOVE_HAND_RIGHT
static uint32_t channel_mask(const imu_frame_t *frame, bool mag)
{
    uint32_t mask = 0;
    for (int ch = 0; ch < IMU_TOTAL_CHANNELS; ++ch) {
        bool set = mag ? frame->channel[ch].has_mag : frame->channel[ch].valid;
        if (set) {
            mask |= 1u << ch;
        }
    }
    return mask;
}

static void fill_values(const imu_frame_t *frame, int16_t *values)
{
    unsigned index = 0;
    for (int ch = 0; ch < IMU_MPU6050_COUNT; ++ch) {
        const imu_channel_data_t *data = &frame->channel[ch];
        values[index++] = data->ax;
        values[index++] = data->ay;
        values[index++] = data->az;
        values[index++] = data->gx;
        values[index++] = data->gy;
        values[index++] = data->gz;
    }
    const imu_channel_data_t *data = &frame->channel[IMU_ICM20948_INDEX];
    values[index++] = data->ax;
    values[index++] = data->ay;
    values[index++] = data->az;
    values[index++] = data->gx;
    values[index++] = data->gy;
    values[index++] = data->gz;
    values[index++] = data->mx;
    values[index++] = data->my;
    values[index++] = data->mz;
}
#endif /* CONFIG_GLOVE_HAND_RIGHT */

static void unpack_values(const int16_t *values, imu_frame_t *frame)
{
    unsigned index = 0;
    for (int ch = 0; ch < IMU_MPU6050_COUNT; ++ch) {
        imu_channel_data_t *data = &frame->channel[ch];
        data->ax = values[index++];
        data->ay = values[index++];
        data->az = values[index++];
        data->gx = values[index++];
        data->gy = values[index++];
        data->gz = values[index++];
    }
    imu_channel_data_t *data = &frame->channel[IMU_ICM20948_INDEX];
    data->ax = values[index++];
    data->ay = values[index++];
    data->az = values[index++];
    data->gx = values[index++];
    data->gy = values[index++];
    data->gz = values[index++];
    data->mx = values[index++];
    data->my = values[index++];
    data->mz = values[index++];
}

static void handle_frame(const esp_now_recv_info_t *info, const uint8_t *data, int len,
                          int64_t received_us)
{
    if (len != (int)sizeof(glove_link_packet_t)) {
        ++s_rx_invalid;
        return;
    }

    const glove_link_packet_t *packet = (const glove_link_packet_t *)data;
    if (packet->magic != GL_LINK_MAGIC || packet->version != GL_LINK_VERSION) {
        ++s_rx_invalid;
        return;
    }
    /* 只接收对侧手的数据；自己的广播不会被回环，但防止拿错固件时混流。 */
    if (packet->hand != (uint8_t)GL_EXPECTED_HAND) {
        return;
    }

    imu_frame_t frame = {0};
    frame.sequence = packet->sequence;
    frame.timestamp_ms = packet->timestamp_ms;
    frame.source_us = packet->source_us;
    frame.aligned_us = packet->aligned_us;
    frame.scheduled_us = packet->scheduled_us;
    frame.clock_offset_us = packet->clock_offset_us;
    frame.scan_us = packet->scan_us;
    frame.sync_rtt_us = packet->sync_rtt_us;
    frame.sync_age_ms = packet->sync_age_ms;
    frame.sync_valid = packet->sync_valid != 0;
    unpack_values(packet->values, &frame);
    for (int ch = 0; ch < IMU_TOTAL_CHANNELS; ++ch) {
        frame.channel[ch].valid = (packet->valid_mask >> ch) & 1u;
    }
    frame.channel[IMU_ICM20948_INDEX].has_mag =
        (packet->mag_mask >> IMU_ICM20948_INDEX) & 1u;

    /*
     * 新录制 session 的第一帧不要把上一段录制的序号差算作丢帧；
     * 右手只在上传时发送，非录制期间的采集序号本来就会跳。
     */
    if (packet->session != s_last_frame_session) {
        s_last_frame_session = packet->session;
        s_have_last_sequence = false;
    }

    ++s_rx_frames;
    if (!s_have_last_sequence) {
        s_last_sequence = packet->sequence;
        s_have_last_sequence = true;
    } else if ((int32_t)(packet->sequence - s_last_sequence) > 0) {
        s_rx_gaps += packet->sequence - s_last_sequence - 1;
        s_last_sequence = packet->sequence;
    }

    if (s_rx_frames == 1 || (s_rx_frames % 500) == 0) {
        /* Includes scan remainder and scheduling; not pure radio flight time. */
        int64_t sample_age_us = frame.sync_valid ? received_us - frame.aligned_us : -1;
        ESP_LOGI(TAG, "接收远端帧 %" PRIu32 "，累计向前跳过序号 %" PRIu32 "，无效 %" PRIu32
                 "，session=%016" PRIx64 "，sync_valid=%d，采样中点至接收估计=%" PRId64 " us",
                 s_rx_frames, s_rx_gaps, s_rx_invalid, packet->session,
                 frame.sync_valid, sample_age_us);
    }

    if (s_rx_cb != NULL) {
        s_rx_cb(info->src_addr, packet->session, &frame);
    }
}

static void handle_control(const uint8_t *data, int len)
{
    if (len != (int)sizeof(glove_link_control_t)) {
        ++s_rx_invalid;
        return;
    }

    const glove_link_control_t *control = (const glove_link_control_t *)data;
    if (control->magic != GL_CONTROL_MAGIC ||
        control->version != GL_CONTROL_VERSION) {
        ++s_rx_invalid;
        return;
    }
#if CONFIG_GLOVE_HAND_RIGHT
    if (control->type == GL_CONTROL_IMU_CHECK &&
        control->hand == (uint8_t)GLOVE_HAND_ID_LEFT) {
        uint16_t detected = 0;
        uint16_t live = 0;
        imu_get_health_masks(&detected, &live);
        glove_link_control_t reply = {
            .magic = GL_CONTROL_MAGIC,
            .version = GL_CONTROL_VERSION,
            .type = GL_CONTROL_IMU_CHECK_ACK,
            .hand = (uint8_t)GLOVE_HAND_ID_RIGHT,
            .recording = (uint64_t)detected | ((uint64_t)live << 16),
            .heartbeat = control->heartbeat,
        };
        esp_now_send(s_broadcast, (const uint8_t *)&reply, sizeof(reply));
        return;
    }
    if (control->hand != (uint8_t)GLOVE_HAND_ID_LEFT || control->recording == 0) {
        return;
    }
    portENTER_CRITICAL(&s_control_lock);
    if (control->type == GL_CONTROL_START) {
        if (control->recording != s_last_stopped_session && control->recording != s_pending_stop) {
            s_requested_session = control->recording;
            s_last_control_ms = (uint32_t)(esp_timer_get_time() / 1000);
        }
    } else if (control->type == GL_CONTROL_STOP &&
               (control->recording == s_requested_session ||
                (s_requested_session == 0 && control->recording == s_last_stopped_session))) {
        s_pending_stop = control->recording;
    } else if (control->type == GL_CONTROL_REPLAY && control->reserved2 != 0 &&
               s_requested_session == 0 && control->recording == s_last_stopped_session) {
        /* One mailbox slot is enough. The latest request omits recovered frames. */
        s_pending_replay = *control;
    }
    portEXIT_CRITICAL(&s_control_lock);
#else
    if (control->type == GL_CONTROL_STOP_ACK && control->hand == (uint8_t)GLOVE_HAND_ID_RIGHT &&
        control->recording != 0 && control->reserved <= 1) {
        portENTER_CRITICAL(&s_stop_lock);
        if (control->recording == s_expected_stop_session) {
            s_stop_ack = (glove_link_stop_ack_t){
                .has_frames = control->reserved == 1,
                .first_sequence = control->heartbeat,
                .last_sequence = control->reserved2,
            };
            s_stop_ack_received = true;
        }
        portEXIT_CRITICAL(&s_stop_lock);
        return;
    }
    if (control->type == GL_CONTROL_IMU_CHECK_ACK &&
        control->hand == (uint8_t)GLOVE_HAND_ID_RIGHT) {
        portENTER_CRITICAL(&s_health_lock);
        if (control->heartbeat == s_health_expected_id) {
            s_remote_detected_mask = (uint16_t)(control->recording & 0xffffu);
            s_remote_live_mask = (uint16_t)((control->recording >> 16) & 0xffffu);
            s_health_reply_ready = true;
        }
        portEXIT_CRITICAL(&s_health_lock);
    }
#endif
}


#ifdef GLOVE_DEMO
typedef struct __attribute__((packed)) {
    int64_t received_us;
    uint8_t payload[20]; // int64 sample time, six int16 axes
} head_sample_t;
static head_sample_t *head_ring;
static uint32_t head_next;
static portMUX_TYPE head_lock = portMUX_INITIALIZER_UNLOCKED;

size_t head_encode(uint8_t *out, int64_t start, int64_t stop)
{
    portENTER_CRITICAL(&head_lock);
    uint32_t end = head_next;
    portEXIT_CRITICAL(&head_lock);
    uint32_t count = 0;
    for (uint32_t i = end > HEAD_CAPACITY ? end - HEAD_CAPACITY : 0; i < end; ++i) {
        portENTER_CRITICAL(&head_lock);
        head_sample_t sample = head_ring[i % HEAD_CAPACITY];
        portEXIT_CRITICAL(&head_lock);
        if (sample.received_us < start - 100000 || sample.received_us > stop + 100000) continue;
        memcpy(out + 8 + count * sizeof(sample), &sample, sizeof(sample));
        ++count;
    }
    ESP_LOGI(TAG, "HEAD_CAPTURE frames=%u", (unsigned)count);
    if (!count) return 0;
    memcpy(out, "GHD1", 4);
    memcpy(out + 4, &count, 4);
    return 8 + count * sizeof(head_sample_t);
}
#endif

static void link_recv_cb(const esp_now_recv_info_t *info, const uint8_t *data, int len)
{
    int64_t received_us = esp_timer_get_time();
    if (info == NULL || data == NULL || len < (int)sizeof(uint32_t)) {
        ++s_rx_invalid;
        return;
    }

    uint32_t magic;
    memcpy(&magic, data, sizeof(magic));
#ifdef GLOVE_DEMO
#if defined(DEMO_RADIO_KEY) && CONFIG_GLOVE_HAND_LEFT
    if(magic==VOICE_MAGIC && len==sizeof(voice_packet_t)){
        static const uint8_t glasses[6]=DEMO_GLASS_MAC;
        extern void voice_receive(const uint8_t *);
        if(!memcmp(info->src_addr,glasses,6))voice_receive(data);
        return;
    }
#endif
    if (magic == 0x31444847) {
        static const uint8_t glasses[6] = DEMO_GLASS_MAC;
        if (len != 24 || memcmp(info->src_addr, glasses, 6)) return;
        head_sample_t sample = {.received_us = received_us};
        memcpy(sample.payload, data + 4, sizeof(sample.payload));
        portENTER_CRITICAL(&head_lock);
        head_ring[head_next++ % HEAD_CAPACITY] = sample;
        portEXIT_CRITICAL(&head_lock);
        return;
    }
#endif
    if (magic == GLOVE_SYNC_MAGIC) {
        glove_sync_receive(data, len, received_us);
    } else if (magic == GL_LINK_MAGIC) {
        handle_frame(info, data, len, received_us);
    } else if (magic == GL_CONTROL_MAGIC) {
        handle_control(data, len);
    } else {
        ++s_rx_invalid;
    }
}

esp_err_t glove_link_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

#ifdef GLOVE_DEMO
    head_ring = heap_caps_calloc(HEAD_CAPACITY, sizeof(head_sample_t), MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!head_ring) return ESP_ERR_NO_MEM;
#endif
    ESP_RETURN_ON_ERROR(esp_now_init(), TAG, "ESP-NOW 初始化失败");
    ESP_RETURN_ON_ERROR(esp_now_register_recv_cb(link_recv_cb), TAG,
                        "注册 ESP-NOW 接收回调失败");

    esp_now_peer_info_t peer = {0};
#if defined(DEMO_RADIO_KEY) && CONFIG_GLOVE_HAND_LEFT
    static const uint8_t target[6]=DEMO_GLASS_MAC, key[16]=DEMO_RADIO_KEY;
    memcpy(peer.peer_addr,target,6);
    memcpy(peer.lmk,key,16);
    peer.encrypt=true;
    peer.ifidx=WIFI_IF_STA;
    ESP_RETURN_ON_ERROR(esp_now_add_peer(&peer),TAG,"voice peer");
    memset(&peer,0,sizeof(peer));
#endif
    memcpy(peer.peer_addr, s_broadcast, ESP_NOW_ETH_ALEN);
    peer.channel = 0;              /* 跟随当前 Wi-Fi 信道 */
    peer.ifidx = WIFI_IF_STA;
    peer.encrypt = false;

    esp_err_t err = esp_now_add_peer(&peer);
    if (err != ESP_OK && err != ESP_ERR_ESPNOW_EXIST) {
        ESP_LOGE(TAG, "添加 ESP-NOW 广播 peer 失败: %s", esp_err_to_name(err));
        return err;
    }

#if CONFIG_GLOVE_HAND_RIGHT
    s_replay_frames = heap_caps_calloc(GLOVE_RECORD_BUFFER_FRAMES, sizeof(*s_replay_frames),
                                      MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    ESP_RETURN_ON_FALSE(s_replay_frames != NULL, ESP_ERR_NO_MEM, TAG, "无法分配缺帧重传缓存");
#endif

    s_ready = true;
    ESP_LOGI(TAG, "ESP-NOW 就绪：本机=%s，等待=%s，帧长=%u 字节；录制 session 由左手分配",
             GLOVE_HAND_NAME, GL_EXPECTED_HAND_NAME,
             (unsigned)sizeof(glove_link_packet_t));
    return ESP_OK;
}

#if CONFIG_GLOVE_HAND_RIGHT
static void replay_requested_frames(glove_link_control_t *request)
{
    if (!request->reserved2 || request->recording != s_stop_reply.recording ||
        s_stop_reply.reserved == 0) {
        request->reserved2 = 0;
        return;
    }

    uint32_t missing = request->reserved2;
    unsigned sent = 0;
    while (missing && sent < GL_REPLAY_PER_SCAN) {
        const uint32_t bit = (uint32_t)__builtin_ctz(missing);
        const uint32_t sequence = request->heartbeat + bit;
        const uint32_t offset = sequence - s_stop_reply.heartbeat;
        if (offset < GLOVE_RECORD_BUFFER_FRAMES) {
            const glove_link_packet_t *saved = &s_replay_frames[offset];
            if (saved->session == request->recording && saved->sequence == sequence) {
                if (esp_now_send(s_broadcast, (const uint8_t *)saved, sizeof(*saved)) != ESP_OK) break;
                ++sent;
            }
        }
        missing &= missing - 1;
    }
    ESP_LOGD(TAG, "重传 session=%016" PRIx64 " base=%" PRIu32 " mask=%08" PRIx32
             " queued=%u remaining=%08" PRIx32,
             request->recording, request->heartbeat, request->reserved2, sent, missing);
    request->reserved2 = missing;
}
#endif

void glove_link_service_recording(void)
{
#if CONFIG_GLOVE_HAND_RIGHT
    static glove_link_control_t replay_remaining;
    static unsigned replay_scans_left;
    portENTER_CRITICAL(&s_control_lock);
    const uint64_t stopped = s_pending_stop;
    s_pending_stop = 0;
    if (stopped != 0) {
        if (s_requested_session == stopped) s_requested_session = 0;
        s_last_stopped_session = stopped;
    }
    const uint64_t requested = s_requested_session;
    const uint32_t last_control_ms = s_last_control_ms;
    const glove_link_control_t replay = s_pending_replay;
    s_pending_replay.type = 0;
    portEXIT_CRITICAL(&s_control_lock);

    if (stopped != 0) {
        if (s_stop_reply.recording != stopped) {
            const bool has_frames = s_previous_packet.session == stopped;
            /* Wire layout reuses fields by type: reserved = frame flag,
             * heartbeat = first sequence, reserved2 = last sequence. */
            s_stop_reply = (glove_link_control_t){
                .magic = GL_CONTROL_MAGIC,
                .version = GL_CONTROL_VERSION,
                .type = GL_CONTROL_STOP_ACK,
                .hand = (uint8_t)GLOVE_HAND_ID_RIGHT,
                .reserved = has_frames,
                .recording = stopped,
                .heartbeat = has_frames ? s_first_sequence : 0,
                .reserved2 = has_frames ? s_previous_packet.sequence : 0,
            };
        }
        if (s_previous_packet.session == stopped) {
            (void)esp_now_send(s_broadcast, (const uint8_t *)&s_previous_packet, sizeof(s_previous_packet));
        }
        (void)esp_now_send(s_broadcast, (const uint8_t *)&s_stop_reply, sizeof(s_stop_reply));
    }

    if (requested == 0) {
        if (replay.type == GL_CONTROL_REPLAY) {
            replay_remaining = replay;
            replay_scans_left = GL_REPLAY_MAX_SCANS;
        }
        if (replay_scans_left && replay_remaining.reserved2) {
            --replay_scans_left;
            replay_requested_frames(&replay_remaining);
        }
    } else {
        replay_scans_left = 0;
    }

    uint64_t active = 0;
    glove_recording_get(&active);
    uint64_t next = requested;
    const uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
    if (requested != 0 && (uint32_t)(now_ms - last_control_ms) > GL_CONTROL_TIMEOUT_MS) {
        if (active != 0) ESP_LOGW(TAG, "超过%u ms未收到左手录制心跳，右手停止发送", GL_CONTROL_TIMEOUT_MS);
        next = 0;
    }
    if (active != next) glove_recording_set_remote(next);
#endif
}

bool glove_link_get_stop_ack(uint64_t session, glove_link_stop_ack_t *ack)
{
#if CONFIG_GLOVE_HAND_LEFT
    portENTER_CRITICAL(&s_stop_lock);
    bool received = s_stop_ack_received && s_expected_stop_session == session;
    if (received) *ack = s_stop_ack;
    portEXIT_CRITICAL(&s_stop_lock);
    return received;
#else
    (void)session;
    (void)ack;
    return false;
#endif
}

esp_err_t glove_link_request_replay(uint64_t session, uint32_t base_sequence,
                                    uint32_t missing_mask)
{
#if CONFIG_GLOVE_HAND_LEFT
    if (!s_ready) return ESP_ERR_INVALID_STATE;
    if (session == 0 || missing_mask == 0) return ESP_ERR_INVALID_ARG;

    glove_link_stop_ack_t ack;
    if (!glove_link_get_stop_ack(session, &ack) || !ack.has_frames) return ESP_ERR_INVALID_STATE;
    const uint32_t range = ack.last_sequence - ack.first_sequence;
    if (base_sequence - ack.first_sequence > range ||
        base_sequence + (31u - (uint32_t)__builtin_clz(missing_mask)) - ack.first_sequence > range) {
        return ESP_ERR_INVALID_ARG;
    }

    const glove_link_control_t request = {
        .magic = GL_CONTROL_MAGIC,
        .version = GL_CONTROL_VERSION,
        .type = GL_CONTROL_REPLAY,
        .hand = (uint8_t)GLOVE_HAND_ID_LEFT,
        .recording = session,
        .heartbeat = base_sequence,
        .reserved2 = missing_mask,
    };
    return esp_now_send(s_broadcast, (const uint8_t *)&request, sizeof(request));
#else
    (void)session;
    (void)base_sequence;
    (void)missing_mask;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t glove_link_send_frame(const imu_frame_t *frame)
{
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (frame == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

#if CONFIG_GLOVE_HAND_LEFT
    /* 左手是网关，不向右手回传采集数据。 */
    (void)frame;
    return ESP_OK;
#else
    uint64_t session;
    if (!glove_recording_get(&session)) {
        return ESP_OK; /* 非录制期间不发送，避免空耗和旧数据混流 */
    }

    glove_link_packet_t packet = {0};
    packet.magic = GL_LINK_MAGIC;
    packet.version = GL_LINK_VERSION;
    packet.hand = (uint8_t)GLOVE_HAND_ID;
    packet.session = session;
    packet.sequence = frame->sequence;
    packet.timestamp_ms = frame->timestamp_ms;
    packet.source_us = frame->source_us;
    packet.aligned_us = frame->aligned_us;
    packet.scheduled_us = frame->scheduled_us;
    packet.clock_offset_us = frame->clock_offset_us;
    packet.scan_us = frame->scan_us;
    packet.sync_rtt_us = frame->sync_rtt_us;
    packet.sync_age_ms = frame->sync_age_ms;
    packet.sync_valid = frame->sync_valid;
    packet.valid_mask = channel_mask(frame, false);
    packet.mag_mask = channel_mask(frame, true);
    fill_values(frame, packet.values);

    esp_err_t err = esp_now_send(s_broadcast, (const uint8_t *)&packet,
                                 sizeof(packet));
    /* Re-send previous sample once. ESP-NOW broadcasts have no link-layer ACK;
       delayed redundancy lets the gateway deduplicate and recover a lost slot. */
    if (s_previous_packet.session == session) {
        (void)esp_now_send(s_broadcast, (const uint8_t *)&s_previous_packet, sizeof(s_previous_packet));
    } else {
        s_first_sequence = frame->sequence;
    }
    const uint32_t offset = frame->sequence - s_first_sequence;
    if (offset < GLOVE_RECORD_BUFFER_FRAMES) s_replay_frames[offset] = packet;
    s_previous_packet = packet;
    if (err == ESP_OK) {
        ++s_tx_frames;
        if ((s_tx_frames % 500) == 0) {
            ESP_LOGI(TAG, "已发送 %" PRIu32 " 帧，发送错误 %" PRIu32,
                     s_tx_frames, s_tx_errors);
        }
    } else {
        ++s_tx_errors;
        if ((s_tx_errors % 50) == 1) {
            ESP_LOGW(TAG, "ESP-NOW 发送失败: %s（累计 %" PRIu32 " 次）",
                     esp_err_to_name(err), s_tx_errors);
        }
    }
    return err;
#endif
}

esp_err_t glove_link_send_recording(bool active, uint64_t recording_id)
{
#if CONFIG_GLOVE_HAND_LEFT
    if (!s_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    if (recording_id == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    if (!active) {
        portENTER_CRITICAL(&s_stop_lock);
        if (s_expected_stop_session != recording_id) {
            s_expected_stop_session = recording_id;
            s_stop_ack_received = false;
        }
        portEXIT_CRITICAL(&s_stop_lock);
    }

    glove_link_control_t control = {
        .magic = GL_CONTROL_MAGIC,
        .version = GL_CONTROL_VERSION,
        .type = active ? GL_CONTROL_START : GL_CONTROL_STOP,
        .hand = (uint8_t)GLOVE_HAND_ID,
        .recording = recording_id,
        .heartbeat = ++s_control_sequence,
    };
    esp_err_t err = esp_now_send(s_broadcast, (const uint8_t *)&control,
                                 sizeof(control));
    if (err != ESP_OK) {
        if ((s_control_sequence % 50) == 1) {
            ESP_LOGW(TAG, "录制控制包发送失败: %s（累计序号 %" PRIu32 "）",
                     esp_err_to_name(err), s_control_sequence);
        }
        return err;
    }

    if (active != s_last_control_active ||
        recording_id != s_last_control_id) {
        if (active) {
            ESP_LOGI(TAG, "已通知右手开始录制：session=%016" PRIx64,
                     recording_id);
        } else {
            ESP_LOGI(TAG, "已通知右手停止录制");
        }
        s_last_control_active = active;
        s_last_control_id = recording_id;
    }
    return ESP_OK;
#else
    (void)active;
    (void)recording_id;
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

bool glove_link_check_remote_imus(uint16_t *detected_mask,
                                  uint16_t *live_mask,
                                  uint32_t timeout_ms)
{
#if CONFIG_GLOVE_HAND_LEFT
    if (!s_ready || detected_mask == NULL || live_mask == NULL || timeout_ms == 0) {
        return false;
    }

    glove_link_control_t request = {
        .magic = GL_CONTROL_MAGIC,
        .version = GL_CONTROL_VERSION,
        .type = GL_CONTROL_IMU_CHECK,
        .hand = (uint8_t)GLOVE_HAND_ID,
    };
    portENTER_CRITICAL(&s_health_lock);
    request.heartbeat = ++s_health_request_id;
    if (request.heartbeat == 0) request.heartbeat = ++s_health_request_id;
    s_health_expected_id = request.heartbeat;
    s_health_reply_ready = false;
    portEXIT_CRITICAL(&s_health_lock);

    const int64_t started_us = esp_timer_get_time();
    int64_t last_send_us = -100000;
    bool received = false;
    while ((uint64_t)(esp_timer_get_time() - started_us) <
           (uint64_t)timeout_ms * 1000) {
        int64_t now_us = esp_timer_get_time();
        if (now_us - last_send_us >= 150000) {
            esp_now_send(s_broadcast, (const uint8_t *)&request, sizeof(request));
            last_send_us = now_us;
        }

        portENTER_CRITICAL(&s_health_lock);
        received = s_health_reply_ready;
        if (received) {
            *detected_mask = s_remote_detected_mask;
            *live_mask = s_remote_live_mask;
            s_health_expected_id = 0;
        }
        portEXIT_CRITICAL(&s_health_lock);
        if (received) return true;
        vTaskDelay(pdMS_TO_TICKS(10));
    }

    portENTER_CRITICAL(&s_health_lock);
    s_health_expected_id = 0;
    portEXIT_CRITICAL(&s_health_lock);
    return false;
#else
    (void)detected_mask;
    (void)live_mask;
    (void)timeout_ms;
    return false;
#endif
}

void glove_link_register_rx_cb(glove_link_rx_cb_t cb)
{
    s_rx_cb = cb;
}

bool glove_link_is_ready(void)
{
    return s_ready;
}
