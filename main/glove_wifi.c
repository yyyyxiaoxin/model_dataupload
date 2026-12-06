#include "glove_wifi.h"

#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "blufi_example.h"
#include "esp_blufi.h"
#include "esp_blufi_api.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_check.h"
#include "esp_event.h"
#include "esp_gap_ble_api.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "glove_identity.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"

#define WIFI_RETRY_US 3000000
#define WIFI_CONNECT_TIMEOUT_US 25000000
#define WIFI_DISCONNECT_TIMEOUT_US 1000000
#define WIFI_SCAN_LIMIT 24

typedef struct {
    uint8_t ssid[32];
    uint8_t password[64];
} wifi_credentials_t;

static const char *const TAG = "glove_wifi";
static const char *const NVS_NAMESPACE = "glove_wifi";
static const char *const NVS_KEY = "sta_v1";
#if CONFIG_GLOVE_HAND_RIGHT
static const char *const BLE_NAME = "BLUFI-Right";
#else
static const char *const BLE_NAME = "BLUFI-Left";
#endif

/* The Wi-Fi event loop, timer task and Bluetooth host share this state. */
static SemaphoreHandle_t s_lock;
static esp_timer_handle_t s_timer;
static int64_t s_timer_deadline;
static wifi_credentials_t s_saved, s_pending, s_trial;
static atomic_bool s_got_ip;
static bool s_ble_connected, s_pending_valid, s_testing;
static bool s_switching, s_joining, s_associated, s_auto_connect;
static uint8_t s_disconnect_reason;

bool glove_wifi_has_ip(void)
{
    return atomic_load(&s_got_ip);
}

static esp_err_t load_credentials(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READONLY, &handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err != ESP_OK) return err;
    size_t size = sizeof(s_saved);
    err = nvs_get_blob(handle, NVS_KEY, &s_saved, &size);
    nvs_close(handle);
    if (err == ESP_ERR_NVS_NOT_FOUND) return ESP_OK;
    if (err == ESP_OK && size == sizeof(s_saved)) return ESP_OK;
    mbedtls_platform_zeroize(&s_saved, sizeof(s_saved));
    return err == ESP_OK ? ESP_ERR_INVALID_SIZE : err;
}

static esp_err_t save_credentials(void)
{
    nvs_handle_t handle;
    esp_err_t err = nvs_open(NVS_NAMESPACE, NVS_READWRITE, &handle);
    if (err != ESP_OK) return err;
    err = nvs_set_blob(handle, NVS_KEY, &s_trial, sizeof(s_trial));
    if (err == ESP_OK) err = nvs_commit(handle);
    nvs_close(handle);
    if (err == ESP_OK) s_saved = s_trial;
    return err;
}

static void report_wifi(esp_blufi_sta_conn_state_t state)
{
    if (!s_ble_connected) return;
    esp_blufi_extra_info_t info = {0};
    wifi_ap_record_t ap;
    if ((state == ESP_BLUFI_STA_CONN_SUCCESS || state == ESP_BLUFI_STA_NO_IP) &&
        esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        info.sta_bssid_set = true;
        memcpy(info.sta_bssid, ap.bssid, sizeof(info.sta_bssid));
        info.sta_ssid = ap.ssid;
        info.sta_ssid_len = strnlen((char *)ap.ssid, sizeof(ap.ssid));
    } else if (state == ESP_BLUFI_STA_CONN_FAIL && s_disconnect_reason) {
        info.sta_conn_end_reason_set = true;
        info.sta_conn_end_reason = s_disconnect_reason;
    }
    esp_blufi_send_wifi_conn_report(WIFI_MODE_STA, state, 0, &info);
}

static void cancel_wifi_timer(void)
{
    esp_timer_stop(s_timer);
    s_timer_deadline = 0;
}

static void schedule_wifi(uint64_t delay_us)
{
    cancel_wifi_timer();
    s_timer_deadline = esp_timer_get_time() + (int64_t)delay_us;
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_timer_start_once(s_timer, delay_us));
}

