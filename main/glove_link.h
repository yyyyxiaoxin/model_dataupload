#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "imu_acquisition.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * ESP-NOW 左右手链路。
 *
 * 右手每采集一帧就通过 ESP-NOW 广播一帧；左手只接收对侧手的帧，
 * 交给注册的回调（云端上传模块）作为第二个数据源。
 *
 * 接收回调运行在 Wi-Fi 任务上下文中，必须快速返回，不能阻塞。
 * src_mac 为发送方 STA MAC（右手的 device id）。
 */
typedef void (*glove_link_rx_cb_t)(const uint8_t src_mac[6], uint64_t session,
                                   const imu_frame_t *frame);

/* 必须在 Wi-Fi 启动（wifi_transport_init）之后调用。 */
esp_err_t glove_link_init(void);

/* 仅右手发送；左手调用会返回 ESP_OK 但不发送。 */
esp_err_t glove_link_send_frame(const imu_frame_t *frame);

typedef struct {
    bool has_frames;
    uint32_t first_sequence;
    uint32_t last_sequence;
} glove_link_stop_ack_t;

/* 左手广播录制开始/停止。两种操作都携带非零 session。 */
esp_err_t glove_link_send_recording(bool active, uint64_t recording_id);

/* 右手采集任务处理录制控制，确保 STOP_ACK 涵盖已经交给发送端的末帧。 */
void glove_link_service_recording(void);

/* 左手读取匹配该 session 的 ACK，允许在等待数据末帧时重复读取。 */
bool glove_link_get_stop_ack(uint64_t session, glove_link_stop_ack_t *ack);

/* 左手在 STOP_ACK 后索取缺帧。bit i 对应 base_sequence + i。 */
esp_err_t glove_link_request_replay(uint64_t session, uint32_t base_sequence,
                                    uint32_t missing_mask);

/* 左手开始前请求右手报告检测到的通道和最近一帧有效通道。 */
bool glove_link_check_remote_imus(uint16_t *detected_mask,
                                  uint16_t *live_mask,
                                  uint32_t timeout_ms);

void glove_link_register_rx_cb(glove_link_rx_cb_t cb);

bool glove_link_is_ready(void);

#ifdef __cplusplus
}
#endif

#ifdef GLOVE_DEMO
#define HEAD_CAPACITY 700
#define HEAD_MAX_BYTES (8 + HEAD_CAPACITY * 28)
size_t head_encode(uint8_t *out, int64_t start, int64_t stop);
#endif
