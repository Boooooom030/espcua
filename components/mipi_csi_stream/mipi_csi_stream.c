#include "mipi_csi_stream.h"
#include <string.h>
#include "esp_log.h"
#include "esp_heap_caps.h"
#include "esp_timer.h"
#include "esp_attr.h"
#include "esp_cache.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_cam_ctlr.h"
#include "esp_cam_ctlr_csi.h"
#include "driver/jpeg_encode.h"
#include "driver/isp_core.h"
#include "soc/isp_struct.h"
#include "soc/mipi_csi_bridge_struct.h"
#include "soc/mipi_csi_host_struct.h"
#include "soc/dw_gdma_struct.h"
#include "esp_ldo_regulator.h"
#include "c790.h"

static const char *TAG = "MIPI_CSI";

#ifndef NUM_JPEG_BUFFERS
#define NUM_JPEG_BUFFERS 3
#endif

#define RAW_DMA_RING_COUNT 3
#define MAX_READER_SLOTS 8

typedef struct {
    TaskHandle_t task;
    int buffer_idx;
} reader_slot_t;

typedef struct {
    uint8_t *raw_dma_buffer;
    uint8_t *raw_dma_ring[RAW_DMA_RING_COUNT];
    uint8_t *drop_dma_buffer;
    size_t raw_buffer_size;
    size_t aligned_raw_size;
    size_t raw_dma_capacity;

    portMUX_TYPE fb_spinlock;
    volatile int write_fb_idx;
    volatile int ready_fb_idx;
    volatile int held_fb_idx;
    volatile uint32_t get_new_irqs;
    volatile uint32_t dma_done_irqs;

    uint8_t *jpeg_buffers[NUM_JPEG_BUFFERS];
    size_t jpeg_lengths[NUM_JPEG_BUFFERS];
    uint32_t jpeg_timestamps[NUM_JPEG_BUFFERS];
    uint16_t jpeg_widths[NUM_JPEG_BUFFERS];
    uint16_t jpeg_heights[NUM_JPEG_BUFFERS];
    uint8_t jpeg_qualities[NUM_JPEG_BUFFERS];
    uint32_t jpeg_ref_counts[NUM_JPEG_BUFFERS];
    int ready_jpeg_idx;

    // Dedicated one-shot snapshot buffer for /api/v1/capture?quality=Q
    uint8_t *snapshot_jpeg_buf;
    size_t snapshot_jpeg_len;
    uint16_t snapshot_width;
    uint16_t snapshot_height;
    uint32_t snapshot_timestamp;
    uint8_t snapshot_req_quality;
    bool snapshot_in_progress;
    esp_err_t snapshot_err;
    SemaphoreHandle_t snapshot_mutex;
    SemaphoreHandle_t snapshot_done_sem;

    uint16_t current_width;
    uint16_t current_height;

    esp_cam_ctlr_handle_t cam_handle;
    isp_proc_handle_t isp_handle;
    jpeg_encoder_handle_t jpeg_handle;
    esp_ldo_channel_handle_t ldo_mipi_phy;

    SemaphoreHandle_t lock;           // Protects JPEG buffers, ready index, ref counts, and stats
    SemaphoreHandle_t cam_mutex;      // Serializes CSI controller capture and reconfiguration
    SemaphoreHandle_t frame_done_sem; // Signals DMA frame capture completion from ISR
    TaskHandle_t task_handle;
    bool running;

    mipi_stream_stats_t stats;
} mipi_pipeline_t;

static mipi_pipeline_t s_pipe = {
    .fb_spinlock = portMUX_INITIALIZER_UNLOCKED,
    .write_fb_idx = -1,
    .ready_fb_idx = -1,
    .held_fb_idx = -1,
};
static reader_slot_t s_reader_slots[MAX_READER_SLOTS] = {0};
static volatile uint8_t s_jpeg_quality = DEFAULT_JPEG_QUALITY;

// Fallback minimal valid JPEG (16x16 black frame) for initial state before first HDMI frame
static const uint8_t s_fallback_jpeg[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 'J', 'F', 'I', 'F', 0x00, 0x01, 0x01, 0x01, 0x00, 0x48,
    0x00, 0x48, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43, 0x00, 0x10, 0x0B, 0x0C, 0x0E, 0x0C, 0x0A, 0x10,
    0x0E, 0x0D, 0x0E, 0x12, 0x11, 0x10, 0x13, 0x18, 0x28, 0x1A, 0x18, 0x16, 0x16, 0x18, 0x31, 0x23,
    0x25, 0x1D, 0x28, 0x3A, 0x33, 0x3D, 0x3C, 0x39, 0x33, 0x38, 0x37, 0x40, 0x48, 0x5C, 0x4E, 0x40,
    0x44, 0x57, 0x45, 0x37, 0x38, 0x50, 0x6D, 0x51, 0x57, 0x5F, 0x62, 0x67, 0x68, 0x67, 0x3E, 0x4D,
    0x71, 0x79, 0x70, 0x64, 0x78, 0x5C, 0x65, 0x67, 0x63, 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x10,
    0x00, 0x10, 0x01, 0x01, 0x11, 0x00, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00, 0x01, 0x05, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04,
    0x05, 0x06, 0x07, 0x08, 0x09, 0x0A, 0x0B, 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3F,
    0x00, 0xF9, 0xFE, 0x8A, 0x28, 0xAF, 0xFF, 0xD9
};

static esp_err_t configure_p4_csi_bridge_and_isp(uint16_t width, uint16_t height)
{
    if (s_pipe.isp_handle) {
        esp_isp_del_processor(s_pipe.isp_handle);
        s_pipe.isp_handle = NULL;
    }

    esp_isp_processor_cfg_t isp_cfg = {
        .clk_src = ISP_CLK_SRC_DEFAULT,
        .clk_hz = 80 * 1000000,
        .input_data_source = ISP_INPUT_DATA_SOURCE_CSI,
        .input_data_color_type = ISP_COLOR_YUV422,
        .output_data_color_type = ISP_COLOR_YUV422,
        .yuv_range = ISP_COLOR_RANGE_FULL,
        .yuv_std = ISP_YUV_CONV_STD_BT601,
        .has_line_start_packet = false,
        .has_line_end_packet = false,
        .h_res = width,
        .v_res = height,
        .bayer_order = COLOR_RAW_ELEMENT_ORDER_BGGR,
        .intr_priority = 0,
        .flags = {
            .bypass_isp = true,
            .byte_swap_en = false,
        },
    };
    esp_err_t isp_ret = esp_isp_new_processor(&isp_cfg, &s_pipe.isp_handle);
    if (isp_ret != ESP_OK) {
        ESP_LOGW(TAG, "esp_isp_new_processor returned: %s", esp_err_to_name(isp_ret));
    }

    ISP.cntl.isp_en = 0;

    MIPI_CSI_BRIDGE.frame_cfg.hadr_num = width;
    MIPI_CSI_BRIDGE.frame_cfg.vadr_num = height;
    MIPI_CSI_BRIDGE.frame_cfg.has_hsync_e = 0u;
    MIPI_CSI_BRIDGE.frame_cfg.vadr_num_check = 0u;
    MIPI_CSI_BRIDGE.data_type_cfg.data_type_min = 0x1Eu;
    MIPI_CSI_BRIDGE.data_type_cfg.data_type_max = 0x1Eu;
    MIPI_CSI_BRIDGE.int_clr.val = 0x3Fu;
#if !CONFIG_ESP32P4_SELECTS_REV_LESS_V3
    MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_en = 1;
    MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_bypass = 1;
    MIPI_CSI_BRIDGE.host_cm_ctrl.csi_host_cm_8bit_swap = 1;
#endif

    return isp_ret;
}