static void connection_failed(void)
{
    s_switching = false;
    s_joining = false;
    s_associated = false;
    atomic_store(&s_got_ip, false);
    cancel_wifi_timer();
    if (s_testing) {
        report_wifi(ESP_BLUFI_STA_CONN_FAIL);
        s_testing = false;
        mbedtls_platform_zeroize(&s_trial, sizeof(s_trial));
        ESP_LOGW(TAG, "BLUFI_WIFI_FAILED reason=%u", (unsigned)s_disconnect_reason);
        if (s_auto_connect && s_saved.ssid[0]) {
            ESP_LOGI(TAG, "Restoring previously saved Wi-Fi");
        }
    }
    if (s_auto_connect && s_saved.ssid[0]) schedule_wifi(WIFI_RETRY_US);
}

static void connect_wifi(const wifi_credentials_t *credentials)
{
    wifi_config_t config = {0};
    memcpy(config.sta.ssid, credentials->ssid, sizeof(config.sta.ssid));
    memcpy(config.sta.password, credentials->password, sizeof(config.sta.password));
    config.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
    config.sta.pmf_cfg.capable = true;
    config.sta.threshold.authmode = credentials->password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    s_disconnect_reason = 0;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &config);
    mbedtls_platform_zeroize(&config, sizeof(config));
    if (err == ESP_OK) err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Wi-Fi connection request failed: %s", esp_err_to_name(err));
        connection_failed();
        return;
    }
    s_joining = true;
    schedule_wifi(WIFI_CONNECT_TIMEOUT_US);
    if (s_testing) report_wifi(ESP_BLUFI_STA_CONNECTING);
}

static void connect_trial(void)
{
    s_switching = false;
    cancel_wifi_timer();
    connect_wifi(&s_trial);
}

static void wifi_timer(void *arg)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_timer_deadline && esp_timer_get_time() >= s_timer_deadline) {
        s_timer_deadline = 0;
        if (s_switching) {
            connect_trial();
        } else if (s_joining) {
            esp_wifi_disconnect();
            connection_failed();
        } else if (s_auto_connect && s_saved.ssid[0] && !glove_wifi_has_ip()) {
            connect_wifi(&s_saved);
        }
    }
    xSemaphoreGive(s_lock);
}

static void send_scan_results(const wifi_event_sta_scan_done_t *event)
{
    if (!s_ble_connected) {
        esp_wifi_clear_ap_list();
        return;
    }
    uint16_t count = WIFI_SCAN_LIMIT;
    wifi_ap_record_t *records = malloc(sizeof(*records) * count);
    if (event->status || !records || esp_wifi_scan_get_ap_records(&count, records) != ESP_OK) {
        free(records);
        esp_wifi_clear_ap_list();
        esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        return;
    }
    esp_blufi_ap_record_t list[WIFI_SCAN_LIMIT];
    for (unsigned i = 0; i < count; ++i) {
        memcpy(list[i].ssid, records[i].ssid, sizeof(list[i].ssid));
        list[i].rssi = records[i].rssi;
    }
    esp_blufi_send_wifi_list(count, list);
    free(records);
}

static void wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_CONNECTED) {
        if (s_joining) s_associated = true;
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        const wifi_event_sta_disconnected_t *event = data;
        if (s_switching) {
            connect_trial();
        } else if (event->reason != WIFI_REASON_ASSOC_LEAVE &&
                   (s_joining || s_associated || glove_wifi_has_ip())) {
            s_disconnect_reason = event->reason;
            ESP_LOGW(TAG, "WIFI_DISCONNECTED role=%s reason=%u",
                     GLOVE_HAND_NAME, (unsigned)event->reason);
            connection_failed();
        }
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_SCAN_DONE) {
        send_scan_results(data);
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP && s_associated) {
        const ip_event_got_ip_t *event = data;
        atomic_store(&s_got_ip, true);
        s_joining = false;
        cancel_wifi_timer();
        ESP_LOGI(TAG, "WIFI_GOT_IP role=%s ip=" IPSTR,
                 GLOVE_HAND_NAME, IP2STR(&event->ip_info.ip));
        if (s_testing) {
            esp_err_t err = save_credentials();
            if (err == ESP_OK) {
                ESP_LOGI(TAG, "BLUFI_WIFI_SAVED role=%s", GLOVE_HAND_NAME);
            } else {
                ESP_LOGE(TAG, "Wi-Fi credentials could not be saved: %s", esp_err_to_name(err));
            }
            report_wifi(ESP_BLUFI_STA_CONN_SUCCESS);
            s_testing = false;
            mbedtls_platform_zeroize(&s_trial, sizeof(s_trial));
        }
    } else if (base == IP_EVENT && id == IP_EVENT_STA_LOST_IP && !s_associated) {
        atomic_store(&s_got_ip, false);
    }
    xSemaphoreGive(s_lock);
}

