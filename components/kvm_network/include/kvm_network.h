#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @brief Initialize network interface (WiFi / Ethernet) and start HTTP REST & MJPEG server.
 *
 * @return ESP_OK on success, or an error code
 */
esp_err_t kvm_network_init(void);

/**
 * @brief Start the HTTP server on the specified port.
 *
 * @param port TCP port (typically 80)
 * @return ESP_OK on success
 */
esp_err_t kvm_server_start(uint16_t port);

/**
 * @brief Stop the HTTP server.
 *
 * @return ESP_OK on success
 */
esp_err_t kvm_server_stop(void);

#ifdef __cplusplus
}
#endif
