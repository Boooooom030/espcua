#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "driver/gpio.h"

#ifdef __cplusplus
extern "C" {
#endif

// Default ATX GPIO Pin Assignments (GPIO 24/25 are reserved for USB-Serial-JTAG, 26/27 for USB OTG)
#define ATX_DEFAULT_PWR_PIN      GPIO_NUM_20
#define ATX_DEFAULT_RST_PIN      GPIO_NUM_21
#define ATX_DEFAULT_PWR_LED_PIN  GPIO_NUM_22
#define ATX_DEFAULT_HDD_LED_PIN  GPIO_NUM_23

// Pulse Durations (milliseconds)
#define ATX_PULSE_SHORT_MS       500
#define ATX_PULSE_FORCE_MS       5000
#define ATX_PULSE_RESET_MS       500
#define ATX_PULSE_MAX_MS         10000

typedef enum {
    ATX_STATE_OFF,
    ATX_STATE_ON,
    ATX_STATE_SLEEP,
    ATX_STATE_UNKNOWN,
    ATX_STATE_DISCONNECTED
} atx_power_state_t;

typedef struct {
    atx_power_state_t power_state;
    const char *power_state_str;
    bool connected;
    bool pwr_led;
    bool hdd_led;
    uint32_t uptime_seconds;
} atx_status_t;

/**
 * @brief Initialize ATX motherboard control GPIOs with safe pull-down defaults.
 *
 * @param pwr_pin GPIO for Power Switch optocoupler (e.g. GPIO 20)
 * @param rst_pin GPIO for Reset Switch optocoupler (e.g. GPIO 21)
 * @param pwr_led_pin GPIO for Power LED sense input (e.g. GPIO 22)
 * @param hdd_led_pin GPIO for HDD LED sense input (e.g. GPIO 23)
 * @return ESP_OK on success
 */
esp_err_t atx_control_init(gpio_num_t pwr_pin, gpio_num_t rst_pin, gpio_num_t pwr_led_pin, gpio_num_t hdd_led_pin);

/**
 * @brief Send momentary 500ms power button pulse (ACPI graceful shutdown or power on).
 *
 * @return ESP_OK on success
 */
esp_err_t atx_power_click(void);

/**
 * @brief Send 5000ms forced power button hold (hard power off).
 *
 * @return ESP_OK on success
 */
esp_err_t atx_power_hold(void);

/**
 * @brief Power ON target motherboard (only pulses if currently OFF or SLEEP).
 *
 * @return ESP_OK on success
 */
esp_err_t atx_power_on(void);

/**
 * @brief Power OFF target motherboard (only pulses if currently ON).
 *
 * @return ESP_OK on success
 */
esp_err_t atx_power_off(void);

/**
 * @brief Power cycle target motherboard (5s hold -> 3s wait -> 500ms pulse).
 *
 * @return ESP_OK on success
 */
esp_err_t atx_power_cycle(void);

/**
 * @brief Send momentary reset button pulse.
 *
 * @param duration_ms Pulse duration in milliseconds (default 500ms)
 * @return ESP_OK on success
 */
esp_err_t atx_reset_pulse(uint32_t duration_ms);

/**
 * @brief Read current motherboard ATX status, LED sense, and power state machine.
 *
 * @param status Pointer to atx_status_t structure
 * @return ESP_OK on success
 */
esp_err_t atx_get_status(atx_status_t *status);

/**
 * @brief Update external host-alive hint (e.g. HDMI TMDS/sync lock) so unattached ATX pins report disconnected.
 *
 * @param host_alive true when target host is observably active via non-ATX signals
 */
void atx_set_host_alive_hint(bool host_alive);

#ifdef __cplusplus
}
#endif