static void reset_pending(void)
{
    mbedtls_platform_zeroize(&s_pending, sizeof(s_pending));
    s_pending_valid = true;
}

static void receive_field(uint8_t *field, size_t capacity, const uint8_t *value, int length)
{
    if (length < 0 || (size_t)length > capacity) {
        s_pending_valid = false;
        esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
        return;
    }
    mbedtls_platform_zeroize(field, capacity);
    if (length) memcpy(field, value, length);
}

static void blufi_event(esp_blufi_cb_event_t event, esp_blufi_cb_param_t *param)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    switch (event) {
    case ESP_BLUFI_EVENT_INIT_FINISH:
        if (param->init_finish.state == ESP_BLUFI_INIT_OK) {
            esp_blufi_adv_start_with_name(BLE_NAME);
        } else {
            ESP_LOGE(TAG, "BluFi profile initialization failed");
        }
        break;
    case ESP_BLUFI_EVENT_BLE_CONNECT:
        s_ble_connected = true;
        reset_pending();
        esp_blufi_adv_stop();
        if (blufi_security_init() != ESP_OK) esp_blufi_disconnect();
        ESP_LOGI(TAG, "BLUFI_PHONE_CONNECTED role=%s", GLOVE_HAND_NAME);
        break;
    case ESP_BLUFI_EVENT_BLE_DISCONNECT:
        s_ble_connected = false;
        reset_pending();
        blufi_security_deinit();
        esp_blufi_adv_start();
        break;
    case ESP_BLUFI_EVENT_SET_WIFI_OPMODE:
        reset_pending();
        if (param->wifi_mode.op_mode != WIFI_MODE_STA) {
            s_pending_valid = false;
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
        }
        break;
    case ESP_BLUFI_EVENT_RECV_STA_SSID:
        receive_field(s_pending.ssid, sizeof(s_pending.ssid),
                      param->sta_ssid.ssid, param->sta_ssid.ssid_len);
        break;
    case ESP_BLUFI_EVENT_RECV_STA_PASSWD:
        receive_field(s_pending.password, sizeof(s_pending.password),
                      param->sta_passwd.passwd, param->sta_passwd.passwd_len);
        break;
    case ESP_BLUFI_EVENT_REQ_CONNECT_TO_AP: {
        if (!s_pending_valid || !s_pending.ssid[0]) {
            ESP_LOGW(TAG, "BluFi connection request has no valid station settings");
            esp_blufi_send_error_info(ESP_BLUFI_DATA_FORMAT_ERROR);
        } else {
            bool disconnect_first = s_switching || s_joining || s_associated || glove_wifi_has_ip();
            cancel_wifi_timer();
            atomic_store(&s_got_ip, false);
            s_associated = false;
            s_joining = false;
            s_trial = s_pending;
            s_testing = true;
            s_auto_connect = true;
            ESP_LOGI(TAG, "BLUFI_WIFI_CONNECT role=%s switching=%d", GLOVE_HAND_NAME, disconnect_first);
            if (disconnect_first && esp_wifi_disconnect() == ESP_OK) {
                s_switching = true;
                schedule_wifi(WIFI_DISCONNECT_TIMEOUT_US);
            } else {
                connect_trial();
            }
        }
        reset_pending();
        break;
    }
    case ESP_BLUFI_EVENT_REQ_DISCONNECT_FROM_AP:
        s_auto_connect = false;
        esp_wifi_disconnect();
        connection_failed();
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_LIST:
        if (esp_wifi_scan_start(NULL, false) != ESP_OK) {
            esp_blufi_send_error_info(ESP_BLUFI_WIFI_SCAN_FAIL);
        }
        break;
    case ESP_BLUFI_EVENT_GET_WIFI_STATUS:
        report_wifi(glove_wifi_has_ip() ? ESP_BLUFI_STA_CONN_SUCCESS :
                    s_associated ? ESP_BLUFI_STA_NO_IP :
                    (s_switching || s_joining) ? ESP_BLUFI_STA_CONNECTING : ESP_BLUFI_STA_CONN_FAIL);
        break;
    case ESP_BLUFI_EVENT_RECV_SLAVE_DISCONNECT_BLE:
        esp_blufi_disconnect();
        break;
    case ESP_BLUFI_EVENT_REPORT_ERROR:
        esp_blufi_send_error_info(param->report_error.state);
        break;
    default:
        break;
    }
    xSemaphoreGive(s_lock);
}

