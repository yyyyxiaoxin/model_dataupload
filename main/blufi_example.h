#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_log.h"

/* Interface to the ESP-IDF BluFi example's security implementation. */
#define BLUFI_ERROR(...) ESP_LOGE("glove_blufi", __VA_ARGS__)
#define BLUFI_INFO(...) ESP_LOGI("glove_blufi", __VA_ARGS__)

int blufi_security_init(void);
void blufi_security_deinit(void);
void blufi_dh_negotiate_data_handler(uint8_t *data, int len, uint8_t **output_data,
                                    int *output_len, bool *need_free);
int blufi_aes_encrypt(uint8_t iv8, uint8_t *crypt_data, int crypt_len);
int blufi_aes_decrypt(uint8_t iv8, uint8_t *crypt_data, int crypt_len);
uint16_t blufi_crc_checksum(uint8_t iv8, uint8_t *data, int len);
