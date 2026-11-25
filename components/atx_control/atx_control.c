#include "atx_control.h"
#include <string.h>
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"

static const char *TAG = "ATX_CTRL";

static gpio_num_t s_pwr_pin = ATX_DEFAULT_PWR_PIN;
static gpio_num_t s_rst_pin = ATX_DEFAULT_RST_PIN;
static gpio_num_t s_pwr_led_pin = ATX_DEFAULT_PWR_LED_PIN;
static gpio_num_t s_hdd_led_pin = ATX_DEFAULT_HDD_LED_PIN;

static SemaphoreHandle_t s_atx_mutex = NULL;
static portMUX_TYPE s_status_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_atx_initialized = false;
static atx_status_t s_status = {
    .power_state = ATX_STATE_DISCONNECTED,
    .power_state_str = "disconnected",
    .connected = false,
    .pwr_led = false,
    .hdd_led = false,
    .uptime_seconds = 0
};

static int64_t s_power_on_us = 0;
static int64_t s_last_action_us = -10000000LL;
static volatile bool s_host_alive_hint = false;
static bool s_ever_seen_signal = false;
static bool s_pins_floating = true;

// LED Sampling & S3 Sleep State Machine
#define SAMPLE_WINDOW_SIZE 100 // 100 samples * 20ms = 2000ms window
static uint8_t s_pwr_samples[SAMPLE_WINDOW_SIZE] = {0};
static int s_sample_idx = 0;

static bool probe_atx_inputs_floating(void)
{
    gpio_pulldown_dis(s_pwr_led_pin);
    gpio_pulldown_dis(s_hdd_led_pin);
    gpio_pullup_en(s_pwr_led_pin);
    gpio_pullup_en(s_hdd_led_pin);
    esp_rom_delay_us(30);

    bool pwr_pu = gpio_get_level(s_pwr_led_pin) != 0;
    bool hdd_pu = gpio_get_level(s_hdd_led_pin) != 0;

    gpio_pullup_dis(s_pwr_led_pin);
    gpio_pullup_dis(s_hdd_led_pin);
    gpio_pulldown_en(s_pwr_led_pin);
    gpio_pulldown_en(s_hdd_led_pin);
    esp_rom_delay_us(20);

    return pwr_pu && hdd_pu;
}

static void atx_monitor_task(void *pvParameters)
{
    ESP_LOGI(TAG, "ATX LED monitor & S3 sleep detector task started");
    s_pins_floating = probe_atx_inputs_floating();
    int probe_div = 0;

    while (1) {
        bool pwr_raw = gpio_get_level(s_pwr_led_pin) != 0;
        bool hdd_raw = gpio_get_level(s_hdd_led_pin) != 0;

        if (pwr_raw || hdd_raw) {
            s_ever_seen_signal = true;
            s_pins_floating = false;
        } else if (++probe_div >= 50) {
            probe_div = 0;
            s_pins_floating = probe_atx_inputs_floating();
        }

        s_pwr_samples[s_sample_idx] = pwr_raw ? 1 : 0;
        s_sample_idx = (s_sample_idx + 1) % SAMPLE_WINDOW_SIZE;

        // Count transitions and high levels in window
        int high_count = 0;
        int transitions = 0;
        for (int i = 0; i < SAMPLE_WINDOW_SIZE; i++) {
            if (s_pwr_samples[i]) high_count++;
            int next = (i + 1) % SAMPLE_WINDOW_SIZE;
            if (s_pwr_samples[i] != s_pwr_samples[next]) {
                transitions++;
            }
        }

        atx_power_state_t new_state;
        const char *state_str;
        bool connected = true;

        if (transitions >= 4 && transitions <= 16 &&
            high_count >= (SAMPLE_WINDOW_SIZE * 0.2) &&
            high_count <= (SAMPLE_WINDOW_SIZE * 0.8)) {
            // Periodic square wave (1Hz to 4Hz with balanced duty cycle) -> ACPI S3 Sleep
            new_state = ATX_STATE_SLEEP;
            state_str = "sleep";
        } else if (high_count > (SAMPLE_WINDOW_SIZE * 0.8)) {
            new_state = ATX_STATE_ON;
            state_str = "on";
        } else if (high_count == 0 && ((s_pins_floating && !s_ever_seen_signal) || s_host_alive_hint)) {
            connected = false;
            new_state = ATX_STATE_DISCONNECTED;
            state_str = "disconnected";
        } else {
            new_state = ATX_STATE_OFF;
            state_str = "off";
        }

        int64_t now_us = esp_timer_get_time();
        portENTER_CRITICAL(&s_status_mux);
        if (s_status.power_state != ATX_STATE_ON && new_state == ATX_STATE_ON) {
            s_power_on_us = now_us;
        } else if (new_state == ATX_STATE_OFF || new_state == ATX_STATE_DISCONNECTED) {
            s_status.uptime_seconds = 0;
        }

        if (new_state == ATX_STATE_ON) {
            int64_t elapsed_us = now_us - s_power_on_us;
            s_status.uptime_seconds = elapsed_us > 0 ? (uint32_t)(elapsed_us / 1000000LL) : 0;
        }

        s_status.power_state = new_state;
        s_status.power_state_str = state_str;
        s_status.connected = connected;
        s_status.pwr_led = pwr_raw;
        s_status.hdd_led = hdd_raw;
        portEXIT_CRITICAL(&s_status_mux);

        vTaskDelay(pdMS_TO_TICKS(20)); // Sample every 20ms
    }
}

