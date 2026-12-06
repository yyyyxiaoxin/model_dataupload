#pragma once

#include <stdbool.h>
#include "esp_err.h"

esp_err_t glove_wifi_init(void);
bool glove_wifi_has_ip(void);
