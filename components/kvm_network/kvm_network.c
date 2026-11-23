#include "kvm_network.h"
#include <string.h>
#include <stdlib.h>
#include <stdatomic.h>
#include <errno.h>
#include <sys/socket.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_http_server.h"
#include "esp_wifi.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_system.h"
#include "esp_heap_caps.h"
#include "cJSON.h"

#include "c790.h"
#include "mipi_csi_stream.h"
#include "usb_hid.h"
#include "atx_control.h"
#include "kvm_log.h"

extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[]   asm("_binary_index_html_end");

static const char *TAG = "KVM_NET";
static httpd_handle_t s_server = NULL;

#define PART_BOUNDARY "123456789000000000000987654321"
static const char *STREAM_CONTENT_TYPE = "multipart/x-mixed-replace;boundary=" PART_BOUNDARY;
static const char *STREAM_BOUNDARY = "\r\n--" PART_BOUNDARY "\r\n";
static const char *STREAM_PART = "Content-Type: image/jpeg\r\nContent-Length: %zu\r\n\r\n";

#define MAX_STREAM_WORKERS       2
#define STREAM_WORKER_STACK_SIZE 6144
#define STREAM_WORKER_PRIORITY   5

static QueueHandle_t s_stream_queue = NULL;
static SemaphoreHandle_t s_stream_worker_ready = NULL;
static TaskHandle_t s_stream_workers[MAX_STREAM_WORKERS] = {0};
static atomic_bool s_stream_preempt = false;
static atomic_bool s_stream_stopping = false;
static bool s_stream_workers_started = false;

// Helper: Read entire request body as null-terminated string
static char *read_request_body(httpd_req_t *req)
{
    if (req->content_len <= 0 || req->content_len > 16384) {
        return NULL;
    }

    size_t total_len = req->content_len;
    char *buf = malloc(total_len + 1);
    if (!buf) {
        ESP_LOGE(TAG, "Failed to allocate %zu bytes for request body", total_len + 1);
        return NULL;
    }

    size_t total_received = 0;
    int timeout_retries = 0;
    const int max_timeout_retries = 3;

    while (total_received < total_len) {
        int ret = httpd_req_recv(req, buf + total_received, total_len - total_received);
        if (ret <= 0) {
            if (ret == HTTPD_SOCK_ERR_TIMEOUT && ++timeout_retries <= max_timeout_retries) {
                // Transient socket timeout: yield briefly and retry
                vTaskDelay(pdMS_TO_TICKS(20));
                continue;
            }
            ESP_LOGE(TAG, "httpd_req_recv failed: %d (received %zu / %zu bytes)",
                     ret, total_received, total_len);
            free(buf);
            return NULL;
        }
        total_received += ret;
        timeout_retries = 0;
    }

    buf[total_received] = '\0';
    return buf;
}

// Helper: send JSON response (takes ownership of and deletes root)
static esp_err_t send_json_resp(httpd_req_t *req, cJSON *root, int status_code)
{
    char *json_str = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!json_str) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    if (status_code != 200) {
        httpd_resp_set_status(req, status_code == 400 ? "400 Bad Request" : "500 Internal Server Error");
    }
    esp_err_t res = httpd_resp_send(req, json_str, strlen(json_str));
    free(json_str);
    return res;
}