static IRAM_ATTR bool csi_on_get_new_trans(esp_cam_ctlr_handle_t handle,
                                           esp_cam_ctlr_trans_t *trans,
                                           void *user_data)
{
    (void)handle;
    mipi_pipeline_t *pipe = (mipi_pipeline_t *)user_data;
    if (!pipe || !trans) {
        return false;
    }
    (void)__sync_add_and_fetch(&pipe->get_new_irqs, 1);

    portENTER_CRITICAL_ISR(&pipe->fb_spinlock);
    int pick = -1;
    for (int k = 0; k < RAW_DMA_RING_COUNT; k++) {
        if (k != pipe->write_fb_idx && k != pipe->ready_fb_idx && k != pipe->held_fb_idx) {
            pick = k;
            break;
        }
    }
    pipe->write_fb_idx = pick;
    portEXIT_CRITICAL_ISR(&pipe->fb_spinlock);

    trans->buffer = (pick >= 0) ? pipe->raw_dma_ring[pick] : pipe->drop_dma_buffer;
    trans->buflen = pipe->aligned_raw_size;
    return false;
}

static IRAM_ATTR bool csi_on_trans_finished(esp_cam_ctlr_handle_t handle,
                                            esp_cam_ctlr_trans_t *trans,
                                            void *user_data)
{
    (void)handle;
    BaseType_t high_task_woken = pdFALSE;
    mipi_pipeline_t *pipe = (mipi_pipeline_t *)user_data;
    if (pipe) {
        (void)__sync_add_and_fetch(&pipe->dma_done_irqs, 1);
        if (trans && trans->buffer) {
            int idx = -1;
            for (int k = 0; k < RAW_DMA_RING_COUNT; k++) {
                if (trans->buffer == pipe->raw_dma_ring[k]) {
                    idx = k;
                    break;
                }
            }
            if (idx >= 0) {
                portENTER_CRITICAL_ISR(&pipe->fb_spinlock);
                pipe->ready_fb_idx = idx;
                portEXIT_CRITICAL_ISR(&pipe->fb_spinlock);
                if (pipe->frame_done_sem) {
                    xSemaphoreGiveFromISR(pipe->frame_done_sem, &high_task_woken);
                }
            }
        }
    }
    return high_task_woken == pdTRUE;
}

static void log_csi_link_diagnostics(uint32_t timeouts)
{
    c790_diag_t diag = {0};
    c790_get_diagnostics(&diag);

    uint32_t rx = MIPI_CSI_HOST.phy_rx.val;
    uint32_t stop = MIPI_CSI_HOST.phy_stopstate.val;
    uint32_t phy_fatal = MIPI_CSI_HOST.int_st_phy_fatal.val;
    uint32_t pkt_fatal = MIPI_CSI_HOST.int_st_pkt_fatal.val;
    uint32_t brg_raw = MIPI_CSI_BRIDGE.int_raw.val;
    uint32_t brg_en = MIPI_CSI_BRIDGE.csi_en.val;

    ESP_LOGW(TAG,
             "CSI receive timed out %lu times (SYS=0x%02X VI1=0x%02X CLK=0x%02X PHYERR=0x%02X CSI=0x%04X CSI_ERR=0x%08lX %ux%u)",
             (unsigned long)timeouts,
             diag.sys_status, diag.vi_status1, diag.clk_status, diag.phy_err,
             diag.csi_status, (unsigned long)diag.csi_err,
             diag.hact, diag.vact);
    ESP_LOGW(TAG,
             "  P4 CSI link: get_new=%lu done=%lu phy_rx=0x%08lX(clk_hs=%u) stop=0x%08lX(d0=%u,d1=%u,clk=%u) phy_fatal=0x%lX pkt_fatal=0x%lX brg_raw=0x%lX brg_en=0x%lX",
             (unsigned long)s_pipe.get_new_irqs,
             (unsigned long)s_pipe.dma_done_irqs,
             (unsigned long)rx, (unsigned)((rx >> 17) & 1U),
             (unsigned long)stop,
             (unsigned)(stop & 1U), (unsigned)((stop >> 1) & 1U), (unsigned)((stop >> 16) & 1U),
             (unsigned long)phy_fatal, (unsigned long)pkt_fatal,
             (unsigned long)brg_raw, (unsigned long)brg_en);

    for (unsigned ch = 0; ch < 4; ++ch) {
        if (DW_GDMA.ch[ch].sar0.val == MIPI_CSI_BRG_MEM_BASE) {
            ESP_LOGW(TAG, "  CSI DMA ch%u dst=0x%08lX block_ts=0x%08lX ctl0=0x%08lX",
                     ch,
                     (unsigned long)DW_GDMA.ch[ch].dar0.val,
                     (unsigned long)DW_GDMA.ch[ch].block_ts0.val,
                     (unsigned long)DW_GDMA.ch[ch].ctl0.val);
        }
    }
}

