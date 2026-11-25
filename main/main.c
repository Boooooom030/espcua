#include <stdio.h>
#include <string.h>
#include "sdkconfig.h"
#include "esp_log.h"
#include "esp_system.h"
#include "nvs_flash.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_heap_caps.h"

#include "c790.h"
#include "mipi_csi_stream.h"
#include "usb_hid.h"
#include "atx_control.h"
#include "kvm_network.h"
#include "kvm_log.h"
#include "usb_console.h"

static const char *TAG = "MAIN";

static void system_telemetry_task(void *pvParameters)
{
    uint32_t unmounted_hdmi_ticks = 0;
    uint32_t hdmi_reattach_tries = 0;
    uint32_t c790_retry_ticks = 0;
    uint32_t tick = 0;
    c790_cable_status_t last_cable = {0};

    while (1) {
        vTaskDelay(pdMS_TO_TICKS(2000)); // Poll HDMI wake every 2s

        if (!c790_is_initialized()) {
            if (++c790_retry_ticks >= 3) {
                c790_retry_ticks = 0;
                if (c790_init(I2C_NUM_0,
                              (gpio_num_t)CONFIG_KVM_I2C_SDA_PIN,
                              (gpio_num_t)CONFIG_KVM_I2C_SCL_PIN,
                              C790_DEFAULT_I2C_ADDR) == ESP_OK) {
                    ESP_LOGI(TAG, "C790 HDMI bridge initialized on dynamic retry");
                }
            }
        } else {
            c790_retry_ticks = 0;
        }

        c790_cable_status_t cable = {0};
        esp_err_t cable_err = c790_get_cable_status(&cable);
        if (cable_err == ESP_OK) {
            last_cable = cable;
            usb_hid_set_host_video_present(cable.ddc5v_present || cable.tmds_clock_locked);
            atx_set_host_alive_hint(cable.tmds_clock_locked || cable.video_sync_locked);
        } else if (cable_err == ESP_ERR_TIMEOUT) {
            // Preserve prior state across transient I2C mutex contention (e.g. EDID / HPD cycle)
            cable = last_cable;
        } else {
            memset(&last_cable, 0, sizeof(last_cable));
            usb_hid_set_host_video_present(false);
            atx_set_host_alive_hint(false);
        }

        if (usb_hid_is_mounted() || !(cable.tmds_clock_locked && cable.video_sync_locked)) {
            unmounted_hdmi_ticks = 0;
            hdmi_reattach_tries = 0;
        } else if (usb_hid_can_auto_reattach()) {
            unmounted_hdmi_ticks++;
            if ((unmounted_hdmi_ticks == 4 || unmounted_hdmi_ticks == 12) &&
                hdmi_reattach_tries < 2) {
                hdmi_reattach_tries++;
                ESP_LOGI(TAG, "HDMI LOCKED while USB idle/unmounted; triggering USB HID SE0 re-attach (%u/2)",
                         (unsigned)hdmi_reattach_tries);
                (void)usb_hid_reattach();
            }
        }

        if (++tick < 5) {
            continue;
        }
        tick = 0;

        size_t free_sram = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
        size_t free_psram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);

        uint16_t w = 0, h = 0;
        bool interlaced = false;
        c790_get_detected_resolution(&w, &h, &interlaced);

        atx_status_t atx = {0};
        atx_get_status(&atx);

        mipi_stream_stats_t stats = {0};
        mipi_csi_stream_get_stats(&stats);

        bool usb_mounted = usb_hid_is_mounted();
        bool hdmi_sync_ok = cable.tmds_clock_locked && cable.video_sync_locked;
        const char *hdmi_state = hdmi_sync_ok ? "LOCKED" : (cable.tmds_clock_locked ? "TMDS_NOSYNC" : "NO_SIGNAL");

        ESP_LOGI(TAG, "--- Telemetry: SRAM: %u KB | PSRAM: %u KB | HDMI: %s (%ux%u) | USB: %s | ATX: %s | FPS: %.1f ---",
                 (unsigned int)(free_sram / 1024),
                 (unsigned int)(free_psram / 1024),
                 hdmi_state,
                 w, h,
                 usb_mounted ? "MOUNTED" : "UNMOUNTED",
                 atx.power_state_str ? atx.power_state_str : "unknown",
                 stats.current_fps);
    }
}

void app_main(void)
{
    kvm_log_init();

    ESP_LOGI(TAG, "=========================================================");
    ESP_LOGI(TAG, "    ESP32-P4 IP-KVM & CUA-Driver Firmware Starting...    ");
    ESP_LOGI(TAG, "=========================================================");

    // 1. Initialize NVS Flash
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        ret = nvs_flash_init();
    }
    ESP_ERROR_CHECK(ret);

    // 2. Initialize ATX Motherboard Control GPIOs
    ESP_LOGI(TAG, "[1/5] Initializing ATX Motherboard Control...");
    ret = atx_control_init((gpio_num_t)CONFIG_KVM_ATX_PWR_PIN,
                           (gpio_num_t)CONFIG_KVM_ATX_RST_PIN,
                           (gpio_num_t)CONFIG_KVM_ATX_PWR_LED_PIN,
                           (gpio_num_t)CONFIG_KVM_ATX_HDD_LED_PIN);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "ATX control init failed: %s", esp_err_to_name(ret));
    }

    // 3. Initialize USB Composite HID Device (TinyUSB: 3 HID Interfaces — Keyboard, Abs Pointer, Rel Mouse)
    ESP_LOGI(TAG, "[2/5] Initializing USB Composite HID Device...");
    ret = usb_hid_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "USB HID init failed: %s", esp_err_to_name(ret));
    }

    // 4. Initialize C790 HDMI-to-CSI Bridge (TC358743 via I2C)
    ESP_LOGI(TAG, "[3/5] Initializing C790 HDMI-to-CSI Bridge...");
    ret = c790_init(I2C_NUM_0,
                    (gpio_num_t)CONFIG_KVM_I2C_SDA_PIN,
                    (gpio_num_t)CONFIG_KVM_I2C_SCL_PIN,
                    C790_DEFAULT_I2C_ADDR);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "C790 HDMI bridge not responding yet (will retry dynamically)");
    }

    // 5. Initialize MIPI-CSI Video Receiver and Hardware JPEG Engine
    ESP_LOGI(TAG, "[4/5] Initializing MIPI-CSI Video & HW JPEG Pipeline...");
    ret = mipi_csi_stream_init(DEFAULT_VIDEO_WIDTH, DEFAULT_VIDEO_HEIGHT);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "MIPI-CSI stream init failed: %s", esp_err_to_name(ret));
    }

    // 6. Initialize Network Netif & HTTP Server (REST + MJPEG)
    ESP_LOGI(TAG, "[5/5] Initializing Network Netif & HTTP Server...");
    ret = kvm_network_init();
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Network server init failed: %s", esp_err_to_name(ret));
    }

    ret = usb_console_init();
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "USB console CLI init failed: %s", esp_err_to_name(ret));
    }

    // 7. Start Telemetry Task
    xTaskCreatePinnedToCore(system_telemetry_task, "telemetry", 4096, NULL, 1, NULL, 0);

    ESP_LOGI(TAG, "ESP32-P4 IP-KVM initialization complete. System online.");
}