// -----------------------------------------------------------------------------
// Endpoint: GET / (Embedded Web KVM Console)
// -----------------------------------------------------------------------------
static esp_err_t root_handler(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    return httpd_resp_send(req, (const char *)index_html_start, strlen((const char *)index_html_start));
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/capture
// -----------------------------------------------------------------------------
static esp_err_t capture_handler(httpd_req_t *req)
{
    const uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;
    uint16_t width = 0, height = 0;
    uint32_t ts = 0;

    esp_err_t ret = mipi_csi_stream_get_latest_frame(&jpeg_data, &jpeg_size, &width, &height, &ts);
    if (ret != ESP_OK || !jpeg_data || jpeg_size == 0) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    char hdr_w[16], hdr_h[16], hdr_ts[32];
    snprintf(hdr_w, sizeof(hdr_w), "%u", width);
    snprintf(hdr_h, sizeof(hdr_h), "%u", height);
    snprintf(hdr_ts, sizeof(hdr_ts), "%u", (unsigned int)ts);

    httpd_resp_set_type(req, "image/jpeg");
    httpd_resp_set_hdr(req, "X-Video-Width", hdr_w);
    httpd_resp_set_hdr(req, "X-Video-Height", hdr_h);
    httpd_resp_set_hdr(req, "X-Frame-Timestamp", hdr_ts);
    httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache, no-store, must-revalidate");

    esp_err_t send_ret = httpd_resp_send(req, (const char *)jpeg_data, jpeg_size);
    mipi_csi_stream_release_frame();
    return send_ret;
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/stream & /stream (Non-Blocking Async Multipart MJPEG)
// -----------------------------------------------------------------------------
static bool stream_should_abort(void)
{
    if (atomic_load(&s_stream_stopping)) {
        return true;
    }
    bool expected = true;
    if (atomic_compare_exchange_strong(&s_stream_preempt, &expected, false)) {
        return true;
    }
    return false;
}

static bool stream_client_disconnected(httpd_req_t *req)
{
    int sockfd = httpd_req_to_sockfd(req);
    if (sockfd < 0) {
        return true;
    }
    char dummy = 0;
    int r = recv(sockfd, &dummy, 1, MSG_PEEK | MSG_DONTWAIT);
    if (r == 0) {
        return true;
    }
    if (r < 0 && errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        return true;
    }
    return false;
}

static void handle_async_mjpeg_stream(httpd_req_t *async_req)
{
    int sockfd = httpd_req_to_sockfd(async_req);
    if (sockfd >= 0) {
        struct timeval tv = {
            .tv_sec = 2,
            .tv_usec = 0,
        };
        setsockopt(sockfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
    }

    const uint8_t *jpeg_data = NULL;
    size_t jpeg_size = 0;
    uint32_t frame_ts = 0;
    bool have_held_frame = false;

    // Wait up to ~450 ms (14 * 33 ms) for the first live HDMI frame
    for (int attempt = 0; attempt < 14; attempt++) {
        if (stream_should_abort() || stream_client_disconnected(async_req)) {
            break;
        }

        mipi_stream_stats_t stats = {0};
        mipi_csi_stream_get_stats(&stats);
        if (stats.frames_encoded > 0) {
            esp_err_t ret = mipi_csi_stream_get_latest_frame(&jpeg_data, &jpeg_size, NULL, NULL, &frame_ts);
            uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);
            if (ret == ESP_OK) {
                if (jpeg_data && jpeg_size > 0 && frame_ts > 0 && (uint32_t)(now_ms - frame_ts) <= 3000) {
                    have_held_frame = true;
                    break;
                }
                mipi_csi_stream_release_frame();
            }
        }

        vTaskDelay(pdMS_TO_TICKS(33));
    }

    if (!have_held_frame) {
        if (!stream_client_disconnected(async_req) && !atomic_load(&s_stream_stopping)) {
            httpd_resp_set_status(async_req, "503 Service Unavailable");
            httpd_resp_set_type(async_req, "text/plain");
            httpd_resp_set_hdr(async_req, "Access-Control-Allow-Origin", "*");
            httpd_resp_set_hdr(async_req, "Cache-Control", "no-store");
            httpd_resp_set_hdr(async_req, "Connection", "close");
            httpd_resp_sendstr(async_req, "No HDMI video signal");
        }
        return;
    }

    httpd_resp_set_type(async_req, STREAM_CONTENT_TYPE);
    httpd_resp_set_hdr(async_req, "Access-Control-Allow-Origin", "*");
    httpd_resp_set_hdr(async_req, "Cache-Control", "no-cache, no-store, must-revalidate");
    httpd_resp_set_hdr(async_req, "Connection", "close");

    char part_buf[128];
    bool has_sent_any = false;
    uint32_t last_sent_ts = 0;
    uint32_t last_send_ms = 0;
    uint32_t last_valid_frame_ms = (uint32_t)(esp_timer_get_time() / 1000);
    bool send_ok = true;

    while (1) {
        uint32_t now_ms = (uint32_t)(esp_timer_get_time() / 1000);

        if (!have_held_frame) {
            if (stream_should_abort() || stream_client_disconnected(async_req)) {
                break;
            }

            mipi_stream_stats_t stats = {0};
            mipi_csi_stream_get_stats(&stats);
            if (stats.frames_encoded > 0) {
                esp_err_t ret = mipi_csi_stream_get_latest_frame(&jpeg_data, &jpeg_size, NULL, NULL, &frame_ts);
                now_ms = (uint32_t)(esp_timer_get_time() / 1000);
                if (ret == ESP_OK) {
                    if (jpeg_data && jpeg_size > 0 && frame_ts > 0 && (uint32_t)(now_ms - frame_ts) <= 3000) {
                        have_held_frame = true;
                    } else {
                        mipi_csi_stream_release_frame();
                    }
                }
            }
        }

        if (have_held_frame) {
            bool is_new_frame = (!has_sent_any) || (frame_ts != last_sent_ts);
            if (is_new_frame) {
                last_valid_frame_ms = now_ms;
            }
            bool should_send = is_new_frame || ((uint32_t)(now_ms - last_send_ms) >= 500);

            if (should_send) {
                if (httpd_resp_send_chunk(async_req, STREAM_BOUNDARY, strlen(STREAM_BOUNDARY)) != ESP_OK) {
                    send_ok = false;
                }
                int hlen = snprintf(part_buf, sizeof(part_buf), STREAM_PART, jpeg_size);
                if (send_ok && httpd_resp_send_chunk(async_req, part_buf, hlen) != ESP_OK) {
                    send_ok = false;
                }
                if (send_ok && httpd_resp_send_chunk(async_req, (const char *)jpeg_data, jpeg_size) != ESP_OK) {
                    send_ok = false;
                }
                has_sent_any = true;
                last_sent_ts = frame_ts;
                last_send_ms = (uint32_t)(esp_timer_get_time() / 1000);
            }

            mipi_csi_stream_release_frame();
            have_held_frame = false;

            if (!send_ok) {
                break;
            }
        }

        now_ms = (uint32_t)(esp_timer_get_time() / 1000);
        if ((uint32_t)(now_ms - last_valid_frame_ms) > 3000) {
            break;
        }

        if (stream_should_abort() || stream_client_disconnected(async_req)) {
            break;
        }

        vTaskDelay(pdMS_TO_TICKS(15));
    }

    if (has_sent_any && send_ok && !atomic_load(&s_stream_stopping) && !stream_client_disconnected(async_req)) {
        httpd_resp_send_chunk(async_req, NULL, 0);
    }
}

static void mjpeg_stream_worker(void *arg)
{
    (void)arg;
    while (1) {
        xSemaphoreGive(s_stream_worker_ready);

        httpd_req_t *async_req = NULL;
        if (xQueueReceive(s_stream_queue, &async_req, portMAX_DELAY) == pdTRUE && async_req != NULL) {
            handle_async_mjpeg_stream(async_req);
            if (httpd_req_async_handler_complete(async_req) != ESP_OK) {
                ESP_LOGW(TAG, "httpd_req_async_handler_complete failed");
            }
        }
    }
}

static esp_err_t start_stream_workers(void)
{
    if (s_stream_workers_started) {
        return ESP_OK;
    }

    s_stream_worker_ready = xSemaphoreCreateCounting(MAX_STREAM_WORKERS, 0);
    if (!s_stream_worker_ready) {
        ESP_LOGE(TAG, "Failed to create stream worker semaphore");
        return ESP_ERR_NO_MEM;
    }

    s_stream_queue = xQueueCreate(MAX_STREAM_WORKERS, sizeof(httpd_req_t *));
    if (!s_stream_queue) {
        ESP_LOGE(TAG, "Failed to create stream request queue");
        vSemaphoreDelete(s_stream_worker_ready);
        s_stream_worker_ready = NULL;
        return ESP_ERR_NO_MEM;
    }

    for (int i = 0; i < MAX_STREAM_WORKERS; i++) {
        char task_name[16];
        snprintf(task_name, sizeof(task_name), "mjpeg_w%d", i);
        BaseType_t ok = xTaskCreate(mjpeg_stream_worker,
                                    task_name,
                                    STREAM_WORKER_STACK_SIZE,
                                    NULL,
                                    STREAM_WORKER_PRIORITY,
                                    &s_stream_workers[i]);
        if (ok != pdPASS) {
            ESP_LOGE(TAG, "Failed to create stream worker task %d", i);
            return ESP_ERR_NO_MEM;
        }
    }

    s_stream_workers_started = true;
    return ESP_OK;
}

static esp_err_t stream_handler(httpd_req_t *req)
{
    if (!s_stream_worker_ready || !s_stream_queue) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(req, "Stream service unavailable");
        return ESP_OK;
    }

    BaseType_t got_worker = xSemaphoreTake(s_stream_worker_ready, 0);
    if (got_worker != pdTRUE) {
        // Preempt stale stream worker (e.g. rapid browser F5 / Reconnect) and wait up to 80 ms (4 * 20 ms)
        atomic_store(&s_stream_preempt, true);
        for (int i = 0; i < 4 && got_worker != pdTRUE; i++) {
            got_worker = xSemaphoreTake(s_stream_worker_ready, pdMS_TO_TICKS(20));
        }
        atomic_store(&s_stream_preempt, false);
    }

    if (got_worker != pdTRUE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_set_type(req, "text/plain");
        httpd_resp_set_hdr(req, "Access-Control-Allow-Origin", "*");
        httpd_resp_set_hdr(req, "Cache-Control", "no-store");
        httpd_resp_set_hdr(req, "Connection", "close");
        httpd_resp_sendstr(req, "Stream workers busy");
        return ESP_OK;
    }

    httpd_req_t *async_req = NULL;
    esp_err_t err = httpd_req_async_handler_begin(req, &async_req);
    if (err != ESP_OK || !async_req) {
        xSemaphoreGive(s_stream_worker_ready);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    if (xQueueSend(s_stream_queue, &async_req, 0) != pdTRUE) {
        httpd_req_async_handler_complete(async_req);
        xSemaphoreGive(s_stream_worker_ready);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    return ESP_OK;
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/video/status
// -----------------------------------------------------------------------------
static esp_err_t video_status_handler(httpd_req_t *req)
{
    c790_cable_status_t cable = {0};
    c790_get_cable_status(&cable);

    uint16_t det_w = 0, det_h = 0;
    bool interlaced = false;
    c790_get_detected_resolution(&det_w, &det_h, &interlaced);

    c790_diag_t diag = {0};
    c790_get_diagnostics(&diag);

    mipi_stream_stats_t stats = {0};
    mipi_csi_stream_get_stats(&stats);

    cJSON *root = cJSON_CreateObject();
    cJSON_AddBoolToObject(root, "ddc5v_present", cable.ddc5v_present);
    cJSON_AddBoolToObject(root, "tmds_clock_locked", cable.tmds_clock_locked);
    cJSON_AddBoolToObject(root, "video_sync_locked", cable.video_sync_locked);
    cJSON_AddBoolToObject(root, "is_hdmi", cable.is_hdmi);
    cJSON_AddStringToObject(root, "edid_profile", c790_get_edid_profile());
    cJSON_AddBoolToObject(root, "hpd_asserted", (diag.hpd_ctl & 0x01) != 0);
    cJSON_AddBoolToObject(root, "edid_readback_ok", diag.edid_readback_ok);

    cJSON *res = cJSON_CreateObject();
    cJSON_AddNumberToObject(res, "width", det_w);
    cJSON_AddNumberToObject(res, "height", det_h);
    cJSON_AddBoolToObject(res, "interlaced", interlaced);
    cJSON_AddItemToObject(root, "detected_resolution", res);

    cJSON *st = cJSON_CreateObject();
    cJSON_AddNumberToObject(st, "frames_captured", stats.frames_captured);
    cJSON_AddNumberToObject(st, "frames_encoded", stats.frames_encoded);
    cJSON_AddNumberToObject(st, "frames_dropped", stats.frames_dropped);
    cJSON_AddNumberToObject(st, "current_fps", stats.current_fps);
    cJSON_AddNumberToObject(st, "last_frame_size", stats.last_frame_size);
    cJSON_AddNumberToObject(st, "avg_encode_time_ms", stats.avg_encode_time_ms);
    cJSON_AddItemToObject(root, "stream_stats", st);

    cJSON *regs = cJSON_CreateObject();
    cJSON_AddNumberToObject(regs, "sys_status", diag.sys_status);
    cJSON_AddNumberToObject(regs, "hpd_ctl", diag.hpd_ctl);
    cJSON_AddNumberToObject(regs, "edid_mode", diag.edid_mode);
    cJSON_AddNumberToObject(regs, "vi_status1", diag.vi_status1);
    cJSON_AddNumberToObject(regs, "clk_status", diag.clk_status);
    cJSON_AddNumberToObject(regs, "phy_err", diag.phy_err);
    cJSON_AddNumberToObject(regs, "phy_ctl0", diag.phy_ctl0);
    cJSON_AddNumberToObject(regs, "phy_en", diag.phy_en);
    cJSON_AddNumberToObject(regs, "phy_rst", diag.phy_rst);
    cJSON_AddNumberToObject(regs, "ana_ctl", diag.ana_ctl);
    cJSON_AddNumberToObject(regs, "init_end", diag.init_end);
    cJSON_AddNumberToObject(regs, "confctl", diag.confctl);
    cJSON_AddNumberToObject(regs, "pllctl1", diag.pllctl1);
    cJSON_AddNumberToObject(regs, "csi_status", diag.csi_status);
    cJSON_AddNumberToObject(regs, "csi_err", (double)diag.csi_err);
    cJSON_AddNumberToObject(regs, "int_status", diag.int_status);
    cJSON_AddNumberToObject(regs, "hact", diag.hact);
    cJSON_AddNumberToObject(regs, "vact", diag.vact);
    cJSON_AddNumberToObject(regs, "hdcp_mode", diag.hdcp_mode);
    cJSON_AddNumberToObject(regs, "bcaps", diag.bcaps);
    cJSON_AddNumberToObject(regs, "bstatus1", diag.bstatus1);
    cJSON_AddBoolToObject(regs, "bksv_nonzero", diag.bksv_nonzero);
    cJSON_AddBoolToObject(regs, "aksv_nonzero", diag.aksv_nonzero);
    cJSON_AddNumberToObject(regs, "htotal", diag.htotal);
    cJSON_AddNumberToObject(regs, "vtotal", diag.vtotal);
    cJSON_AddNumberToObject(regs, "fv_cnt", diag.fv_cnt);
    cJSON_AddItemToObject(root, "bridge_regs", regs);

    return send_json_resp(req, root, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/video/config
// -----------------------------------------------------------------------------
static esp_err_t video_config_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    esp_err_t op_err = ESP_OK;
    bool did_edid = false;

    cJSON *j_edid = cJSON_GetObjectItem(root, "edid_profile");
    if (cJSON_IsString(j_edid) && j_edid->valuestring) {
        op_err = c790_set_edid_profile(j_edid->valuestring);
        did_edid = true;
    }

    cJSON *j_hp = cJSON_GetObjectItem(root, "hotplug");
    if (op_err == ESP_OK && !did_edid && cJSON_IsTrue(j_hp)) {
        op_err = c790_hotplug_reset();
    }

    cJSON *j_usb = cJSON_GetObjectItem(root, "usb_reattach");
    if (op_err == ESP_OK && !did_edid && cJSON_IsTrue(j_usb)) {
        op_err = usb_hid_reattach();
    }

    cJSON_Delete(root);

    cJSON *resp = cJSON_CreateObject();
    if (op_err != ESP_OK) {
        cJSON_AddStringToObject(resp, "status", "error");
        cJSON_AddStringToObject(resp, "error", esp_err_to_name(op_err));
        cJSON_AddStringToObject(resp, "edid_profile", c790_get_edid_profile());
        return send_json_resp(req, resp, 400);
    }

    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddStringToObject(resp, "edid_profile", c790_get_edid_profile());
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Key Name to HID Keycode Translation Table
// -----------------------------------------------------------------------------
static uint8_t parse_key_name(const char *name, uint8_t *modifiers)
{
    if (!name) return 0;
    if (strcasecmp(name, "enter") == 0 || strcasecmp(name, "return") == 0) return 0x28;
    if (strcasecmp(name, "escape") == 0 || strcasecmp(name, "esc") == 0) return 0x29;
    if (strcasecmp(name, "backspace") == 0) return 0x2A;
    if (strcasecmp(name, "tab") == 0) return 0x2B;
    if (strcasecmp(name, "space") == 0) return 0x2C;
    if (strcasecmp(name, "delete") == 0 || strcasecmp(name, "del") == 0) return 0x4C;
    if (strcasecmp(name, "insert") == 0) return 0x49;
    if (strcasecmp(name, "home") == 0) return 0x4A;
    if (strcasecmp(name, "end") == 0) return 0x4D;
    if (strcasecmp(name, "pageup") == 0) return 0x4B;
    if (strcasecmp(name, "pagedown") == 0) return 0x4E;
    if (strcasecmp(name, "right") == 0) return 0x4F;
    if (strcasecmp(name, "left") == 0) return 0x50;
    if (strcasecmp(name, "down") == 0) return 0x51;
    if (strcasecmp(name, "up") == 0) return 0x52;
    if (strcasecmp(name, "capslock") == 0 || strcasecmp(name, "caps_lock") == 0 || strcasecmp(name, "caps") == 0) return 0x39;
    if (strcasecmp(name, "numlock") == 0 || strcasecmp(name, "num_lock") == 0 || strcasecmp(name, "num") == 0) return 0x53;
    if (strcasecmp(name, "scrolllock") == 0 || strcasecmp(name, "scroll_lock") == 0 || strcasecmp(name, "scrl") == 0) return 0x47;
    if (strcasecmp(name, "printscreen") == 0 || strcasecmp(name, "prtsc") == 0) return 0x46;
    if (strcasecmp(name, "pause") == 0) return 0x48;
    if (strcasecmp(name, "contextmenu") == 0 || strcasecmp(name, "menu") == 0 || strcasecmp(name, "apps") == 0) return 0x65;

    // Function keys F1 - F12
    for (int i = 1; i <= 12; i++) {
        char fname[8];
        snprintf(fname, sizeof(fname), "f%d", i);
        if (strcasecmp(name, fname) == 0) {
            return 0x3A + (i - 1);
        }
    }

    // Modifiers
    if (modifiers) {
        if (strcasecmp(name, "ctrl") == 0 || strcasecmp(name, "control") == 0) {
            *modifiers |= KEYBOARD_MOD_LCTRL;
            return 0;
        }
        if (strcasecmp(name, "alt") == 0) {
            *modifiers |= KEYBOARD_MOD_LALT;
            return 0;
        }
        if (strcasecmp(name, "shift") == 0) {
            *modifiers |= KEYBOARD_MOD_LSHIFT;
            return 0;
        }
        if (strcasecmp(name, "gui") == 0 || strcasecmp(name, "win") == 0 || strcasecmp(name, "cmd") == 0) {
            *modifiers |= KEYBOARD_MOD_LGUI;
            return 0;
        }
    }

    // Single character a-z
    if (strlen(name) == 1) {
        char c = name[0];
        if (c >= 'a' && c <= 'z') return 0x04 + (c - 'a');
        if (c >= 'A' && c <= 'Z') {
            if (modifiers) *modifiers |= KEYBOARD_MOD_LSHIFT;
            return 0x04 + (c - 'A');
        }
        if (c >= '1' && c <= '9') return 0x1E + (c - '1');
        if (c == '0') return 0x27;
    }
    return 0;
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/hid/keyboard
// -----------------------------------------------------------------------------
static esp_err_t keyboard_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = j_action ? j_action->valuestring : "press";

    uint8_t modifiers = 0;
    cJSON *j_mods = cJSON_GetObjectItem(root, "modifiers");
    if (cJSON_IsArray(j_mods)) {
        int m_count = cJSON_GetArraySize(j_mods);
        for (int i = 0; i < m_count; i++) {
            cJSON *m = cJSON_GetArrayItem(j_mods, i);
            if (cJSON_IsString(m)) {
                if (strcasecmp(m->valuestring, "ctrl") == 0) modifiers |= KEYBOARD_MOD_LCTRL;
                else if (strcasecmp(m->valuestring, "shift") == 0) modifiers |= KEYBOARD_MOD_LSHIFT;
                else if (strcasecmp(m->valuestring, "alt") == 0) modifiers |= KEYBOARD_MOD_LALT;
                else if (strcasecmp(m->valuestring, "gui") == 0) modifiers |= KEYBOARD_MOD_LGUI;
            }
        }
    }

    if (strcmp(action, "press") == 0) {
        cJSON *j_key = cJSON_GetObjectItem(root, "key");
        uint8_t kcode = parse_key_name(j_key ? j_key->valuestring : NULL, &modifiers);
        if (cJSON_IsNumber(j_key)) kcode = (uint8_t)j_key->valueint;
        bool is_lock_key = (kcode == 0x39 || kcode == 0x53 || kcode == 0x47);
        cJSON *j_hold = cJSON_GetObjectItem(root, "hold_ms");
        uint32_t hold_ms = j_hold ? (uint32_t)j_hold->valueint : (is_lock_key ? 45 : 30);
        uint32_t prev_led_seq = usb_hid_get_led_seq();
        usb_hid_keyboard_press(kcode, modifiers, hold_ms);
        if (usb_hid_is_mounted() && is_lock_key) {
            usb_hid_wait_led_change(prev_led_seq, 250);
        }
    } else if (strcmp(action, "down") == 0) {
        cJSON *j_key = cJSON_GetObjectItem(root, "key");
        uint8_t kcode = parse_key_name(j_key ? j_key->valuestring : NULL, &modifiers);
        if (cJSON_IsNumber(j_key)) kcode = (uint8_t)j_key->valueint;
        usb_hid_keyboard_down(kcode, modifiers);
    } else if (strcmp(action, "up") == 0) {
        usb_hid_keyboard_up();
    } else if (strcmp(action, "type") == 0) {
        cJSON *j_text = cJSON_GetObjectItem(root, "text");
        cJSON *j_del = cJSON_GetObjectItem(root, "delay_ms");
        uint32_t delay_ms = j_del ? (uint32_t)j_del->valueint : 10;
        if (j_text && j_text->valuestring) {
            usb_hid_keyboard_type(j_text->valuestring, delay_ms);
        }
    } else if (strcmp(action, "hotkey") == 0) {
        cJSON *j_keys = cJSON_GetObjectItem(root, "keys");
        uint8_t kcodes[6] = {0};
        size_t count = 0;
        if (cJSON_IsArray(j_keys)) {
            int sz = cJSON_GetArraySize(j_keys);
            for (int i = 0; i < sz && count < 6; i++) {
                cJSON *item = cJSON_GetArrayItem(j_keys, i);
                if (cJSON_IsString(item)) {
                    uint8_t kc = parse_key_name(item->valuestring, &modifiers);
                    if (kc > 0) kcodes[count++] = kc;
                }
            }
        }
        cJSON *j_hold = cJSON_GetObjectItem(root, "hold_ms");
        uint32_t hold_ms = j_hold ? (uint32_t)j_hold->valueint : 100;
        usb_hid_keyboard_hotkey(kcodes, count, modifiers, hold_ms);
    } else if (strcmp(action, "raw") == 0) {
        cJSON *j_raw_mods = cJSON_GetObjectItem(root, "modifiers");
        cJSON *j_raw_keys = cJSON_GetObjectItem(root, "keycodes");
        uint8_t raw_mod = j_raw_mods ? (uint8_t)j_raw_mods->valueint : 0;
        uint8_t raw_keys[6] = {0};
        if (cJSON_IsArray(j_raw_keys)) {
            for (int i = 0; i < cJSON_GetArraySize(j_raw_keys) && i < 6; i++) {
                raw_keys[i] = (uint8_t)cJSON_GetArrayItem(j_raw_keys, i)->valueint;
            }
        }
        usb_hid_keyboard_raw(raw_mod, raw_keys);
    }
    cJSON_Delete(root);

    hid_led_status_t leds = {0};
    usb_hid_get_led_status(&leds);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    cJSON *j_leds = cJSON_CreateObject();
    cJSON_AddBoolToObject(j_leds, "num_lock", leds.num_lock);
    cJSON_AddBoolToObject(j_leds, "caps_lock", leds.caps_lock);
    cJSON_AddBoolToObject(j_leds, "scroll_lock", leds.scroll_lock);
    cJSON_AddItemToObject(resp, "leds", j_leds);

    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/hid/mouse
// -----------------------------------------------------------------------------
static esp_err_t mouse_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_mode = cJSON_GetObjectItem(root, "mode");
    const char *mode = j_mode ? j_mode->valuestring : "absolute";

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = j_action ? j_action->valuestring : "move";

    cJSON *j_btn = cJSON_GetObjectItem(root, "button");
    uint8_t btn_mask = MOUSE_BUTTON_LEFT;
    if (j_btn && j_btn->valuestring) {
        if (strcasecmp(j_btn->valuestring, "right") == 0) btn_mask = MOUSE_BUTTON_RIGHT;
        else if (strcasecmp(j_btn->valuestring, "middle") == 0) btn_mask = MOUSE_BUTTON_MIDDLE;
    }

    int wheel = 0, pan = 0;
    cJSON *j_wheel = cJSON_GetObjectItem(root, "wheel");
    if (j_wheel) wheel = j_wheel->valueint;
    cJSON *j_pan = cJSON_GetObjectItem(root, "pan");
    if (j_pan) pan = j_pan->valueint;

    if (strcmp(mode, "absolute") == 0) {
        cJSON *j_x = cJSON_GetObjectItem(root, "x");
        cJSON *j_y = cJSON_GetObjectItem(root, "y");
        cJSON *j_sw = cJSON_GetObjectItem(root, "screen_width");
        cJSON *j_sh = cJSON_GetObjectItem(root, "screen_height");

        int screen_w = (j_sw && j_sw->valueint > 0) ? j_sw->valueint : 1920;
        int screen_h = (j_sh && j_sh->valueint > 0) ? j_sh->valueint : 1080;
        int x = j_x ? j_x->valueint : 0;
        int y = j_y ? j_y->valueint : 0;

        // Clamp to screen boundaries before scaling to prevent integer overflow/wrap-around
        if (x < 0) x = 0;
        else if (x > screen_w) x = screen_w;
        if (y < 0) y = 0;
        else if (y > screen_h) y = screen_h;

        // Normalize (X, Y) to 0..32767
        uint16_t abs_x = (uint16_t)(((uint64_t)x * 32767) / screen_w);
        uint16_t abs_y = (uint16_t)(((uint64_t)y * 32767) / screen_h);
        if (abs_x > 32767) abs_x = 32767;
        if (abs_y > 32767) abs_y = 32767;

        if (strcmp(action, "click") == 0) {
            usb_hid_mouse_click(abs_x, abs_y, btn_mask, 1);
        } else if (strcmp(action, "double_click") == 0) {
            usb_hid_mouse_click(abs_x, abs_y, btn_mask, 2);
        } else if (strcmp(action, "drag") == 0) {
            cJSON *j_x2 = cJSON_GetObjectItem(root, "x2");
            cJSON *j_y2 = cJSON_GetObjectItem(root, "y2");
            int x2 = j_x2 ? j_x2->valueint : x;
            int y2 = j_y2 ? j_y2->valueint : y;
            if (x2 < 0) x2 = 0;
            else if (x2 > screen_w) x2 = screen_w;
            if (y2 < 0) y2 = 0;
            else if (y2 > screen_h) y2 = screen_h;

            uint16_t abs_x2 = (uint16_t)(((uint64_t)x2 * 32767) / screen_w);
            uint16_t abs_y2 = (uint16_t)(((uint64_t)y2 * 32767) / screen_h);
            if (abs_x2 > 32767) abs_x2 = 32767;
            if (abs_y2 > 32767) abs_y2 = 32767;

            cJSON *j_steps = cJSON_GetObjectItem(root, "steps");
            uint8_t steps = (j_steps && j_steps->valueint > 0) ? (uint8_t)j_steps->valueint : 10;
            cJSON *j_del = cJSON_GetObjectItem(root, "delay_ms");
            uint32_t del_ms = (j_del && j_del->valueint > 0) ? (uint32_t)j_del->valueint : 15;

            usb_hid_mouse_drag(abs_x, abs_y, abs_x2, abs_y2, btn_mask, steps, del_ms);
        } else if (strcmp(action, "move") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, (int8_t)wheel, (int8_t)pan);
        } else if (strcmp(action, "down") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, btn_mask, (int8_t)wheel, (int8_t)pan);
        } else if (strcmp(action, "up") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, (int8_t)wheel, (int8_t)pan);
        } else if (strcmp(action, "scroll") == 0) {
            usb_hid_mouse_absolute(abs_x, abs_y, 0, (int8_t)wheel, (int8_t)pan);
        }
    } else {
        // Relative mouse
        cJSON *j_dx = cJSON_GetObjectItem(root, "dx");
        cJSON *j_dy = cJSON_GetObjectItem(root, "dy");
        int dx = j_dx ? j_dx->valueint : 0;
        int dy = j_dy ? j_dy->valueint : 0;
        uint8_t b = (strcmp(action, "click") == 0 || strcmp(action, "down") == 0) ? btn_mask : 0;
        usb_hid_mouse_relative((int8_t)dx, (int8_t)dy, b, (int8_t)wheel, (int8_t)pan);
        if (strcmp(action, "click") == 0) {
            if (usb_hid_is_mounted()) {
                vTaskDelay(pdMS_TO_TICKS(30));
            }
            usb_hid_mouse_relative(0, 0, 0, 0, 0);
        }
    }
    cJSON_Delete(root);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/atx/power
// -----------------------------------------------------------------------------
static esp_err_t power_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    if (!body) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Missing request body");
        return ESP_FAIL;
    }

    cJSON *root = cJSON_Parse(body);
    free(body);
    if (!root) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "Invalid JSON");
        return ESP_FAIL;
    }

    cJSON *j_action = cJSON_GetObjectItem(root, "action");
    const char *action = j_action ? j_action->valuestring : "click";

    if (strcmp(action, "click") == 0) {
        atx_power_click();
    } else if (strcmp(action, "hold") == 0) {
        atx_power_hold();
    } else if (strcmp(action, "on") == 0) {
        atx_power_on();
    } else if (strcmp(action, "off") == 0) {
        atx_power_off();
    } else if (strcmp(action, "cycle") == 0) {
        atx_power_cycle();
    }
    cJSON_Delete(root);

    atx_status_t stat = {0};
    atx_get_status(&stat);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddBoolToObject(resp, "connected", stat.connected);
    cJSON_AddStringToObject(resp, "power_state", stat.power_state_str);
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: POST /api/v1/atx/reset
// -----------------------------------------------------------------------------
static esp_err_t reset_handler(httpd_req_t *req)
{
    char *body = read_request_body(req);
    uint32_t dur_ms = 500;
    if (body) {
        cJSON *root = cJSON_Parse(body);
        if (root) {
            cJSON *j_dur = cJSON_GetObjectItem(root, "duration_ms");
            if (j_dur) dur_ms = (uint32_t)j_dur->valueint;
            cJSON_Delete(root);
        }
        free(body);
    }

    atx_reset_pulse(dur_ms);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/atx/status
// -----------------------------------------------------------------------------
static esp_err_t atx_status_handler(httpd_req_t *req)
{
    atx_status_t stat = {0};
    atx_get_status(&stat);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddBoolToObject(resp, "connected", stat.connected);
    cJSON_AddStringToObject(resp, "power_state", stat.power_state_str);
    cJSON_AddBoolToObject(resp, "pwr_led", stat.pwr_led);
    cJSON_AddBoolToObject(resp, "hdd_led", stat.hdd_led);
    cJSON_AddNumberToObject(resp, "uptime_seconds", stat.uptime_seconds);

    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/system/status
// -----------------------------------------------------------------------------
static esp_err_t system_status_handler(httpd_req_t *req)
{
    hid_led_status_t leds = {0};
    usb_hid_get_led_status(&leds);

    cJSON *resp = cJSON_CreateObject();
    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddStringToObject(resp, "device", "ESP32-P4-Nano-IPKVM");
    cJSON_AddNumberToObject(resp, "free_heap", esp_get_free_heap_size());
    cJSON_AddNumberToObject(resp, "free_psram", heap_caps_get_free_size(MALLOC_CAP_SPIRAM));
    cJSON_AddNumberToObject(resp, "free_internal_heap", heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
    cJSON_AddNumberToObject(resp, "uptime_sec", (uint32_t)(esp_timer_get_time() / 1000000));
    cJSON_AddBoolToObject(resp, "usb_mounted", usb_hid_is_mounted());
    cJSON *j_leds = cJSON_CreateObject();
    cJSON_AddBoolToObject(j_leds, "num_lock", leds.num_lock);
    cJSON_AddBoolToObject(j_leds, "caps_lock", leds.caps_lock);
    cJSON_AddBoolToObject(j_leds, "scroll_lock", leds.scroll_lock);
    cJSON_AddItemToObject(resp, "leds", j_leds);

    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// Endpoint: GET /api/v1/logs?since=<uint32>
// -----------------------------------------------------------------------------
#define LOGS_FETCH_MAX 64

static esp_err_t logs_handler(httpd_req_t *req)
{
    uint32_t since_seq = 0;
    char query[128];
    if (httpd_req_get_url_query_str(req, query, sizeof(query)) == ESP_OK) {
        char since_str[24];
        if (httpd_query_key_value(query, "since", since_str, sizeof(since_str)) == ESP_OK) {
            if (since_str[0] >= '0' && since_str[0] <= '9') {
                char *endptr = NULL;
                unsigned long val = strtoul(since_str, &endptr, 10);
                if (endptr != since_str) {
                    since_seq = (uint32_t)val;
                }
            }
        }
    }

    kvm_log_entry_t *entries = (kvm_log_entry_t *)heap_caps_malloc(
        LOGS_FETCH_MAX * sizeof(kvm_log_entry_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!entries) {
        entries = (kvm_log_entry_t *)malloc(LOGS_FETCH_MAX * sizeof(kvm_log_entry_t));
    }
    if (!entries) {
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    uint32_t next_seq = since_seq;
    uint32_t dropped = 0;
    size_t count = kvm_log_get_since(since_seq, entries, LOGS_FETCH_MAX, &next_seq, &dropped);

    cJSON *resp = cJSON_CreateObject();
    if (!resp) {
        free(entries);
        httpd_resp_send_500(req);
        return ESP_FAIL;
    }

    cJSON_AddStringToObject(resp, "status", "ok");
    cJSON_AddNumberToObject(resp, "next_seq", (double)next_seq);
    cJSON_AddNumberToObject(resp, "dropped", (double)dropped);

    cJSON *j_logs = cJSON_CreateArray();
    if (j_logs) {
        for (size_t i = 0; i < count; i++) {
            cJSON *item = cJSON_CreateObject();
            if (item) {
                cJSON_AddNumberToObject(item, "seq", (double)entries[i].seq);
                cJSON_AddNumberToObject(item, "ts_ms", (double)entries[i].ts_ms);
                cJSON_AddStringToObject(item, "line", entries[i].line);
                cJSON_AddItemToArray(j_logs, item);
            }
        }
        cJSON_AddItemToObject(resp, "logs", j_logs);
    }

    free(entries);
    return send_json_resp(req, resp, 200);
}

// -----------------------------------------------------------------------------
// HTTP Server Management
// -----------------------------------------------------------------------------
esp_err_t kvm_server_start(uint16_t port)
{
    if (s_server) {
        ESP_LOGI(TAG, "HTTP server already running");
        return ESP_OK;
    }

    atomic_store(&s_stream_stopping, false);
    atomic_store(&s_stream_preempt, false);
    esp_err_t worker_ret = start_stream_workers();
    if (worker_ret != ESP_OK) {
        return worker_ret;
    }

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.server_port = port;
    config.ctrl_port = port + 1;
    config.max_uri_handlers = 16;
    config.stack_size = 8192;
    config.lru_purge_enable = true;
    config.max_open_sockets = 7; // CONFIG_LWIP_MAX_SOCKETS=10 minus 3 internal httpd sockets
    config.backlog_conn = 16;

    ESP_LOGI(TAG, "Starting ESP-HTTPD server on port %d...", port);
    esp_err_t ret = httpd_start(&s_server, &config);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "httpd_start failed: %s", esp_err_to_name(ret));
        return ret;
    }

    const httpd_uri_t uri_root = {
        .uri = "/",
        .method = HTTP_GET,
        .handler = root_handler
    };
    httpd_register_uri_handler(s_server, &uri_root);

    const httpd_uri_t uri_capture = {
        .uri = "/api/v1/capture",
        .method = HTTP_GET,
        .handler = capture_handler
    };
    httpd_register_uri_handler(s_server, &uri_capture);

    const httpd_uri_t uri_stream1 = {
        .uri = "/api/v1/stream",
        .method = HTTP_GET,
        .handler = stream_handler
    };
    httpd_register_uri_handler(s_server, &uri_stream1);

    const httpd_uri_t uri_stream2 = {
        .uri = "/stream",
        .method = HTTP_GET,
        .handler = stream_handler
    };
    httpd_register_uri_handler(s_server, &uri_stream2);

    const httpd_uri_t uri_vstatus = {
        .uri = "/api/v1/video/status",
        .method = HTTP_GET,
        .handler = video_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_vstatus);

    const httpd_uri_t uri_vconfig = {
        .uri = "/api/v1/video/config",
        .method = HTTP_POST,
        .handler = video_config_handler
    };
    httpd_register_uri_handler(s_server, &uri_vconfig);

    const httpd_uri_t uri_kbd = {
        .uri = "/api/v1/hid/keyboard",
        .method = HTTP_POST,
        .handler = keyboard_handler
    };
    httpd_register_uri_handler(s_server, &uri_kbd);

    const httpd_uri_t uri_mouse = {
        .uri = "/api/v1/hid/mouse",
        .method = HTTP_POST,
        .handler = mouse_handler
    };
    httpd_register_uri_handler(s_server, &uri_mouse);

    const httpd_uri_t uri_power = {
        .uri = "/api/v1/atx/power",
        .method = HTTP_POST,
        .handler = power_handler
    };
    httpd_register_uri_handler(s_server, &uri_power);

    const httpd_uri_t uri_reset = {
        .uri = "/api/v1/atx/reset",
        .method = HTTP_POST,
        .handler = reset_handler
    };
    httpd_register_uri_handler(s_server, &uri_reset);

    const httpd_uri_t uri_atx_status = {
        .uri = "/api/v1/atx/status",
        .method = HTTP_GET,
        .handler = atx_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_atx_status);

    const httpd_uri_t uri_sys_status = {
        .uri = "/api/v1/system/status",
        .method = HTTP_GET,
        .handler = system_status_handler
    };
    httpd_register_uri_handler(s_server, &uri_sys_status);

    const httpd_uri_t uri_logs = {
        .uri = "/api/v1/logs",
        .method = HTTP_GET,
        .handler = logs_handler
    };
    httpd_register_uri_handler(s_server, &uri_logs);

    ESP_LOGI(TAG, "All REST and MJPEG endpoints registered successfully");
    return ESP_OK;
}

esp_err_t kvm_server_stop(void)
{
    if (s_server) {
        atomic_store(&s_stream_stopping, true);
        if (s_stream_worker_ready) {
            for (int i = 0; i < 20; i++) {
                if (uxSemaphoreGetCount(s_stream_worker_ready) == MAX_STREAM_WORKERS) {
                    break;
                }
                vTaskDelay(pdMS_TO_TICKS(10));
            }
        }
        httpd_stop(s_server);
        s_server = NULL;
    }
    return ESP_OK;
}

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    static bool s_did_scan = false;

    if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_START) {
        ESP_LOGI(TAG, "WiFi STA started, connecting to SSID: %s", CONFIG_KVM_WIFI_SSID);
        esp_wifi_connect();
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_STA_DISCONNECTED) {
        wifi_event_sta_disconnected_t *disc = (wifi_event_sta_disconnected_t *)event_data;
        uint8_t reason = disc ? disc->reason : 0;
        ESP_LOGW(TAG, "WiFi disconnected (reason=%u)", reason);
        if (reason == WIFI_REASON_NO_AP_FOUND && !s_did_scan) {
            s_did_scan = true;
            ESP_LOGW(TAG, "AP '%s' not found; scanning visible 2.4GHz/5GHz networks...", CONFIG_KVM_WIFI_SSID);
            esp_wifi_scan_start(NULL, false);
        } else {
            vTaskDelay(pdMS_TO_TICKS(2000));
            esp_wifi_connect();
        }
    } else if (event_base == WIFI_EVENT && event_id == WIFI_EVENT_SCAN_DONE) {
        uint16_t ap_count = 10;
        wifi_ap_record_t ap_info[10];
        if (esp_wifi_scan_get_ap_records(&ap_count, ap_info) == ESP_OK) {
            ESP_LOGI(TAG, "WiFi scan complete: %u AP(s) found", ap_count);
            for (int i = 0; i < ap_count; i++) {
                ESP_LOGI(TAG, "Visible 2.4GHz/5GHz AP [%d]: SSID='%s' ch=%d rssi=%d",
                         i, (const char *)ap_info[i].ssid, ap_info[i].primary, ap_info[i].rssi);
            }
        }
        esp_wifi_connect();
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)event_data;
        ESP_LOGI(TAG, "Got IPv4 Address: " IPSTR, IP2STR(&event->ip_info.ip));
    }
}

esp_err_t kvm_network_init(void)
{
    ESP_LOGI(TAG, "Initializing network netif (WiFi 6 via ESP-Hosted / Ethernet)...");
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_loop_create_default());

    esp_netif_create_default_wifi_sta();

    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK_WITHOUT_ABORT(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t wifi_ret = esp_wifi_init(&cfg);
    if (wifi_ret == ESP_OK) {
        wifi_config_t wifi_config = {0};
        strncpy((char *)wifi_config.sta.ssid, CONFIG_KVM_WIFI_SSID, sizeof(wifi_config.sta.ssid) - 1);
        strncpy((char *)wifi_config.sta.password, CONFIG_KVM_WIFI_PASSWORD, sizeof(wifi_config.sta.password) - 1);
        wifi_config.sta.threshold.authmode = strlen(CONFIG_KVM_WIFI_PASSWORD) > 0
                                                 ? WIFI_AUTH_WPA2_PSK
                                                 : WIFI_AUTH_OPEN;

        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_mode(WIFI_MODE_STA));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_set_config(WIFI_IF_STA, &wifi_config));
        ESP_ERROR_CHECK_WITHOUT_ABORT(esp_wifi_start());
    } else {
        ESP_LOGW(TAG, "esp_wifi_init returned %s (continuing with HTTP server startup)",
                 esp_err_to_name(wifi_ret));
    }

    // Start HTTP server on configured port
    return kvm_server_start(CONFIG_KVM_HTTP_PORT);
}
