#pragma once
#include <stdbool.h>
#include "esp_err.h"

esp_err_t serial_test_init(void);
bool serial_test_enabled(void);
void serial_test_toggle(void);
bool serial_test_command(const char *line, bool cloud_busy);
