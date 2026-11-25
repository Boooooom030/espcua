#pragma once

#include <stdint.h>
#include <stddef.h>
#include <stdbool.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define DEFAULT_VIDEO_WIDTH   1280
#define DEFAULT_VIDEO_HEIGHT  720
#define MAX_VIDEO_WIDTH       1920
#define MAX_VIDEO_HEIGHT      1080
#define MAX_RAW_BUFFER_SIZE   (MAX_VIDEO_WIDTH * MAX_VIDEO_HEIGHT * 2) // 4,147,200 bytes (~4.14 MB)
#define MAX_JPEG_BUFFER_SIZE  (512 * 1024)
#define NUM_JPEG_BUFFERS      3
#define MIN_JPEG_QUALITY      15
#define MAX_JPEG_QUALITY      95
#define DEFAULT_JPEG_QUALITY  45

typedef struct {
    uint32_t frames_captured;
    uint32_t frames_encoded;
    uint32_t frames_dropped;
    float current_fps;
    uint32_t last_frame_size;
    uint32_t avg_encode_time_ms;
    uint16_t active_width;
    uint16_t active_height;
} mipi_stream_stats_t;

/**
 * @brief Initialize the MIPI-CSI video receiver and hardware JPEG compression engine.
 *
 * Allocates 64-byte aligned PSRAM DMA buffers, initializes the ESP32-P4 CSI controller,
 * and starts the background capture and compression pipeline task.
 *
 * @param initial_width Frame width in pixels (e.g. 1280)
 * @param initial_height Frame height in pixels (e.g. 720)
 * @return ESP_OK on success, or an error code
 */
esp_err_t mipi_csi_stream_init(uint16_t initial_width, uint16_t initial_height);

/**
 * @brief Retrieve a pointer to the most recently encoded JPEG frame snapshot.
 *
 * The returned pointer is protected by internal reference or atomic buffer swap,
 * ensuring thread-safe access from HTTP streaming handlers.
 *
 * @param jpeg_data Pointer to store pointer to JPEG byte data
 * @param jpeg_size Pointer to store size of JPEG payload in bytes
 * @param width Pointer to store frame width
 * @param height Pointer to store frame height
 * @param timestamp_ms Pointer to store capture timestamp in milliseconds
 * @return ESP_OK if a valid frame is ready, ESP_ERR_NOT_FOUND if no frame captured yet
 */
esp_err_t mipi_csi_stream_get_latest_frame(const uint8_t **jpeg_data,
                                           size_t *jpeg_size,
                                           uint16_t *width,
                                           uint16_t *height,
                                           uint32_t *timestamp_ms);

/**
 * @brief Release or unlock access to the latest frame.
 * Decrements reader reference count for the calling task's held frame buffer.
 *
 * @return ESP_OK
 */
esp_err_t mipi_csi_stream_release_frame(void);

/**
 * @brief Explicitly release a specific JPEG buffer by pointer.
 *
 * @param jpeg_data Pointer returned by mipi_csi_stream_get_latest_frame
 * @return ESP_OK
 */
esp_err_t mipi_csi_stream_release_buffer(const uint8_t *jpeg_data);

/**
 * @brief Capture a JPEG snapshot, optionally performing a one-shot hardware re-encode at req_quality.
 *
 * When req_quality is 0 (or matches the latest cached stream frame's quality), returns a
 * zero-copy pointer to the latest stream buffer. When req_quality is in [MIN_JPEG_QUALITY,
 * MAX_JPEG_QUALITY] and differs from the stream quality, encodes a fresh raw CSI frame at
 * req_quality into a dedicated snapshot buffer without altering the ongoing MJPEG stream quality.
 * If no live CSI frame arrives in time, gracefully falls back to the latest cached frame.
 *
 * Every successful call MUST be paired with mipi_csi_stream_release_snapshot(*jpeg_data).
 *
 * @param req_quality Requested JPEG quality (0 = current stream quality, or 15..95)
 * @param jpeg_data Pointer to store pointer to JPEG byte data
 * @param jpeg_size Pointer to store size of JPEG payload in bytes
 * @param width Pointer to store frame width (optional)
 * @param height Pointer to store frame height (optional)
 * @param timestamp_ms Pointer to store capture timestamp in milliseconds (optional)
 * @param actual_quality Pointer to store the effective JPEG quality used (optional)
 * @return ESP_OK on success, or an error code
 */
esp_err_t mipi_csi_stream_capture_snapshot(uint8_t req_quality,
                                           const uint8_t **jpeg_data,
                                           size_t *jpeg_size,
                                           uint16_t *width,
                                           uint16_t *height,
                                           uint32_t *timestamp_ms,
                                           uint8_t *actual_quality);

/**
 * @brief Release a snapshot buffer obtained from mipi_csi_stream_capture_snapshot().
 *
 * @param jpeg_data Pointer returned by mipi_csi_stream_capture_snapshot
 * @return ESP_OK
 */
esp_err_t mipi_csi_stream_release_snapshot(const uint8_t *jpeg_data);

/**
 * @brief Get streaming pipeline performance and health statistics.
 *
 * @param stats Pointer to mipi_stream_stats_t structure
 * @return ESP_OK
 */
esp_err_t mipi_csi_stream_get_stats(mipi_stream_stats_t *stats);

/**
 * @brief Reconfigure the capture resolution dynamically when HDMI mode changes.
 *
 * @param width New width in pixels
 * @param height New height in pixels
 * @return ESP_OK on success, or an error code
 */
esp_err_t mipi_csi_stream_update_resolution(uint16_t width, uint16_t height);

/**
 * @brief Unconditionally tear down and restart the CSI receiver for width x height (even if unchanged).
 *
 * @param width Active width in pixels
 * @param height Active height in pixels
 * @return ESP_OK on success, or an error code
 */
esp_err_t mipi_csi_stream_force_restart(uint16_t width, uint16_t height);

/**
 * @brief Dynamically set hardware JPEG encoder quality (15..95).
 */
esp_err_t mipi_csi_stream_set_quality(uint8_t quality);

/**
 * @brief Get current hardware JPEG encoder quality.
 */
uint8_t mipi_csi_stream_get_quality(void);

#ifdef __cplusplus
}
#endif