static void stream_worker_task(void *pvParameters)
{
    (void)pvParameters;
    ESP_LOGI(TAG, "MIPI-CSI capture & hardware JPEG stream worker task started on core %d", xPortGetCoreID());

    static const int64_t nudge_delays_us[3] = { 5000000LL, 15000000LL, 35000000LL };
    TickType_t last_fps_time = xTaskGetTickCount();
    TickType_t last_cable_poll = 0;
    uint32_t frames_in_interval = 0;
    bool had_lock = false;
    bool had_ddc5v = false;
    int64_t quiet_since_us = -1;
    int nudges = 0;
    uint32_t consecutive_rx_timeouts = 0;

    while (s_pipe.running) {
        TickType_t now_poll = xTaskGetTickCount();
        bool should_poll_c790 = (!had_lock || consecutive_rx_timeouts >= 2 ||
                                 (now_poll - last_cable_poll) >= pdMS_TO_TICKS(500));

        if (should_poll_c790) {
            last_cable_poll = now_poll;
            // Query TC358743 cable & sync status
            c790_cable_status_t cable_stat = {0};
            esp_err_t cable_err = c790_get_cable_status(&cable_stat);
            if (cable_err == ESP_ERR_TIMEOUT) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }

            if (cable_err != ESP_OK || !cable_stat.tmds_clock_locked || !cable_stat.video_sync_locked) {
                had_lock = false;
                consecutive_rx_timeouts = 0;
                if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                    s_pipe.stats.current_fps = 0.0f;
                    xSemaphoreGive(s_pipe.lock);
                }
                frames_in_interval = 0;

                if (cable_stat.ddc5v_present != had_ddc5v) {
                    had_ddc5v = cable_stat.ddc5v_present;
                    quiet_since_us = cable_stat.ddc5v_present ? esp_timer_get_time() : -1;
                    nudges = 0;
                }
                if (cable_stat.ddc5v_present && quiet_since_us >= 0 && nudges < 3) {
                    if ((esp_timer_get_time() - quiet_since_us) >= nudge_delays_us[nudges]) {
                        nudges++;
                        ESP_LOGW(TAG, "HDMI %s; pulsing HDMI HPD (%d/3)...",
                                 cable_stat.tmds_clock_locked ? "TMDS locked without video sync" : "DDC5V present without TMDS lock",
                                 nudges);
                        c790_hotplug_reset();
                    }
                }
                // HDMI source not sending video; hold at 10Hz idle check
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }

            quiet_since_us = -1;
            nudges = 0;
            had_ddc5v = true;

            uint16_t det_w = 0, det_h = 0;
            bool interlaced = false;
            if (c790_get_detected_resolution(&det_w, &det_h, &interlaced) == ESP_OK) {
                bool valid_res = !interlaced &&
                                 (det_w & 1U) == 0 &&
                                 det_w >= 320 && det_w <= MAX_VIDEO_WIDTH &&
                                 det_h >= 200 && det_h <= MAX_VIDEO_HEIGHT;
                bool need_restart = !had_lock || (valid_res && (det_w != s_pipe.current_width || det_h != s_pipe.current_height));
                if (need_restart) {
                    if (!valid_res) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                        continue;
                    }
                    vTaskDelay(pdMS_TO_TICKS(50));
                    uint16_t det_w2 = 0, det_h2 = 0;
                    bool interlaced2 = false;
                    if (c790_get_detected_resolution(&det_w2, &det_h2, &interlaced2) != ESP_OK ||
                        det_w2 != det_w || det_h2 != det_h || interlaced2 != interlaced) {
                        vTaskDelay(pdMS_TO_TICKS(50));
                        continue;
                    }
                    c790_reapply_csi_stream();
                    mipi_csi_stream_force_restart(det_w, det_h);
                    had_lock = true;
                    last_cable_poll = xTaskGetTickCount();
                    consecutive_rx_timeouts = 0;
                    ESP_LOGI(TAG, "HDMI locked at %ux%u, CSI receiver restarted", det_w, det_h);
                    vTaskDelay(pdMS_TO_TICKS(20));
                }
            } else if (!had_lock) {
                vTaskDelay(pdMS_TO_TICKS(50));
                continue;
            }
        }

        // Wait for ISR-driven DMA completion on the ping-pong ring
        int64_t t_start = esp_timer_get_time();
        if (xSemaphoreTake(s_pipe.frame_done_sem, pdMS_TO_TICKS(250)) == pdTRUE) {
            int hidx = -1;
            portENTER_CRITICAL(&s_pipe.fb_spinlock);
            hidx = s_pipe.ready_fb_idx;
            if (hidx >= 0 && hidx < RAW_DMA_RING_COUNT) {
                s_pipe.held_fb_idx = hidx;
                s_pipe.ready_fb_idx = -1;
            } else {
                hidx = -1;
            }
            portEXIT_CRITICAL(&s_pipe.fb_spinlock);

            if (hidx >= 0) {
                consecutive_rx_timeouts = 0;

                if (xSemaphoreTake(s_pipe.cam_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
                    uint8_t *raw_src = s_pipe.raw_dma_ring[hidx];
                    uint16_t enc_width = s_pipe.current_width;
                    uint16_t enc_height = s_pipe.current_height;
                    size_t enc_raw_size = s_pipe.raw_buffer_size;
                    size_t aligned_len = s_pipe.aligned_raw_size;

                    esp_cache_msync(raw_src, aligned_len, ESP_CACHE_MSYNC_FLAG_DIR_M2C);

                    // Select an idle JPEG buffer that is not the ready frame and has 0 readers
                    int write_idx = -1;
                    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                        s_pipe.stats.frames_captured++;
                        for (int i = 0; i < NUM_JPEG_BUFFERS; i++) {
                            int candidate = (s_pipe.ready_jpeg_idx + 1 + i) % NUM_JPEG_BUFFERS;
                            if (candidate != s_pipe.ready_jpeg_idx && s_pipe.jpeg_ref_counts[candidate] == 0) {
                                write_idx = candidate;
                                break;
                            }
                        }
                        if (write_idx < 0) {
                            s_pipe.stats.frames_dropped++;
                        }
                        xSemaphoreGive(s_pipe.lock);
                    }

                    if (write_idx >= 0) {
                        uint32_t out_jpeg_size = 0;
                        uint8_t enc_quality = s_jpeg_quality;
                        jpeg_encode_cfg_t enc_cfg = {
                            .width = enc_width,
                            .height = enc_height,
                            .src_type = JPEG_ENCODE_IN_FORMAT_YUV422,
                            .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
                            .image_quality = enc_quality,
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
                            .pixel_reverse = true,
#endif
                        };

                        int64_t t_enc_start = esp_timer_get_time();
                        esp_err_t enc_err = ESP_FAIL;
                        if (s_pipe.jpeg_handle) {
                            enc_err = jpeg_encoder_process(s_pipe.jpeg_handle, &enc_cfg,
                                                           raw_src, enc_raw_size,
                                                           s_pipe.jpeg_buffers[write_idx], MAX_JPEG_BUFFER_SIZE,
                                                           &out_jpeg_size);
                        }
                        int64_t t_enc_end = esp_timer_get_time();

                        if (enc_err == ESP_OK && out_jpeg_size > 0) {
                            if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                                s_pipe.jpeg_lengths[write_idx] = out_jpeg_size;
                                s_pipe.jpeg_timestamps[write_idx] = (uint32_t)(esp_timer_get_time() / 1000);
                                s_pipe.jpeg_widths[write_idx] = enc_width;
                                s_pipe.jpeg_heights[write_idx] = enc_height;
                                s_pipe.jpeg_qualities[write_idx] = enc_quality;
                                s_pipe.ready_jpeg_idx = write_idx;
                                s_pipe.stats.frames_encoded++;
                                s_pipe.stats.last_frame_size = out_jpeg_size;
                                s_pipe.stats.avg_encode_time_ms = (uint32_t)((t_enc_end - t_enc_start) / 1000);
                                xSemaphoreGive(s_pipe.lock);
                            }
                            frames_in_interval++;
                        } else if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                            s_pipe.stats.frames_dropped++;
                            xSemaphoreGive(s_pipe.lock);
                        }
                    }

                    // Fulfill any pending one-shot /api/v1/capture?quality=Q request on the same synced raw frame
                    uint8_t snap_q = 0;
                    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(10)) == pdTRUE) {
                        snap_q = s_pipe.snapshot_req_quality;
                        if (snap_q != 0) {
                            s_pipe.snapshot_req_quality = 0;
                            s_pipe.snapshot_in_progress = true;
                        }
                        xSemaphoreGive(s_pipe.lock);
                    }
                    if (snap_q != 0) {
                        uint32_t snap_jpeg_size = 0;
                        esp_err_t snap_err = ESP_FAIL;
                        if (s_pipe.jpeg_handle && s_pipe.snapshot_jpeg_buf) {
                            jpeg_encode_cfg_t snap_cfg = {
                                .width = enc_width,
                                .height = enc_height,
                                .src_type = JPEG_ENCODE_IN_FORMAT_YUV422,
                                .sub_sample = JPEG_DOWN_SAMPLING_YUV422,
                                .image_quality = snap_q,
#if CONFIG_ESP32P4_SELECTS_REV_LESS_V3
                                .pixel_reverse = true,
#endif
                            };
                            snap_err = jpeg_encoder_process(s_pipe.jpeg_handle, &snap_cfg,
                                                            raw_src, enc_raw_size,
                                                            s_pipe.snapshot_jpeg_buf, MAX_JPEG_BUFFER_SIZE,
                                                            &snap_jpeg_size);
                            if (snap_err != ESP_OK || snap_jpeg_size == 0) {
                                ESP_LOGW(TAG, "On-demand snapshot JPEG encode failed (q=%u): %s",
                                         (unsigned)snap_q, esp_err_to_name(snap_err));
                                if (snap_err == ESP_OK) {
                                    snap_err = ESP_FAIL;
                                }
                            }
                        } else {
                            snap_err = ESP_ERR_INVALID_STATE;
                        }

                        if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                            s_pipe.snapshot_jpeg_len = (snap_err == ESP_OK) ? snap_jpeg_size : 0;
                            s_pipe.snapshot_width = enc_width;
                            s_pipe.snapshot_height = enc_height;
                            s_pipe.snapshot_timestamp = (uint32_t)(esp_timer_get_time() / 1000);
                            s_pipe.snapshot_err = snap_err;
                            s_pipe.snapshot_in_progress = false;
                            xSemaphoreGive(s_pipe.lock);
                        } else {
                            s_pipe.snapshot_jpeg_len = 0;
                            s_pipe.snapshot_err = ESP_ERR_TIMEOUT;
                            s_pipe.snapshot_in_progress = false;
                        }
                        if (s_pipe.snapshot_done_sem) {
                            xSemaphoreGive(s_pipe.snapshot_done_sem);
                        }
                    }

                    xSemaphoreGive(s_pipe.cam_mutex);
                } else if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                    s_pipe.stats.frames_captured++;
                    s_pipe.stats.frames_dropped++;
                    xSemaphoreGive(s_pipe.lock);
                }

                portENTER_CRITICAL(&s_pipe.fb_spinlock);
                s_pipe.held_fb_idx = -1;
                portEXIT_CRITICAL(&s_pipe.fb_spinlock);
            }
        } else {
            consecutive_rx_timeouts++;
            if (consecutive_rx_timeouts >= 8) {
                log_csi_link_diagnostics(consecutive_rx_timeouts);
                consecutive_rx_timeouts = 0;
                c790_reapply_csi_stream();
                mipi_csi_stream_force_restart(s_pipe.current_width, s_pipe.current_height);
            }
        }

        // Calculate rolling FPS every 1000 ms
        TickType_t now = xTaskGetTickCount();
        if ((now - last_fps_time) >= pdMS_TO_TICKS(1000)) {
            float elapsed_sec = (float)(now - last_fps_time) / (float)configTICK_RATE_HZ;
            float fps = (float)frames_in_interval / elapsed_sec;
            if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(20)) == pdTRUE) {
                s_pipe.stats.current_fps = fps;
                xSemaphoreGive(s_pipe.lock);
            }
            frames_in_interval = 0;
            last_fps_time = now;
        }

        // Target ~30 fps cap; always yield at least 1 RTOS tick so Core 1 tasks are never starved
        int64_t t_elapsed = esp_timer_get_time() - t_start;
        int delay_ms = 33 - (int)(t_elapsed / 1000);
        if (delay_ms > 0) {
            vTaskDelay(pdMS_TO_TICKS(delay_ms));
        } else {
            vTaskDelay(1);
        }
    }

    vTaskDelete(NULL);
}

