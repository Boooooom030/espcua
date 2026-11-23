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
static atx_status_t s_status = {
    .power_state = ATX_STATE_DISCONNECTED,
    .power_state_str = "disconnected",
    .connected = false,
    .pwr_led = false,
    .hdd_led = false,
    .uptime_seconds = 0
};

static uint32_t s_power_on_time = 0;
static uint32_t s_last_action_time = 0;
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

        if (xSemaphoreTake(s_atx_mutex, pdMS_TO_TICKS(10)) == pdTRUE) {
            if (s_status.power_state != ATX_STATE_ON && new_state == ATX_STATE_ON) {
                s_power_on_time = (uint32_t)(esp_timer_get_time() / 1000000);
            } else if (new_state == ATX_STATE_OFF || new_state == ATX_STATE_DISCONNECTED) {
                s_status.uptime_seconds = 0;
            }

            if (new_state == ATX_STATE_ON) {
                s_status.uptime_seconds = (uint32_t)(esp_timer_get_time() / 1000000) - s_power_on_time;
            }

            s_status.power_state = new_state;
            s_status.power_state_str = state_str;
            s_status.connected = connected;
            s_status.pwr_led = pwr_raw;
            s_status.hdd_led = hdd_raw;
            xSemaphoreGive(s_atx_mutex);
        }

        vTaskDelay(pdMS_TO_TICKS(20)); // Sample every 20ms
    }
}

static esp_err_t trigger_pulse(gpio_num_t pin, uint32_t duration_ms)
{
    if (xSemaphoreTake(s_atx_mutex, pdMS_TO_TICKS(500)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    if ((now - s_last_action_time) < 1000) {
        // Enforce 1-second cooldown lockout
        vTaskDelay(pdMS_TO_TICKS(1000 - (now - s_last_action_time)));
    }

    ESP_LOGI(TAG, "Triggering active pulse on GPIO %d for %u ms", pin, (unsigned int)duration_ms);
    gpio_set_level(pin, 1);
    vTaskDelay(pdMS_TO_TICKS(duration_ms));
    gpio_set_level(pin, 0);

    s_last_action_time = (uint32_t)(esp_timer_get_time() / 1000);
    xSemaphoreGive(s_atx_mutex);
    return ESP_OK;
}

esp_err_t atx_control_init(gpio_num_t pwr_pin, gpio_num_t rst_pin, gpio_num_t pwr_led_pin, gpio_num_t hdd_led_pin)
{
    s_pwr_pin = pwr_pin;
    s_rst_pin = rst_pin;
    s_pwr_led_pin = pwr_led_pin;
    s_hdd_led_pin = hdd_led_pin;

    ESP_LOGI(TAG, "Initializing ATX Control (PWR_SW: GPIO %d, RST_SW: GPIO %d, PWR_LED: GPIO %d, HDD_LED: GPIO %d)...",
             s_pwr_pin, s_rst_pin, s_pwr_led_pin, s_hdd_led_pin);

    s_atx_mutex = xSemaphoreCreateMutex();
    if (!s_atx_mutex) return ESP_ERR_NO_MEM;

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
    ESP_ERROR_CHECK(gpio_config(&out_conf));

    gpio_config_t in_conf = {
        .pin_bit_mask = (1ULL << s_pwr_led_pin) | (1ULL << s_hdd_led_pin),
        .mode = GPIO_MODE_INPUT,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    ESP_ERROR_CHECK(gpio_config(&in_conf));

    xTaskCreatePinnedToCore(atx_monitor_task, "atx_mon", 2048, NULL, 4, NULL, 0);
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
    atx_status_t stat;
    atx_get_status(&stat);
    if (stat.power_state == ATX_STATE_ON ||
        (stat.power_state == ATX_STATE_DISCONNECTED && s_host_alive_hint)) {
        ESP_LOGI(TAG, "Target motherboard is already ON; ignoring power on request");
        return ESP_OK;
    }
    return atx_power_click();
}

esp_err_t atx_power_off(void)
{
    atx_status_t stat;
    atx_get_status(&stat);
    if (stat.power_state == ATX_STATE_OFF) {
        ESP_LOGI(TAG, "Target motherboard is already OFF; ignoring power off request");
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
    return trigger_pulse(s_rst_pin, duration_ms);
}

esp_err_t atx_get_status(atx_status_t *status)
{
    if (!status) return ESP_ERR_INVALID_ARG;
    if (xSemaphoreTake(s_atx_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        *status = s_status;
        xSemaphoreGive(s_atx_mutex);
        return ESP_OK;
    }
    return ESP_ERR_TIMEOUT;
}
