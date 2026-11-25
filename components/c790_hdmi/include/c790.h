#pragma once

#include <stdint.h>
#include <stdbool.h>
#include "esp_err.h"
#include "driver/gpio.h"
#include "driver/i2c.h"

#ifdef __cplusplus
extern "C" {
#endif

#define C790_DEFAULT_I2C_ADDR   0x0F
#define C790_ALT_I2C_ADDR       0x1F

#define C790_DEFAULT_SDA_PIN    GPIO_NUM_7
#define C790_DEFAULT_SCL_PIN    GPIO_NUM_8

typedef struct {
    bool ddc5v_present;     // HDMI +5V cable power detected
    bool tmds_clock_locked; // TMDS clock locked
    bool video_sync_locked; // Video frame sync locked
    bool is_hdmi;           // true = HDMI, false = DVI
} c790_cable_status_t;

typedef struct {
    uint16_t width;
    uint16_t height;
    bool interlaced;
    float frame_rate;
} c790_resolution_t;

typedef struct {
    uint8_t sys_status;
    uint8_t hpd_ctl;
    uint8_t edid_mode;
    uint8_t vi_status1;
    uint8_t clk_status;
    uint8_t phy_err;
    uint8_t phy_ctl0;
    uint8_t phy_en;
    uint8_t phy_rst;
    uint8_t ana_ctl;
    uint8_t init_end;
    uint16_t confctl;
    uint16_t pllctl1;
    uint16_t csi_status;
    uint32_t csi_err;
    uint16_t int_status;
    uint16_t hact;
    uint16_t vact;
    uint8_t hdcp_mode;
    uint8_t bcaps;
    uint8_t bstatus1;
    bool bksv_nonzero;
    bool aksv_nonzero;
    uint16_t htotal;
    uint16_t vtotal;
    uint16_t fv_cnt;
    bool edid_readback_ok;
} c790_diag_t;

/**
 * @brief Initialize the C790 (TC358743) HDMI-to-CSI bridge via I2C.
 *
 * @param i2c_num I2C port number (e.g. I2C_NUM_0)
 * @param sda_pin GPIO pin for SDA (default GPIO 7)
 * @param scl_pin GPIO pin for SCL (default GPIO 8)
 * @param i2c_addr 7-bit I2C slave address (default 0x0F)
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_init(i2c_port_t i2c_num, gpio_num_t sda_pin, gpio_num_t scl_pin, uint8_t i2c_addr);

/**
 * @brief Return true once TC358743 initialization has completed successfully.
 */
bool c790_is_initialized(void);

/**
 * @brief Check chip identification register (expected 0x00XX).
 *
 * @param chip_id Pointer to store read 16-bit chip ID
 * @return ESP_OK if TC358743 is detected, ESP_ERR_NOT_FOUND otherwise
 */
esp_err_t c790_read_chip_id(uint16_t *chip_id);

/**
 * @brief Read current HDMI cable and TMDS signal status.
 *
 * @param status Pointer to c790_cable_status_t structure
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_get_cable_status(c790_cable_status_t *status);

/**
 * @brief Read detected incoming HDMI active video resolution.
 *
 * @param width Pointer to store detected width in pixels
 * @param height Pointer to store detected height in lines
 * @param interlaced Pointer to store interlaced flag
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_get_detected_resolution(uint16_t *width, uint16_t *height, bool *interlaced);

/**
 * @brief Assert or deassert Hot Plug Detect (HPD).
 *
 * @param high true = assert HPD (3.3V), false = deassert HPD (0V)
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_set_hpd(bool high);

/**
 * @brief Perform a soft reset of the TC358743 subsystems.
 *
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_soft_reset(void);

/**
 * @brief Program custom EDID into TC358743 internal RAM buffer (0x8C00).
 *
 * @param edid_bytes Pointer to 128-byte or 256-byte EDID data
 * @param length Length of EDID buffer
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_program_edid(const uint8_t *edid_bytes, size_t length);

/**
 * @brief Reapply 2-lane CSI-2 TX, UYVY422 full-range output, and analog/video enables after HDMI lock.
 *
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_reapply_csi_stream(void);

/**
 * @brief Cycle HDMI Hot Plug Detect (HPD) low for 600ms then high to trigger source EDID re-read.
 *
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_hotplug_reset(void);

/**
 * @brief Switch active 256-byte EDID profile ("720p", "1080p30", "1080p50", "1024x768") and pulse HPD.
 *
 * @param profile Profile name string
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_set_edid_profile(const char *profile);

/**
 * @brief Get currently active EDID profile name.
 *
 * @return Static profile string ("720p", "1080p30", "1080p50", or "1024x768")
 */
const char *c790_get_edid_profile(void);

/**
 * @brief Read low-level TC358743 diagnostic registers and EDID readback status.
 *
 * @param diag Pointer to c790_diag_t structure
 * @return ESP_OK on success, or an error code
 */
esp_err_t c790_get_diagnostics(c790_diag_t *diag);

#ifdef __cplusplus
}
#endif
