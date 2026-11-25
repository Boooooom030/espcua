#pragma once

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize the non-blocking USB-C Serial/JTAG interactive CLI task.
 *
 * Safe when powered from a dumb 5V wall adapter (all TX writes use bounded timeouts).
 *
 * @return ESP_OK on success, or an esp_err_t code on failure.
 */
esp_err_t usb_console_init(void);

#ifdef __cplusplus
}
#endif