static void ble_gap_event(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    esp_blufi_gap_event_handler(event, param);
    if (event == ESP_GAP_BLE_ADV_START_COMPLETE_EVT) {
        if (param->adv_start_cmpl.status == ESP_BT_STATUS_SUCCESS) {
            ESP_LOGI(TAG, "BLUFI_ADVERTISING name=%s version=%04x", BLE_NAME, esp_blufi_get_version());
        } else {
            ESP_LOGE(TAG, "BluFi advertising failed: %u", (unsigned)param->adv_start_cmpl.status);
        }
    }
}

static esp_err_t start_blufi(void)
{
    static esp_blufi_callbacks_t callbacks = {
        .event_cb = blufi_event,
        .negotiate_data_handler = blufi_dh_negotiate_data_handler,
        .encrypt_func = blufi_aes_encrypt,
        .decrypt_func = blufi_aes_decrypt,
        .checksum_func = blufi_crc_checksum,
    };
    esp_bt_controller_config_t controller = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_bluedroid_config_t host = BT_BLUEDROID_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_bt_controller_init(&controller), TAG, "BLE controller init");
    ESP_RETURN_ON_ERROR(esp_bt_controller_enable(ESP_BT_MODE_BLE), TAG, "BLE controller enable");
    ESP_RETURN_ON_ERROR(esp_bluedroid_init_with_cfg(&host), TAG, "Bluedroid init");
    ESP_RETURN_ON_ERROR(esp_bluedroid_enable(), TAG, "Bluedroid enable");
    ESP_RETURN_ON_ERROR(esp_blufi_register_callbacks(&callbacks), TAG, "BluFi callbacks");
    ESP_RETURN_ON_ERROR(esp_ble_gap_register_callback(ble_gap_event), TAG, "BLE GAP callback");
    return esp_blufi_profile_init();
}

esp_err_t glove_wifi_init(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_RETURN_ON_ERROR(nvs_flash_erase(), TAG, "NVS erase");
        err = nvs_flash_init();
    }
    ESP_RETURN_ON_ERROR(err, TAG, "NVS init");
    err = load_credentials();
    if (err != ESP_OK) ESP_LOGW(TAG, "Could not read saved Wi-Fi: %s", esp_err_to_name(err));

    s_lock = xSemaphoreCreateMutex();
    if (!s_lock) return ESP_ERR_NO_MEM;
    const esp_timer_create_args_t timer = {.callback = wifi_timer, .name = "glove_wifi"};
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer, &s_timer), TAG, "Wi-Fi retry timer");
    ESP_RETURN_ON_ERROR(esp_netif_init(), TAG, "Network init");
    ESP_RETURN_ON_ERROR(esp_event_loop_create_default(), TAG, "Default event loop");
    esp_netif_create_default_wifi_sta();

    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_RETURN_ON_ERROR(esp_wifi_init(&init), TAG, "Wi-Fi init");
    ESP_RETURN_ON_ERROR(esp_wifi_set_storage(WIFI_STORAGE_RAM), TAG, "Wi-Fi RAM storage");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL),
                        TAG, "Wi-Fi events");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(IP_EVENT, ESP_EVENT_ANY_ID, wifi_event, NULL),
                        TAG, "Wi-Fi IP events");
    ESP_RETURN_ON_ERROR(esp_wifi_set_mode(WIFI_MODE_STA), TAG, "Wi-Fi station mode");
    ESP_RETURN_ON_ERROR(esp_wifi_start(), TAG, "Wi-Fi start");
    ESP_RETURN_ON_ERROR(esp_wifi_set_ps(WIFI_PS_NONE), TAG, "Wi-Fi power save");

    if (s_saved.ssid[0]) {
        ESP_LOGI(TAG, "WIFI_SAVED_CONFIG role=%s", GLOVE_HAND_NAME);
        xSemaphoreTake(s_lock, portMAX_DELAY);
        s_auto_connect = true;
        connect_wifi(&s_saved);
        xSemaphoreGive(s_lock);
    }
    ESP_RETURN_ON_ERROR(start_blufi(), TAG, "BluFi init");
    return ESP_OK;
}