static esp_err_t trigger_pulse(gpio_num_t pin, uint32_t duration_ms)
{
    if (!s_atx_mutex) {
        return ESP_ERR_INVALID_STATE;
    }
    if (duration_ms == 0) {
        duration_ms = ATX_PULSE_SHORT_MS;
    } else if (duration_ms > ATX_PULSE_MAX_MS) {
        duration_ms = ATX_PULSE_MAX_MS;
    }

    if (xSemaphoreTake(s_atx_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    int64_t now_us = esp_timer_get_time();
    int64_t since_last_us = now_us - s_last_action_us;
    if (since_last_us >= 0 && since_last_us < 1000000LL) {
        // Enforce 1-second cooldown lockout
        uint32_t rem_ms = (uint32_t)((1000000LL - since_last_us + 999LL) / 1000LL);
        vTaskDelay(pdMS_TO_TICKS(rem_ms));
    }

    ESP_LOGI(TAG, "Triggering active pulse on GPIO %d for %u ms", pin, (unsigned int)duration_ms);
    gpio_set_level(pin, 1);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    gpio_set_level(pin, 0);

    s_last_action_us = esp_timer_get_time();
    xSemaphoreGive(s_atx_mutex);
    return ESP_OK;
}

esp_err_t atx_control_init(gpio_num_t pwr_pin, gpio_num_t rst_pin, gpio_num_t pwr_led_pin, gpio_num_t hdd_led_pin)
{
    if (s_atx_initialized) {
        return ESP_OK;
    }
    if (!GPIO_IS_VALID_OUTPUT_GPIO(pwr_pin) || !GPIO_IS_VALID_OUTPUT_GPIO(rst_pin) ||
        !GPIO_IS_VALID_GPIO(pwr_led_pin) || !GPIO_IS_VALID_GPIO(hdd_led_pin)) {
        ESP_LOGE(TAG, "Invalid ATX GPIO configuration: pwr=%d rst=%d pwr_led=%d hdd_led=%d",
                 pwr_pin, rst_pin, pwr_led_pin, hdd_led_pin);
        return ESP_ERR_INVALID_ARG;
    }

    s_pwr_pin = pwr_pin;
    s_rst_pin = rst_pin;
    s_pwr_led_pin = pwr_led_pin;
    s_hdd_led_pin = hdd_led_pin;

    ESP_LOGI(TAG, "Initializing ATX Control (PWR_SW: GPIO %d, RST_SW: GPIO %d, PWR_LED: GPIO %d, HDD_LED: GPIO %d)...",
             s_pwr_pin, s_rst_pin, s_pwr_led_pin, s_hdd_led_pin);

    if (!s_atx_mutex) {
        s_atx_mutex = xSemaphoreCreateMutex();
        if (!s_atx_mutex) return ESP_ERR_NO_MEM;
    }

    // Set level low before output configuration to prevent glitching
    gpio_set_level(s_pwr_pin, 0);
    gpio_set_level(s_rst_pin, 0);

    gpio_config_t out_conf = {
        .pin_bit_mask = (1ULL << s_pwr_pin) | (1ULL << s_rst_pin),
        .mode = GPIO_MODE_OUTPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&out_conf);
    if (err != ESP_OK) {
        return err;
    }

    gpio_config_t in_conf = {
        .pin_bit_mask = (1ULL << s_pwr_led_pin) | (1ULL << s_hdd_led_pin),
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    err = gpio_config(&in_conf);
    if (err != ESP_OK) {
        return err;
    }

    if (xTaskCreatePinnedToCore(atx_monitor_task, "atx_mon", 2048, NULL, 4, NULL, 0) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_atx_initialized = true;
    ESP_LOGI(TAG, "ATX subsystem initialized with safe pull-downs");
    return ESP_OK;
}

esp_err_t atx_power_click(void)
{
    return trigger_pulse(s_pwr_pin, ATX_PULSE_SHORT_MS);
}

esp_err_t atx_power_hold(void)
{
    return trigger_pulse(s_pwr_pin, ATX_PULSE_FORCE_MS);
}

void atx_set_host_alive_hint(bool host_alive)
{
    s_host_alive_hint = host_alive;
}

esp_err_t atx_power_on(void)
{
    atx_status_t stat = {
        .power_state = ATX_STATE_DISCONNECTED,
        .power_state_str = "disconnected",
    };
    (void)atx_get_status(&stat);
    if (stat.power_state == ATX_STATE_ON ||
        (stat.power_state == ATX_STATE_DISCONNECTED && s_host_alive_hint)) {
        ESP_LOGI(TAG, "Target motherboard is already ON; ignoring power on request");
        return ESP_OK;
    }
    return atx_power_click();
}

esp_err_t atx_power_off(void)
{
    atx_status_t stat = {
        .power_state = ATX_STATE_DISCONNECTED,
        .power_state_str = "disconnected",
    };
    (void)atx_get_status(&stat);
    if (stat.power_state == ATX_STATE_OFF ||
        stat.power_state == ATX_STATE_SLEEP ||
        (stat.power_state == ATX_STATE_DISCONNECTED && !s_host_alive_hint)) {
        ESP_LOGI(TAG, "Target motherboard is not in active ON state (%s); ignoring power off request",
                 stat.power_state_str ? stat.power_state_str : "unknown");
        return ESP_OK;
    }
    return atx_power_click();
}

esp_err_t atx_power_cycle(void)
{
    ESP_LOGI(TAG, "Executing ATX power cycle (5s hold -> 3s delay -> 500ms click)...");
    esp_err_t ret = atx_power_hold();
    if (ret != ESP_OK) return ret;
    vTaskDelay(pdMS_TO_TICKS(3000));
    return atx_power_click();
}

esp_err_t atx_reset_pulse(uint32_t duration_ms)
{
    if (duration_ms == 0) duration_ms = ATX_PULSE_RESET_MS;
    else if (duration_ms > ATX_PULSE_MAX_MS) duration_ms = ATX_PULSE_MAX_MS;
    return trigger_pulse(s_rst_pin, duration_ms);
}

esp_err_t atx_get_status(atx_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    portENTER_CRITICAL(&s_status_mux);
    *status = s_status;
    portEXIT_CRITICAL(&s_status_mux);
    if (!status->power_state_str) {
        status->power_state = ATX_STATE_DISCONNECTED;
        status->power_state_str = "disconnected";
    }
    return ESP_OK;
}