static void mipi_cleanup_partial_init(void)
{
    if (s_pipe.snapshot_jpeg_buf) {
        heap_caps_free(s_pipe.snapshot_jpeg_buf);
        s_pipe.snapshot_jpeg_buf = NULL;
    }
    for (int i = 0; i < NUM_JPEG_BUFFERS; i++) {
        if (s_pipe.jpeg_buffers[i]) {
            heap_caps_free(s_pipe.jpeg_buffers[i]);
            s_pipe.jpeg_buffers[i] = NULL;
        }
    }
    if (s_pipe.drop_dma_buffer) {
        heap_caps_free(s_pipe.drop_dma_buffer);
        s_pipe.drop_dma_buffer = NULL;
    }
    for (int i = 0; i < RAW_DMA_RING_COUNT; i++) {
        if (s_pipe.raw_dma_ring[i]) {
            heap_caps_free(s_pipe.raw_dma_ring[i]);
            s_pipe.raw_dma_ring[i] = NULL;
        }
    }
    s_pipe.raw_dma_buffer = NULL;
    if (s_pipe.snapshot_done_sem) {
        vSemaphoreDelete(s_pipe.snapshot_done_sem);
        s_pipe.snapshot_done_sem = NULL;
    }
    if (s_pipe.snapshot_mutex) {
        vSemaphoreDelete(s_pipe.snapshot_mutex);
        s_pipe.snapshot_mutex = NULL;
    }
    if (s_pipe.frame_done_sem) {
        vSemaphoreDelete(s_pipe.frame_done_sem);
        s_pipe.frame_done_sem = NULL;
    }
    if (s_pipe.cam_mutex) {
        vSemaphoreDelete(s_pipe.cam_mutex);
        s_pipe.cam_mutex = NULL;
    }
    if (s_pipe.lock) {
        vSemaphoreDelete(s_pipe.lock);
        s_pipe.lock = NULL;
    }
}

esp_err_t mipi_csi_stream_init(uint16_t initial_width, uint16_t initial_height)
{
    if (s_pipe.running) {
        return ESP_OK;
    }
    ESP_LOGI(TAG, "Initializing MIPI-CSI pipeline (%dx%d YUV422)...", initial_width, initial_height);

    s_pipe.lock = xSemaphoreCreateMutex();
    s_pipe.cam_mutex = xSemaphoreCreateMutex();
    s_pipe.frame_done_sem = xSemaphoreCreateBinary();
    s_pipe.snapshot_mutex = xSemaphoreCreateMutex();
    s_pipe.snapshot_done_sem = xSemaphoreCreateBinary();
    if (!s_pipe.lock || !s_pipe.cam_mutex || !s_pipe.frame_done_sem ||
        !s_pipe.snapshot_mutex || !s_pipe.snapshot_done_sem) {
        mipi_cleanup_partial_init();
        return ESP_ERR_NO_MEM;
    }

    uint16_t init_w = initial_width ? initial_width : DEFAULT_VIDEO_WIDTH;
    uint16_t init_h = initial_height ? initial_height : DEFAULT_VIDEO_HEIGHT;
    if (init_w > MAX_VIDEO_WIDTH) init_w = MAX_VIDEO_WIDTH;
    if (init_h > MAX_VIDEO_HEIGHT) init_h = MAX_VIDEO_HEIGHT;
    init_w &= (uint16_t)~1U;
    if (init_w == 0) init_w = DEFAULT_VIDEO_WIDTH;

    s_pipe.current_width = init_w;
    s_pipe.current_height = init_h;
    s_pipe.raw_buffer_size = (size_t)s_pipe.current_width * s_pipe.current_height * 2; // 2 bytes per YUV422 pixel
    s_pipe.aligned_raw_size = (s_pipe.raw_buffer_size + 63U) & ~63U;

    // Preallocate DMA ring + drop buffer sized for MAX resolution (1080p: 4,147,200 bytes)
    s_pipe.raw_dma_capacity = MAX_RAW_BUFFER_SIZE;
    if (s_pipe.aligned_raw_size > s_pipe.raw_dma_capacity) {
        s_pipe.raw_dma_capacity = s_pipe.aligned_raw_size;
    }
    s_pipe.raw_dma_capacity = (s_pipe.raw_dma_capacity + 63U) & ~63U;

    for (int i = 0; i < RAW_DMA_RING_COUNT; i++) {
        s_pipe.raw_dma_ring[i] = heap_caps_aligned_alloc(64, s_pipe.raw_dma_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!s_pipe.raw_dma_ring[i]) {
            ESP_LOGE(TAG, "Failed to allocate DMA ring buffer %d (%zu bytes) in PSRAM", i, s_pipe.raw_dma_capacity);
            mipi_cleanup_partial_init();
            return ESP_ERR_NO_MEM;
        }
    }
    s_pipe.raw_dma_buffer = s_pipe.raw_dma_ring[0];
    s_pipe.drop_dma_buffer = heap_caps_aligned_alloc(64, s_pipe.raw_dma_capacity, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!s_pipe.drop_dma_buffer) {
        ESP_LOGE(TAG, "Failed to allocate DMA drop buffer (%zu bytes) in PSRAM", s_pipe.raw_dma_capacity);
        mipi_cleanup_partial_init();
        return ESP_ERR_NO_MEM;
    }
    s_pipe.write_fb_idx = -1;
    s_pipe.ready_fb_idx = -1;
    s_pipe.held_fb_idx = -1;
    s_pipe.get_new_irqs = 0;
    s_pipe.dma_done_irqs = 0;

    for (int i = 0; i < NUM_JPEG_BUFFERS; i++) {
        s_pipe.jpeg_buffers[i] = heap_caps_aligned_alloc(64, MAX_JPEG_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        if (!s_pipe.jpeg_buffers[i]) {
            ESP_LOGE(TAG, "Failed to allocate JPEG output buffer %d in PSRAM", i);
            mipi_cleanup_partial_init();
            return ESP_ERR_NO_MEM;
        }
        s_pipe.jpeg_lengths[i] = 0;
        s_pipe.jpeg_timestamps[i] = 0;
        s_pipe.jpeg_widths[i] = 0;
        s_pipe.jpeg_heights[i] = 0;
        s_pipe.jpeg_qualities[i] = 0;
        s_pipe.jpeg_ref_counts[i] = 0;
    }

    s_pipe.snapshot_jpeg_buf = heap_caps_aligned_alloc(64, MAX_JPEG_BUFFER_SIZE, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    if (!s_pipe.snapshot_jpeg_buf) {
        ESP_LOGE(TAG, "Failed to allocate snapshot JPEG buffer in PSRAM");
        mipi_cleanup_partial_init();
        return ESP_ERR_NO_MEM;
    }
    s_pipe.snapshot_jpeg_len = 0;
    s_pipe.snapshot_width = 0;
    s_pipe.snapshot_height = 0;
    s_pipe.snapshot_timestamp = 0;
    s_pipe.snapshot_req_quality = 0;
    s_pipe.snapshot_in_progress = false;
    s_pipe.snapshot_err = ESP_OK;

    for (int i = 0; i < MAX_READER_SLOTS; i++) {
        s_reader_slots[i].task = NULL;
        s_reader_slots[i].buffer_idx = -1;
    }

    // Seed buffer 0 with fallback test JPEG
    memcpy(s_pipe.jpeg_buffers[0], s_fallback_jpeg, sizeof(s_fallback_jpeg));
    s_pipe.jpeg_lengths[0] = sizeof(s_fallback_jpeg);
    s_pipe.jpeg_widths[0] = s_pipe.current_width;
    s_pipe.jpeg_heights[0] = s_pipe.current_height;
    s_pipe.jpeg_qualities[0] = 0;
    s_pipe.ready_jpeg_idx = 0;

    // 1. Hardware JPEG Encoder Engine
    jpeg_encode_engine_cfg_t eng_cfg = {
        .intr_priority = 0,
        .timeout_ms = 100
    };
    esp_err_t ret = jpeg_new_encoder_engine(&eng_cfg, &s_pipe.jpeg_handle);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "Hardware JPEG encoder engine allocation returned: %s", esp_err_to_name(ret));
    } else {
        ESP_LOGI(TAG, "ESP32-P4 Hardware JPEG encoder initialized");
    }

    // 2. Power MIPI D-PHY LDO (Channel 3 @ 2500mV) and Setup MIPI-CSI Controller
    if (!s_pipe.ldo_mipi_phy) {
        esp_ldo_channel_config_t ldo_cfg = {
            .chan_id = 3,
            .voltage_mv = 2500,
        };
        esp_err_t ldo_ret = esp_ldo_acquire_channel(&ldo_cfg, &s_pipe.ldo_mipi_phy);
        if (ldo_ret != ESP_OK) {
            ESP_LOGW(TAG, "MIPI PHY LDO acquire returned: %s", esp_err_to_name(ldo_ret));
        }
    }

    esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .clk_src = MIPI_CSI_PHY_CLK_SRC_DEFAULT,
        .h_res = s_pipe.current_width,
        .v_res = s_pipe.current_height,
        .data_lane_num = 2,
        .lane_bit_rate_mbps = 972, // 972 Mbps per lane matching C790 PLL configuration
        .input_data_color_type = CAM_CTLR_COLOR_YUV422_UYVY,
        .output_data_color_type = CAM_CTLR_COLOR_YUV422_UYVY,
        .byte_swap_en = false,
        .queue_items = RAW_DMA_RING_COUNT,
        .bk_buffer_dis = true,
    };

    ret = esp_cam_new_csi_ctlr(&csi_cfg, &s_pipe.cam_handle);
    if (ret == ESP_OK) {
        esp_cam_ctlr_evt_cbs_t cbs = {
            .on_get_new_trans = csi_on_get_new_trans,
            .on_trans_finished = csi_on_trans_finished,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_cam_ctlr_register_event_callbacks(s_pipe.cam_handle, &cbs, &s_pipe));
        esp_cam_ctlr_enable(s_pipe.cam_handle);
        configure_p4_csi_bridge_and_isp(s_pipe.current_width, s_pipe.current_height);
        esp_cam_ctlr_start(s_pipe.cam_handle);
        ESP_LOGI(TAG, "ESP32-P4 MIPI-CSI controller started successfully");
    } else {
        ESP_LOGW(TAG, "esp_cam_new_csi_ctlr returned: %s", esp_err_to_name(ret));
    }

    s_pipe.stats.active_width = s_pipe.current_width;
    s_pipe.stats.active_height = s_pipe.current_height;
    s_pipe.running = true;

    if (xTaskCreatePinnedToCore(stream_worker_task, "csi_stream", 8192, NULL, 5, &s_pipe.task_handle, 1) != pdPASS) {
        s_pipe.running = false;
        if (s_pipe.cam_handle) {
            esp_cam_ctlr_stop(s_pipe.cam_handle);
            esp_cam_ctlr_disable(s_pipe.cam_handle);
            esp_cam_ctlr_del(s_pipe.cam_handle);
            s_pipe.cam_handle = NULL;
        }
        if (s_pipe.isp_handle) {
            esp_isp_del_processor(s_pipe.isp_handle);
            s_pipe.isp_handle = NULL;
        }
        if (s_pipe.jpeg_handle) {
            jpeg_del_encoder_engine(s_pipe.jpeg_handle);
            s_pipe.jpeg_handle = NULL;
        }
        mipi_cleanup_partial_init();
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

static esp_err_t acquire_latest_frame_locked(const uint8_t **jpeg_data,
                                             size_t *jpeg_size,
                                             uint16_t *width,
                                             uint16_t *height,
                                             uint32_t *timestamp_ms,
                                             uint8_t *actual_quality)
{
    int idx = s_pipe.ready_jpeg_idx;
    if (idx < 0 || idx >= NUM_JPEG_BUFFERS || s_pipe.jpeg_lengths[idx] == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    // Record caller task slot for automatic parameterless release (releasing any stale held buffer first)
    TaskHandle_t cur_task = xTaskGetCurrentTaskHandle();
    int slot = -1;
    for (int i = 0; i < MAX_READER_SLOTS; i++) {
        if (s_reader_slots[i].task == cur_task) {
            int old_idx = s_reader_slots[i].buffer_idx;
            if (old_idx >= 0 && old_idx < NUM_JPEG_BUFFERS && s_pipe.jpeg_ref_counts[old_idx] > 0) {
                s_pipe.jpeg_ref_counts[old_idx]--;
            }
            slot = i;
            break;
        }
    }
    if (slot < 0) {
        for (int i = 0; i < MAX_READER_SLOTS; i++) {
            if (s_reader_slots[i].task == NULL) {
                slot = i;
                break;
            }
        }
    }
    if (slot < 0) {
        return ESP_ERR_NO_MEM;
    }

    s_reader_slots[slot].task = cur_task;
    s_reader_slots[slot].buffer_idx = idx;
    s_pipe.jpeg_ref_counts[idx]++;

    *jpeg_data = s_pipe.jpeg_buffers[idx];
    *jpeg_size = s_pipe.jpeg_lengths[idx];

    if (width) *width = s_pipe.jpeg_widths[idx] ? s_pipe.jpeg_widths[idx] : s_pipe.current_width;
    if (height) *height = s_pipe.jpeg_heights[idx] ? s_pipe.jpeg_heights[idx] : s_pipe.current_height;
    if (timestamp_ms) *timestamp_ms = s_pipe.jpeg_timestamps[idx];
    if (actual_quality) *actual_quality = s_pipe.jpeg_qualities[idx] ? s_pipe.jpeg_qualities[idx] : s_jpeg_quality;
    return ESP_OK;
}

static esp_err_t get_latest_frame_internal(const uint8_t **jpeg_data,
                                           size_t *jpeg_size,
                                           uint16_t *width,
                                           uint16_t *height,
                                           uint32_t *timestamp_ms,
                                           uint8_t *actual_quality)
{
    if (!jpeg_data || !jpeg_size) return ESP_ERR_INVALID_ARG;
    if (!s_pipe.lock) return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    esp_err_t ret = acquire_latest_frame_locked(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
    xSemaphoreGive(s_pipe.lock);
    return ret;
}

esp_err_t mipi_csi_stream_get_latest_frame(const uint8_t **jpeg_data,
                                           size_t *jpeg_size,
                                           uint16_t *width,
                                           uint16_t *height,
                                           uint32_t *timestamp_ms)
{
    return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, NULL);
}

esp_err_t mipi_csi_stream_capture_snapshot(uint8_t req_quality,
                                           const uint8_t **jpeg_data,
                                           size_t *jpeg_size,
                                           uint16_t *width,
                                           uint16_t *height,
                                           uint32_t *timestamp_ms,
                                           uint8_t *actual_quality)
{
    if (!jpeg_data || !jpeg_size) return ESP_ERR_INVALID_ARG;
    if (req_quality != 0 && (req_quality < MIN_JPEG_QUALITY || req_quality > MAX_JPEG_QUALITY)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_pipe.lock) return ESP_ERR_INVALID_STATE;

    // Fast path 1: caller did not ask for a custom quality -> return latest stream frame zero-copy
    if (req_quality == 0) {
        return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
    }

    // Fast path 2: latest real HDMI frame is already encoded at req_quality -> zero-copy
    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        int idx = s_pipe.ready_jpeg_idx;
        bool already_matches = (idx >= 0 && idx < NUM_JPEG_BUFFERS &&
                                s_pipe.jpeg_lengths[idx] > 0 &&
                                s_pipe.jpeg_timestamps[idx] != 0 &&
                                s_pipe.jpeg_qualities[idx] == req_quality);
        if (already_matches) {
            esp_err_t ret = acquire_latest_frame_locked(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
            xSemaphoreGive(s_pipe.lock);
            return ret;
        }
        xSemaphoreGive(s_pipe.lock);
    }

    // If pipeline or snapshot resources aren't active, gracefully fall back to latest cached frame
    if (!s_pipe.running || !s_pipe.snapshot_jpeg_buf || !s_pipe.snapshot_mutex || !s_pipe.snapshot_done_sem) {
        return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
    }

    if (xSemaphoreTake(s_pipe.snapshot_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
    }

    // Drain any stale completion token before arming the one-shot request
    while (xSemaphoreTake(s_pipe.snapshot_done_sem, 0) == pdTRUE) {
    }

    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        xSemaphoreGive(s_pipe.snapshot_mutex);
        return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
    }
    s_pipe.snapshot_jpeg_len = 0;
    s_pipe.snapshot_err = ESP_ERR_TIMEOUT;
    s_pipe.snapshot_req_quality = req_quality;
    xSemaphoreGive(s_pipe.lock);

    bool got_done = (xSemaphoreTake(s_pipe.snapshot_done_sem, pdMS_TO_TICKS(250)) == pdTRUE);
    if (!got_done) {
        bool wait_worker = false;
        if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            if (s_pipe.snapshot_req_quality != 0) {
                // Worker never picked up the request (e.g. HDMI idle/unplugged) -> cancel cleanly
                s_pipe.snapshot_req_quality = 0;
            } else if (s_pipe.snapshot_in_progress) {
                // Worker already claimed raw frame and is actively encoding snapshot_jpeg_buf
                wait_worker = true;
            }
            xSemaphoreGive(s_pipe.lock);
        }
        if (wait_worker) {
            got_done = (xSemaphoreTake(s_pipe.snapshot_done_sem, pdMS_TO_TICKS(200)) == pdTRUE);
        } else if (xSemaphoreTake(s_pipe.snapshot_done_sem, 0) == pdTRUE) {
            got_done = true;
        }
    }

    if (got_done && xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        esp_err_t snap_err = s_pipe.snapshot_err;
        size_t snap_len = s_pipe.snapshot_jpeg_len;
        uint16_t snap_w = s_pipe.snapshot_width;
        uint16_t snap_h = s_pipe.snapshot_height;
        uint32_t snap_ts = s_pipe.snapshot_timestamp;
        xSemaphoreGive(s_pipe.lock);

        if (snap_err == ESP_OK && snap_len > 0) {
            // Keep snapshot_mutex held until mipi_csi_stream_release_snapshot()
            *jpeg_data = s_pipe.snapshot_jpeg_buf;
            *jpeg_size = snap_len;
            if (width) *width = snap_w ? snap_w : s_pipe.current_width;
            if (height) *height = snap_h ? snap_h : s_pipe.current_height;
            if (timestamp_ms) *timestamp_ms = snap_ts;
            if (actual_quality) *actual_quality = req_quality;
            return ESP_OK;
        }
    }

    // No live frame arrived in time or hardware encode failed: unlock snapshot buffer and fall back
    xSemaphoreGive(s_pipe.snapshot_mutex);
    return get_latest_frame_internal(jpeg_data, jpeg_size, width, height, timestamp_ms, actual_quality);
}

esp_err_t mipi_csi_stream_release_snapshot(const uint8_t *jpeg_data)
{
    if (jpeg_data && jpeg_data == s_pipe.snapshot_jpeg_buf) {
        if (s_pipe.snapshot_mutex) {
            xSemaphoreGive(s_pipe.snapshot_mutex);
        }
        return ESP_OK;
    }
    if (mipi_csi_stream_release_frame() != ESP_OK && jpeg_data != NULL) {
        vTaskDelay(1);
        return mipi_csi_stream_release_buffer(jpeg_data);
    }
    return ESP_OK;
}

esp_err_t mipi_csi_stream_release_frame(void)
{
    if (!s_pipe.lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    TaskHandle_t cur_task = xTaskGetCurrentTaskHandle();
    for (int i = 0; i < MAX_READER_SLOTS; i++) {
        if (s_reader_slots[i].task == cur_task) {
            int idx = s_reader_slots[i].buffer_idx;
            if (idx >= 0 && idx < NUM_JPEG_BUFFERS && s_pipe.jpeg_ref_counts[idx] > 0) {
                s_pipe.jpeg_ref_counts[idx]--;
            }
            s_reader_slots[i].task = NULL;
            s_reader_slots[i].buffer_idx = -1;
            break;
        }
    }

    xSemaphoreGive(s_pipe.lock);
    return ESP_OK;
}

esp_err_t mipi_csi_stream_release_buffer(const uint8_t *jpeg_data)
{
    if (!jpeg_data) {
        return mipi_csi_stream_release_frame();
    }
    if (!s_pipe.lock) return ESP_ERR_INVALID_STATE;

    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(1000)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    int buf_idx = -1;
    for (int i = 0; i < NUM_JPEG_BUFFERS; i++) {
        if (s_pipe.jpeg_buffers[i] == jpeg_data) {
            buf_idx = i;
            break;
        }
    }

    TaskHandle_t cur_task = xTaskGetCurrentTaskHandle();
    bool cleared_slot = false;
    for (int i = 0; i < MAX_READER_SLOTS; i++) {
        if (s_reader_slots[i].task == cur_task &&
            (buf_idx < 0 || s_reader_slots[i].buffer_idx == buf_idx)) {
            int idx = s_reader_slots[i].buffer_idx;
            if (idx >= 0 && idx < NUM_JPEG_BUFFERS && s_pipe.jpeg_ref_counts[idx] > 0) {
                s_pipe.jpeg_ref_counts[idx]--;
            }
            s_reader_slots[i].task = NULL;
            s_reader_slots[i].buffer_idx = -1;
            cleared_slot = true;
            break;
        }
    }
    if (!cleared_slot && buf_idx >= 0 && s_pipe.jpeg_ref_counts[buf_idx] > 0) {
        s_pipe.jpeg_ref_counts[buf_idx]--;
    }

    xSemaphoreGive(s_pipe.lock);
    return ESP_OK;
}

esp_err_t mipi_csi_stream_get_stats(mipi_stream_stats_t *stats)
{
    if (!stats) return ESP_ERR_INVALID_ARG;
    if (!s_pipe.lock) return ESP_ERR_INVALID_STATE;
    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    *stats = s_pipe.stats;
    stats->active_width = s_pipe.current_width;
    stats->active_height = s_pipe.current_height;
    xSemaphoreGive(s_pipe.lock);
    return ESP_OK;
}

esp_err_t mipi_csi_stream_force_restart(uint16_t width, uint16_t height)
{
    if (width == 0 || height == 0 || (width & 1U) != 0 ||
        width > MAX_VIDEO_WIDTH || height > MAX_VIDEO_HEIGHT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_pipe.cam_mutex || !s_pipe.lock) {
        return ESP_ERR_INVALID_STATE;
    }

    // 1. Take cam_mutex to serialize against stream_worker_task CSI capture & encode
    if (xSemaphoreTake(s_pipe.cam_mutex, pdMS_TO_TICKS(1000)) != pdTRUE) {
        ESP_LOGE(TAG, "Timed out waiting for cam_mutex during resolution update");
        return ESP_ERR_TIMEOUT;
    }

    if (width == s_pipe.current_width && height == s_pipe.current_height) {
        ESP_LOGI(TAG, "Restarting CSI receiver at %dx%d", width, height);
    } else {
        ESP_LOGI(TAG, "Updating capture resolution from %dx%d to %dx%d",
                 s_pipe.current_width, s_pipe.current_height, width, height);
    }

    // 2. Stop, disable, and delete CSI controller + ISP processor BEFORE esp_cam_new_csi_ctlr
    //    so mipi_csi_brg ref_cnt drops to 0 and resets the CSI bridge clock cleanly.
    if (s_pipe.cam_handle) {
        esp_cam_ctlr_stop(s_pipe.cam_handle);
        esp_cam_ctlr_disable(s_pipe.cam_handle);
        esp_cam_ctlr_del(s_pipe.cam_handle);
        s_pipe.cam_handle = NULL;
    }
    if (s_pipe.isp_handle) {
        esp_isp_del_processor(s_pipe.isp_handle);
        s_pipe.isp_handle = NULL;
    }
    while (xSemaphoreTake(s_pipe.frame_done_sem, 0) == pdTRUE) {
    }
    portENTER_CRITICAL(&s_pipe.fb_spinlock);
    s_pipe.write_fb_idx = -1;
    s_pipe.ready_fb_idx = -1;
    s_pipe.held_fb_idx = -1;
    s_pipe.get_new_irqs = 0;
    s_pipe.dma_done_irqs = 0;
    portEXIT_CRITICAL(&s_pipe.fb_spinlock);

    // 3. Check 64-byte cache-aligned buffer capacity (outside s_pipe.lock so HTTP frame releases never stall)
    size_t new_raw_size = (size_t)width * height * 2;
    size_t aligned_cap = (new_raw_size + 63U) & ~63U;
    if (aligned_cap > s_pipe.raw_dma_capacity) {
        ESP_LOGI(TAG, "Reallocating DMA ring buffers from %zu to %zu bytes", s_pipe.raw_dma_capacity, aligned_cap);
        uint8_t *new_ring[RAW_DMA_RING_COUNT] = {0};
        uint8_t *new_drop = heap_caps_aligned_alloc(64, aligned_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
        bool alloc_ok = (new_drop != NULL);
        for (int i = 0; i < RAW_DMA_RING_COUNT && alloc_ok; i++) {
            new_ring[i] = heap_caps_aligned_alloc(64, aligned_cap, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
            if (!new_ring[i]) {
                alloc_ok = false;
            }
        }
        if (!alloc_ok) {
            ESP_LOGE(TAG, "Failed to allocate %zu bytes DMA ring buffers in PSRAM", aligned_cap);
            if (new_drop) heap_caps_free(new_drop);
            for (int i = 0; i < RAW_DMA_RING_COUNT; i++) {
                if (new_ring[i]) heap_caps_free(new_ring[i]);
            }
            xSemaphoreGive(s_pipe.cam_mutex);
            return ESP_ERR_NO_MEM;
        }
        for (int i = 0; i < RAW_DMA_RING_COUNT; i++) {
            if (s_pipe.raw_dma_ring[i]) {
                heap_caps_free(s_pipe.raw_dma_ring[i]);
            }
            s_pipe.raw_dma_ring[i] = new_ring[i];
        }
        if (s_pipe.drop_dma_buffer) {
            heap_caps_free(s_pipe.drop_dma_buffer);
        }
        s_pipe.drop_dma_buffer = new_drop;
        s_pipe.raw_dma_buffer = s_pipe.raw_dma_ring[0];
        s_pipe.raw_dma_capacity = aligned_cap;
    }

    // 4. Briefly take s_pipe.lock for atomic metadata update
    if (xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(500)) == pdTRUE) {
        s_pipe.current_width = width;
        s_pipe.current_height = height;
        s_pipe.raw_buffer_size = new_raw_size;
        s_pipe.aligned_raw_size = aligned_cap;
        s_pipe.stats.active_width = width;
        s_pipe.stats.active_height = height;
        xSemaphoreGive(s_pipe.lock);
    } else {
        s_pipe.current_width = width;
        s_pipe.current_height = height;
        s_pipe.raw_buffer_size = new_raw_size;
        s_pipe.aligned_raw_size = aligned_cap;
    }

    // 5. Reinitialize CSI controller with new resolution
    esp_cam_ctlr_csi_config_t csi_cfg = {
        .ctlr_id = 0,
        .clk_src = MIPI_CSI_PHY_CLK_SRC_DEFAULT,
        .h_res = width,
        .v_res = height,
        .data_lane_num = 2,
        .lane_bit_rate_mbps = 972,
        .input_data_color_type = CAM_CTLR_COLOR_YUV422_UYVY,
        .output_data_color_type = CAM_CTLR_COLOR_YUV422_UYVY,
        .byte_swap_en = false,
        .queue_items = RAW_DMA_RING_COUNT,
        .bk_buffer_dis = true,
    };

    esp_err_t ret = esp_cam_new_csi_ctlr(&csi_cfg, &s_pipe.cam_handle);
    if (ret == ESP_OK) {
        esp_cam_ctlr_evt_cbs_t cbs = {
            .on_get_new_trans = csi_on_get_new_trans,
            .on_trans_finished = csi_on_trans_finished,
        };
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_cam_ctlr_register_event_callbacks(s_pipe.cam_handle, &cbs, &s_pipe));
        esp_cam_ctlr_enable(s_pipe.cam_handle);
        configure_p4_csi_bridge_and_isp(width, height);
        esp_cam_ctlr_start(s_pipe.cam_handle);
        ESP_LOGI(TAG, "CSI controller reinitialized successfully for %dx%d", width, height);
    } else {
        ESP_LOGE(TAG, "esp_cam_new_csi_ctlr failed: %s", esp_err_to_name(ret));
    }

    xSemaphoreGive(s_pipe.cam_mutex);
    return ret;
}

esp_err_t mipi_csi_stream_update_resolution(uint16_t width, uint16_t height)
{
    if (width == 0 || height == 0 || (width & 1U) != 0 ||
        width > MAX_VIDEO_WIDTH || height > MAX_VIDEO_HEIGHT) {
        return ESP_ERR_INVALID_ARG;
    }
    if (s_pipe.lock && xSemaphoreTake(s_pipe.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        bool same = (width == s_pipe.current_width && height == s_pipe.current_height);
        xSemaphoreGive(s_pipe.lock);
        if (same) {
            return ESP_OK;
        }
    }
    return mipi_csi_stream_force_restart(width, height);
}

esp_err_t mipi_csi_stream_set_quality(uint8_t quality)
{
    if (quality < MIN_JPEG_QUALITY || quality > MAX_JPEG_QUALITY) {
        return ESP_ERR_INVALID_ARG;
    }
    s_jpeg_quality = quality;
    ESP_LOGI(TAG, "Hardware JPEG quality set to %u", (unsigned)quality);
    return ESP_OK;
}

uint8_t mipi_csi_stream_get_quality(void)
{
    return s_jpeg_quality;
}
