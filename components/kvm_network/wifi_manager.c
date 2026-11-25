#include "wifi_manager.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/inet.h"
#include "lwip/sockets.h"
#include "mdns.h"
#include "nvs.h"
#include "nvs_flash.h"

static const char *TAG = "WIFI_MGR";

#define WIFI_NVS_NAMESPACE          "kvm_wifi"
#define WIFI_NVS_KEY_VER            "ver"
#define WIFI_NVS_KEY_SEEDED         "seeded"
#define WIFI_NVS_KEY_PROFILES       "profiles"
#define WIFI_NVS_KEY_LAST_SSID      "last_ssid"
#define WIFI_NVS_KEY_DIRECT_AP      "direct_ap"
#define WIFI_NVS_SCHEMA_VERSION     1U

#define WIFI_BOOT_ROAM_TIMEOUT_MS   20000U
#define WIFI_SELF_HEAL_INTERVAL_MS  30000U
#define WIFI_CONNECT_TEST_MS        15000U
#define WIFI_POST_CONNECT_AP_HOLD_MS 4000U
#define WIFI_RESTORE_STA_MS         12000U

#define EVG_STA_GOT_IP              BIT0
#define EVG_STA_DISCONNECTED        BIT1
#define EVG_CMD_PENDING             BIT2
#define EVG_STA_STARTED             BIT3

typedef struct {
    char ssid[33];
    char password[65];
    uint8_t used;
    uint32_t order;
} wifi_nvs_profile_t;

typedef enum {
    WIFI_CMD_BOOT = 0,
    WIFI_CMD_CONNECT_TEST,
    WIFI_CMD_SET_DIRECT_AP,
    WIFI_CMD_START_AP_PORTAL,
} wifi_cmd_type_t;

typedef struct {
    wifi_cmd_type_t type;
    char ssid[33];
    char password[65];
    bool save_profile;
    bool enable;
} wifi_cmd_t;

static SemaphoreHandle_t s_state_mutex = NULL;
static SemaphoreHandle_t s_radio_mutex = NULL;
static EventGroupHandle_t s_wifi_evg = NULL;
static QueueHandle_t s_cmd_queue = NULL;
static TaskHandle_t s_worker_task = NULL;

static esp_netif_t *s_sta_netif = NULL;
static esp_netif_t *s_ap_netif = NULL;
static bool s_initialized = false;
static bool s_wifi_started = false;

static wifi_nvs_profile_t s_profiles[WIFI_MGR_MAX_PROFILES];
static uint32_t s_next_order = 1;
static char s_last_ssid[33] = "";
static bool s_direct_ap = false;
static bool s_manual_ap_portal = false;

static wifi_mgr_mode_t s_mode = WIFI_MGR_MODE_STA;
static bool s_sta_connected = false;
static char s_sta_ssid[33] = "";
static char s_sta_ip[16] = "";
static int8_t s_sta_rssi = 0;
static bool s_ap_active = false;
static atomic_bool s_ap_active_atomic = false;
static atomic_bool s_sta_connecting = false;
static char s_ap_ip[16] = "192.168.4.1";
static uint8_t s_ap_clients = 0;
static uint8_t s_last_disconnect_reason = 0;

static char s_test_state[16] = "idle";
static char s_test_ssid[33] = "";
static char s_last_error[96] = "";

/* Captive Portal UDP DNS responder state */
static atomic_bool s_dns_running = false;
static TaskHandle_t s_dns_task = NULL;
static SemaphoreHandle_t s_dns_done_sem = NULL;

static const char *mode_to_str(wifi_mgr_mode_t mode)
{
    switch (mode) {
    case WIFI_MGR_MODE_STA:
        return "sta";
    case WIFI_MGR_MODE_AP_PROVISIONING:
        return "ap_provisioning";
    case WIFI_MGR_MODE_AP_DIRECT:
        return "ap_direct";
    case WIFI_MGR_MODE_TESTING:
        return "testing";
    default:
        return "sta";
    }
}

static size_t count_used_profiles_locked(void)
{
    size_t count = 0;
    for (size_t i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
        if (s_profiles[i].used && s_profiles[i].ssid[0] != '\0') {
            count++;
        }
    }
    return count;
}

static int find_profile_idx_locked(const char *ssid)
{
    if (!ssid || ssid[0] == '\0') {
        return -1;
    }
    for (int i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
        if (s_profiles[i].used && strcmp(s_profiles[i].ssid, ssid) == 0) {
            return i;
        }
    }
    return -1;
}

static esp_err_t nvs_persist_locked(void)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(WIFI_NVS_NAMESPACE, NVS_READWRITE, &h);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to open NVS '%s': %s", WIFI_NVS_NAMESPACE, esp_err_to_name(err));
        return err;
    }

    (void)nvs_set_u8(h, WIFI_NVS_KEY_VER, WIFI_NVS_SCHEMA_VERSION);
    (void)nvs_set_u8(h, WIFI_NVS_KEY_SEEDED, 1U);
    (void)nvs_set_u8(h, WIFI_NVS_KEY_DIRECT_AP, s_direct_ap ? 1U : 0U);
    (void)nvs_set_str(h, WIFI_NVS_KEY_LAST_SSID, s_last_ssid);
    err = nvs_set_blob(h, WIFI_NVS_KEY_PROFILES, s_profiles, sizeof(s_profiles));
    if (err == ESP_OK) {
        err = nvs_commit(h);
    }
    nvs_close(h);
    return err;
}

static void upsert_profile_locked(const char *ssid, const char *password)
{
    const char *pw = password ? password : "";
    int idx = find_profile_idx_locked(ssid);
    if (idx < 0) {
        for (int i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
            if (!s_profiles[i].used) {
                idx = i;
                break;
            }
        }
    }
    if (idx < 0) {
        /* Evict oldest (smallest order) profile */
        idx = 0;
        uint32_t oldest_order = s_profiles[0].order;
        for (int i = 1; i < WIFI_MGR_MAX_PROFILES; ++i) {
            if (s_profiles[i].order < oldest_order) {
                oldest_order = s_profiles[i].order;
                idx = i;
            }
        }
        ESP_LOGI(TAG, "Profile table full; evicting oldest SSID '%s'", s_profiles[idx].ssid);
    }

    memset(&s_profiles[idx], 0, sizeof(s_profiles[idx]));
    snprintf(s_profiles[idx].ssid, sizeof(s_profiles[idx].ssid), "%s", ssid);
    snprintf(s_profiles[idx].password, sizeof(s_profiles[idx].password), "%s", pw);
    s_profiles[idx].used = 1U;
    s_profiles[idx].order = ++s_next_order;
}

static void nvs_load_or_seed_locked(void)
{
    memset(s_profiles, 0, sizeof(s_profiles));
    s_last_ssid[0] = '\0';
    s_direct_ap = false;
    s_next_order = 1;

    uint8_t seeded = 0;
    nvs_handle_t h;
    if (nvs_open(WIFI_NVS_NAMESPACE, NVS_READONLY, &h) == ESP_OK) {
        uint8_t ver = 0;
        (void)nvs_get_u8(h, WIFI_NVS_KEY_VER, &ver);
        (void)nvs_get_u8(h, WIFI_NVS_KEY_SEEDED, &seeded);

        uint8_t direct = 0;
        if (nvs_get_u8(h, WIFI_NVS_KEY_DIRECT_AP, &direct) == ESP_OK) {
            s_direct_ap = (direct != 0);
        }

        size_t str_len = sizeof(s_last_ssid);
        if (nvs_get_str(h, WIFI_NVS_KEY_LAST_SSID, s_last_ssid, &str_len) != ESP_OK) {
            s_last_ssid[0] = '\0';
        }

        if (ver == WIFI_NVS_SCHEMA_VERSION) {
            size_t blob_len = sizeof(s_profiles);
            if (nvs_get_blob(h, WIFI_NVS_KEY_PROFILES, s_profiles, &blob_len) == ESP_OK &&
                blob_len == sizeof(s_profiles)) {
                for (size_t i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
                    s_profiles[i].ssid[sizeof(s_profiles[i].ssid) - 1] = '\0';
                    s_profiles[i].password[sizeof(s_profiles[i].password) - 1] = '\0';
                    if (s_profiles[i].used && s_profiles[i].order >= s_next_order) {
                        s_next_order = s_profiles[i].order + 1;
                    }
                }
            } else {
                memset(s_profiles, 0, sizeof(s_profiles));
            }
        }
        nvs_close(h);
    }

    if (count_used_profiles_locked() == 0 && !seeded) {
        const char *def_ssid = CONFIG_KVM_WIFI_SSID;
        const char *def_pass = CONFIG_KVM_WIFI_PASSWORD;
        size_t ssid_len = strlen(def_ssid);
        size_t pass_len = strlen(def_pass);

        if (ssid_len > 0 && ssid_len <= 32 && pass_len <= 64 &&
            strcmp(def_ssid, "myssid") != 0) {
            upsert_profile_locked(def_ssid, def_pass);
            snprintf(s_last_ssid, sizeof(s_last_ssid), "%s", def_ssid);
            (void)nvs_persist_locked();
            ESP_LOGI(TAG, "Seeded initial Wi-Fi profile #0 ('%s') from Kconfig into NVS", def_ssid);
        } else {
            (void)nvs_persist_locked();
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Captive Portal UDP DNS Responder (strictly bound to 192.168.4.1:53)        */
/* -------------------------------------------------------------------------- */

static void captive_dns_task_fn(void *arg)
{
    (void)arg;
    int sock = -1;

    for (int attempt = 0; attempt < 6 && atomic_load(&s_dns_running); ++attempt) {
        sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
        if (sock < 0) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        int reuse = 1;
        (void)setsockopt(sock, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));

        struct timeval tv = {
            .tv_sec = 0,
            .tv_usec = 250000,
        };
        (void)setsockopt(sock, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

        struct sockaddr_in addr;
        memset(&addr, 0, sizeof(addr));
        addr.sin_family = AF_INET;
        addr.sin_port = htons(53);
        addr.sin_addr.s_addr = htonl(0xC0A80401UL); /* 192.168.4.1 */

        if (bind(sock, (struct sockaddr *)&addr, sizeof(addr)) == 0) {
            break;
        }
        close(sock);
        sock = -1;
        vTaskDelay(pdMS_TO_TICKS(60));
    }

    if (sock < 0) {
        ESP_LOGW(TAG, "Captive DNS server could not bind to 192.168.4.1:53");
        atomic_store(&s_dns_running, false);
        s_dns_task = NULL;
        xSemaphoreGive(s_dns_done_sem);
        vTaskDelete(NULL);
        return;
    }

    ESP_LOGI(TAG, "Captive Portal DNS responder active on 192.168.4.1:53");

    uint8_t rx[512];
    uint8_t tx[512];

    while (atomic_load(&s_dns_running)) {
        struct sockaddr_in client_addr;
        socklen_t addr_len = sizeof(client_addr);
        ssize_t n = recvfrom(sock, rx, sizeof(rx), 0, (struct sockaddr *)&client_addr, &addr_len);
        if (n < 12) {
            continue;
        }

        uint16_t flags = ((uint16_t)rx[2] << 8) | (uint16_t)rx[3];
        /* Must be a standard DNS query (QR == 0, OPCODE == 0) */
        if ((flags & 0xF800U) != 0) {
            continue;
        }
        uint16_t qdcount = ((uint16_t)rx[4] << 8) | (uint16_t)rx[5];
        if (qdcount == 0) {
            continue;
        }

        /* Strictly validate first question QNAME bounds */
        size_t pos = 12;
        size_t labels = 0;
        bool valid = true;
        while (true) {
            if (pos >= (size_t)n) {
                valid = false;
                break;
            }
            uint8_t lab = rx[pos];
            if (lab == 0) {
                pos += 1;
                break;
            }
            /* Reject pointers / extended label types (>63) in Question #1 */
            if ((lab & 0xC0U) != 0 || pos + 1U + (size_t)lab >= (size_t)n) {
                valid = false;
                break;
            }
            pos += 1U + (size_t)lab;
            if (++labels > 127U) {
                valid = false;
                break;
            }
        }

        if (!valid || pos + 4U > (size_t)n) {
            continue;
        }

        size_t qend = pos + 4U;
        if (qend > sizeof(tx) - 16U) {
            continue;
        }

        uint16_t qtype = ((uint16_t)rx[pos] << 8) | (uint16_t)rx[pos + 1U];
        uint16_t qclass = ((uint16_t)rx[pos + 2U] << 8) | (uint16_t)rx[pos + 3U];

        /* Build DNS response header + echo Question #1 */
        tx[0] = rx[0];
        tx[1] = rx[1];
        tx[2] = (uint8_t)(0x84U | (rx[2] & 0x01U)); /* QR=1, AA=1, copy RD */
        tx[3] = 0x80U;                              /* RA=1, RCODE=0 */
        tx[4] = 0x00U;
        tx[5] = 0x01U; /* QDCOUNT = 1 */
        tx[8] = 0x00U;
        tx[9] = 0x00U; /* NSCOUNT = 0 */
        tx[10] = 0x00U;
        tx[11] = 0x00U; /* ARCOUNT = 0 */
        memcpy(&tx[12], &rx[12], qend - 12U);

        size_t tx_len = qend;
        if ((qtype == 1U || qtype == 255U) && (qclass == 1U || qclass == 255U)) {
            tx[6] = 0x00U;
            tx[7] = 0x01U; /* ANCOUNT = 1 */

            static const uint8_t k_ans_a_rr[16] = {
                0xC0, 0x0C,             /* Name pointer to offset 12 */
                0x00, 0x01,             /* Type A */
                0x00, 0x01,             /* Class IN */
                0x00, 0x00, 0x00, 0x1E, /* TTL = 30s */
                0x00, 0x04,             /* RDLENGTH = 4 */
                192,  168,  4,    1     /* 192.168.4.1 */
            };
            memcpy(&tx[qend], k_ans_a_rr, sizeof(k_ans_a_rr));
            tx_len += sizeof(k_ans_a_rr);
        } else {
            tx[6] = 0x00U;
            tx[7] = 0x00U; /* ANCOUNT = 0 (NODATA for AAAA, etc.) */
        }

        (void)sendto(sock, tx, tx_len, 0, (struct sockaddr *)&client_addr, addr_len);
    }

    close(sock);
    ESP_LOGI(TAG, "Captive Portal DNS responder stopped");
    s_dns_task = NULL;
    xSemaphoreGive(s_dns_done_sem);
    vTaskDelete(NULL);
}

static void captive_dns_start(void)
{
    if (atomic_load(&s_dns_running) || s_dns_task != NULL) {
        return;
    }
    xSemaphoreTake(s_dns_done_sem, 0);
    atomic_store(&s_dns_running, true);
    if (xTaskCreate(captive_dns_task_fn, "captive_dns", 4096, NULL, 3, &s_dns_task) != pdPASS) {
        atomic_store(&s_dns_running, false);
        s_dns_task = NULL;
        ESP_LOGE(TAG, "Failed to spawn captive_dns task");
    }
}

static void captive_dns_stop(void)
{
    if (!atomic_load(&s_dns_running) && s_dns_task == NULL) {
        return;
    }
    atomic_store(&s_dns_running, false);
    (void)xSemaphoreTake(s_dns_done_sem, pdMS_TO_TICKS(800));
}

/* -------------------------------------------------------------------------- */
/* Event Handlers                                                             */
/* -------------------------------------------------------------------------- */

static void wifi_event_handler(void *arg, esp_event_base_t event_base,
                               int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START) {
            xEventGroupSetBits(s_wifi_evg, EVG_STA_STARTED);
        } else if (event_id == WIFI_EVENT_STA_CONNECTED) {
            const wifi_event_sta_connected_t *ev = (const wifi_event_sta_connected_t *)event_data;
            atomic_store(&s_sta_connecting, false);
            if (ev && xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                size_t len = ev->ssid_len <= 32 ? ev->ssid_len : 32;
                memcpy(s_sta_ssid, ev->ssid, len);
                s_sta_ssid[len] = '\0';
                xSemaphoreGive(s_state_mutex);
            }
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            const wifi_event_sta_disconnected_t *ev = (const wifi_event_sta_disconnected_t *)event_data;
            uint8_t reason = ev ? ev->reason : 0;
            atomic_store(&s_sta_connecting, false);
            if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                s_sta_connected = false;
                s_sta_ip[0] = '\0';
                s_sta_rssi = 0;
                s_last_disconnect_reason = reason;
                xSemaphoreGive(s_state_mutex);
            }
            xEventGroupSetBits(s_wifi_evg, EVG_STA_DISCONNECTED);
        } else if (event_id == WIFI_EVENT_AP_STACONNECTED) {
            if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                if (s_ap_clients < 255) {
                    s_ap_clients++;
                }
                xSemaphoreGive(s_state_mutex);
            }
            ESP_LOGI(TAG, "Client joined SoftAP '%s' (clients=%u)", WIFI_MGR_AP_SSID, (unsigned)s_ap_clients);
        } else if (event_id == WIFI_EVENT_AP_STADISCONNECTED) {
            if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                if (s_ap_clients > 0) {
                    s_ap_clients--;
                }
                xSemaphoreGive(s_state_mutex);
            }
            ESP_LOGI(TAG, "Client left SoftAP '%s' (clients=%u)", WIFI_MGR_AP_SSID, (unsigned)s_ap_clients);
        }
    } else if (event_base == IP_EVENT) {
        if (event_id == IP_EVENT_STA_GOT_IP) {
            const ip_event_got_ip_t *ev = (const ip_event_got_ip_t *)event_data;
            atomic_store(&s_sta_connecting, false);
            if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                s_sta_connected = true;
                if (ev) {
                    snprintf(s_sta_ip, sizeof(s_sta_ip), IPSTR, IP2STR(&ev->ip_info.ip));
                }
                xSemaphoreGive(s_state_mutex);
            }
            ESP_LOGI(TAG, "STA Got IPv4: %s (SSID: '%s')", s_sta_ip, s_sta_ssid);
            xEventGroupSetBits(s_wifi_evg, EVG_STA_GOT_IP);
        } else if (event_id == IP_EVENT_STA_LOST_IP) {
            if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(500)) == pdTRUE) {
                s_sta_connected = false;
                s_sta_ip[0] = '\0';
                xSemaphoreGive(s_state_mutex);
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* Radio Mode, Scan & STA Connection Helpers                                  */
/* -------------------------------------------------------------------------- */

static void refresh_sta_rssi_if_connected(void)
{
    if (!s_sta_connected) {
        return;
    }
    if (xSemaphoreTake(s_radio_mutex, pdMS_TO_TICKS(50)) != pdTRUE) {
        return;
    }
    wifi_ap_record_t ap_info;
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK) {
        if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_sta_rssi = ap_info.rssi;
            if (ap_info.ssid[0] != '\0') {
                snprintf(s_sta_ssid, sizeof(s_sta_ssid), "%s", (const char *)ap_info.ssid);
            }
            xSemaphoreGive(s_state_mutex);
        }
    }
    xSemaphoreGive(s_radio_mutex);
}

static esp_err_t set_radio_ap_state(bool enable_ap, bool enable_captive_dns, wifi_mgr_mode_t new_mode)
{
    if (!enable_ap) {
        captive_dns_stop();
    }

    xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
    esp_err_t err = ESP_OK;

    if (enable_ap) {
        if (!s_ap_active) {
            wifi_config_t ap_cfg;
            memset(&ap_cfg, 0, sizeof(ap_cfg));
            size_t ap_ssid_len = strlen(WIFI_MGR_AP_SSID);
            memcpy(ap_cfg.ap.ssid, WIFI_MGR_AP_SSID, ap_ssid_len);
            ap_cfg.ap.ssid_len = (uint8_t)ap_ssid_len;
            ap_cfg.ap.password[0] = '\0';
            ap_cfg.ap.channel = 1;
            ap_cfg.ap.authmode = WIFI_AUTH_OPEN;
            ap_cfg.ap.max_connection = 4;
            ap_cfg.ap.pmf_cfg.required = false;

            err = esp_wifi_set_mode(WIFI_MODE_APSTA);
            if (err == ESP_OK) {
                err = esp_wifi_set_config(WIFI_IF_AP, &ap_cfg);
            }
            if (err == ESP_OK && !s_wifi_started) {
                err = esp_wifi_start();
                if (err == ESP_OK) {
                    s_wifi_started = true;
                    (void)xEventGroupWaitBits(s_wifi_evg, EVG_STA_STARTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1500));
                    vTaskDelay(pdMS_TO_TICKS(300));
                }
            }
            (void)esp_wifi_set_ps(WIFI_PS_NONE);

            esp_netif_ip_info_t ip_info;
            char ap_ip_buf[16] = "192.168.4.1";
            if (s_ap_netif && esp_netif_get_ip_info(s_ap_netif, &ip_info) == ESP_OK && ip_info.ip.addr != 0) {
                snprintf(ap_ip_buf, sizeof(ap_ip_buf), IPSTR, IP2STR(&ip_info.ip));
            }

            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_ap_active = (err == ESP_OK);
            atomic_store(&s_ap_active_atomic, s_ap_active);
            snprintf(s_ap_ip, sizeof(s_ap_ip), "%s", ap_ip_buf);
            s_mode = new_mode;
            xSemaphoreGive(s_state_mutex);

            if (err == ESP_OK) {
                ESP_LOGI(TAG, "SoftAP '%s' enabled at %s (mode=%s)",
                         WIFI_MGR_AP_SSID, ap_ip_buf, mode_to_str(new_mode));
            }
        } else {
            (void)esp_wifi_set_ps(WIFI_PS_NONE);
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            s_mode = new_mode;
            xSemaphoreGive(s_state_mutex);
        }
    } else {
        wifi_mode_t cur_mode = WIFI_MODE_NULL;
        (void)esp_wifi_get_mode(&cur_mode);
        if (cur_mode != WIFI_MODE_STA) {
            err = esp_wifi_set_mode(WIFI_MODE_STA);
        }
        if (err == ESP_OK && !s_wifi_started) {
            err = esp_wifi_start();
            if (err == ESP_OK) {
                s_wifi_started = true;
                (void)xEventGroupWaitBits(s_wifi_evg, EVG_STA_STARTED, pdFALSE, pdFALSE, pdMS_TO_TICKS(1500));
                vTaskDelay(pdMS_TO_TICKS(300));
            }
        }
        (void)esp_wifi_set_ps(WIFI_PS_NONE);

        bool was_active = s_ap_active;
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        s_ap_active = false;
        s_ap_clients = 0;
        atomic_store(&s_ap_active_atomic, false);
        s_mode = new_mode;
        xSemaphoreGive(s_state_mutex);

        if (was_active) {
            ESP_LOGI(TAG, "SoftAP '%s' stopped; switched to pure STA mode", WIFI_MGR_AP_SSID);
        }
    }

    xSemaphoreGive(s_radio_mutex);

    if (enable_ap) {
        if (enable_captive_dns) {
            captive_dns_start();
        } else {
            captive_dns_stop();
        }
    }
    return err;
}

static int cmp_scan_ap_rssi_desc(const void *a, const void *b)
{
    const wifi_mgr_scan_ap_t *pa = (const wifi_mgr_scan_ap_t *)a;
    const wifi_mgr_scan_ap_t *pb = (const wifi_mgr_scan_ap_t *)b;
    if (pa->rssi > pb->rssi) {
        return -1;
    }
    if (pa->rssi < pb->rssi) {
        return 1;
    }
    return strcmp(pa->ssid, pb->ssid);
}

static esp_err_t perform_scan_internal(wifi_mgr_scan_ap_t *out_aps, size_t max_aps, size_t *out_count, bool allow_cancel_connect)
{
    if (out_count) {
        *out_count = 0;
    }
    if (!out_aps || max_aps == 0) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_radio_mutex, portMAX_DELAY);

    if (!s_wifi_started) {
        (void)esp_wifi_set_mode(WIFI_MODE_STA);
        if (esp_wifi_start() == ESP_OK) {
            s_wifi_started = true;
        }
        (void)esp_wifi_set_ps(WIFI_PS_NONE);
    }

    if (allow_cancel_connect && !s_sta_connected && atomic_load(&s_sta_connecting)) {
        (void)esp_wifi_disconnect();
        atomic_store(&s_sta_connecting, false);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    wifi_scan_config_t scan_cfg;
    memset(&scan_cfg, 0, sizeof(scan_cfg));
    scan_cfg.show_hidden = false;
    scan_cfg.scan_type = WIFI_SCAN_TYPE_ACTIVE;

    esp_err_t err = esp_wifi_scan_start(&scan_cfg, true);
    if (err == ESP_ERR_WIFI_STATE && allow_cancel_connect && !s_sta_connected) {
        (void)esp_wifi_disconnect();
        atomic_store(&s_sta_connecting, false);
        vTaskDelay(pdMS_TO_TICKS(60));
        err = esp_wifi_scan_start(&scan_cfg, true);
    }

    uint16_t ap_num = 0;
    if (err == ESP_OK) {
        err = esp_wifi_scan_get_ap_num(&ap_num);
    }

    wifi_ap_record_t *records = NULL;
    if (err == ESP_OK && ap_num > 0) {
        if (ap_num > 64) {
            ap_num = 64;
        }
        records = (wifi_ap_record_t *)calloc(ap_num, sizeof(wifi_ap_record_t));
        if (!records) {
            (void)esp_wifi_clear_ap_list();
            err = ESP_ERR_NO_MEM;
        } else {
            err = esp_wifi_scan_get_ap_records(&ap_num, records);
        }
    } else if (err == ESP_OK) {
        (void)esp_wifi_clear_ap_list();
    }

    xSemaphoreGive(s_radio_mutex);

    if (err != ESP_OK) {
        free(records);
        return err;
    }

    /* Deduplicate non-empty SSIDs keeping strongest RSSI */
    size_t unique_cap = max_aps < WIFI_MGR_MAX_SCAN_APS ? WIFI_MGR_MAX_SCAN_APS : max_aps;
    wifi_mgr_scan_ap_t *unique = (wifi_mgr_scan_ap_t *)calloc(unique_cap, sizeof(wifi_mgr_scan_ap_t));
    if (!unique) {
        free(records);
        return ESP_ERR_NO_MEM;
    }

    size_t unique_cnt = 0;
    for (uint16_t i = 0; i < ap_num; ++i) {
        char ssid_buf[33];
        memcpy(ssid_buf, records[i].ssid, 32);
        ssid_buf[32] = '\0';
        if (ssid_buf[0] == '\0' || strcmp(ssid_buf, WIFI_MGR_AP_SSID) == 0) {
            continue;
        }

        bool found = false;
        for (size_t j = 0; j < unique_cnt; ++j) {
            if (strcmp(unique[j].ssid, ssid_buf) == 0) {
                found = true;
                if (records[i].rssi > unique[j].rssi) {
                    unique[j].rssi = records[i].rssi;
                    unique[j].channel = records[i].primary;
                    unique[j].authmode = (uint8_t)records[i].authmode;
                    unique[j].open = (records[i].authmode == WIFI_AUTH_OPEN);
                }
                break;
            }
        }
        if (!found) {
            if (unique_cnt < unique_cap) {
                snprintf(unique[unique_cnt].ssid, sizeof(unique[unique_cnt].ssid), "%s", ssid_buf);
                unique[unique_cnt].rssi = records[i].rssi;
                unique[unique_cnt].channel = records[i].primary;
                unique[unique_cnt].authmode = (uint8_t)records[i].authmode;
                unique[unique_cnt].open = (records[i].authmode == WIFI_AUTH_OPEN);
                unique_cnt++;
            } else {
                /* Replace weakest entry if stronger */
                size_t weakest = 0;
                for (size_t j = 1; j < unique_cnt; ++j) {
                    if (unique[j].rssi < unique[weakest].rssi) {
                        weakest = j;
                    }
                }
                if (records[i].rssi > unique[weakest].rssi) {
                    snprintf(unique[weakest].ssid, sizeof(unique[weakest].ssid), "%s", ssid_buf);
                    unique[weakest].rssi = records[i].rssi;
                    unique[weakest].channel = records[i].primary;
                    unique[weakest].authmode = (uint8_t)records[i].authmode;
                    unique[weakest].open = (records[i].authmode == WIFI_AUTH_OPEN);
                }
            }
        }
    }
    free(records);

    if (unique_cnt > 1) {
        qsort(unique, unique_cnt, sizeof(wifi_mgr_scan_ap_t), cmp_scan_ap_rssi_desc);
    }

    size_t copy_cnt = unique_cnt < max_aps ? unique_cnt : max_aps;
    if (copy_cnt > 0) {
        memcpy(out_aps, unique, copy_cnt * sizeof(wifi_mgr_scan_ap_t));
    }
    free(unique);

    if (out_count) {
        *out_count = copy_cnt;
    }
    return ESP_OK;
}

static bool is_auth_failure_reason(uint8_t reason)
{
    switch (reason) {
    case WIFI_REASON_AUTH_EXPIRE:
    case WIFI_REASON_AUTH_LEAVE:
    case WIFI_REASON_MIC_FAILURE:
    case WIFI_REASON_4WAY_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_GROUP_KEY_UPDATE_TIMEOUT:
    case WIFI_REASON_802_1X_AUTH_FAILED:
    case WIFI_REASON_AUTH_FAIL:
    case WIFI_REASON_ASSOC_FAIL:
    case WIFI_REASON_HANDSHAKE_TIMEOUT:
    case WIFI_REASON_CONNECTION_FAIL:
    case WIFI_REASON_NO_AP_FOUND_W_COMPATIBLE_SECURITY:
    case WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD:
        return true;
    default:
        return false;
    }
}

static esp_err_t try_connect_sta_once(const char *ssid, const char *password,
                                      uint8_t channel_hint,
                                      uint32_t timeout_ms, int max_attempts,
                                      uint8_t *out_reason)
{
    if (out_reason) {
        *out_reason = 0;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    const char *pw = password ? password : "";
    ESP_LOGI(TAG, "Attempting STA connect to '%s' (ch=%u, timeout=%ums)...",
             ssid, (unsigned)channel_hint, (unsigned)timeout_ms);

    xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
    if (s_sta_connected || atomic_load(&s_sta_connecting)) {
        (void)esp_wifi_disconnect();
        atomic_store(&s_sta_connecting, false);
        vTaskDelay(pdMS_TO_TICKS(50));
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_sta_connected = false;
    s_sta_ip[0] = '\0';
    s_sta_rssi = 0;
    s_last_disconnect_reason = 0;
    snprintf(s_sta_ssid, sizeof(s_sta_ssid), "%s", ssid);
    xSemaphoreGive(s_state_mutex);

    xEventGroupClearBits(s_wifi_evg, EVG_STA_GOT_IP | EVG_STA_DISCONNECTED);

    wifi_config_t sta_cfg;
    memset(&sta_cfg, 0, sizeof(sta_cfg));
    size_t ssid_len = strlen(ssid);
    if (ssid_len > 32) {
        ssid_len = 32;
    }
    memcpy(sta_cfg.sta.ssid, ssid, ssid_len);

    size_t pw_len = strlen(pw);
    if (pw_len > 64) {
        pw_len = 64;
    }
    memcpy(sta_cfg.sta.password, pw, pw_len);

    sta_cfg.sta.scan_method = WIFI_FAST_SCAN;
    sta_cfg.sta.channel = channel_hint;
    sta_cfg.sta.threshold.authmode = (pw_len == 0) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;

    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
    if (err == ESP_OK) {
        atomic_store(&s_sta_connecting, true);
        err = esp_wifi_connect();
        if (err != ESP_OK) {
            atomic_store(&s_sta_connecting, false);
        }
    }
    xSemaphoreGive(s_radio_mutex);

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_wifi_connect('%s') failed immediately: %s", ssid, esp_err_to_name(err));
        return err;
    }

    int attempts = 1;
    int64_t deadline_us = esp_timer_get_time() + (int64_t)timeout_ms * 1000LL;

    while (esp_timer_get_time() < deadline_us) {
        if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
            /* Preempted by a newer user command */
            xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
            (void)esp_wifi_disconnect();
            atomic_store(&s_sta_connecting, false);
            xSemaphoreGive(s_radio_mutex);
            return ESP_ERR_INVALID_STATE;
        }

        EventBits_t bits = xEventGroupWaitBits(
            s_wifi_evg,
            EVG_STA_GOT_IP | EVG_STA_DISCONNECTED | EVG_CMD_PENDING,
            pdTRUE, pdFALSE, pdMS_TO_TICKS(250));

        if ((bits & EVG_STA_GOT_IP) != 0 || s_sta_connected) {
            xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
            (void)esp_wifi_set_ps(WIFI_PS_NONE);
            xSemaphoreGive(s_radio_mutex);
            refresh_sta_rssi_if_connected();
            return ESP_OK;
        }

        if ((bits & EVG_STA_DISCONNECTED) != 0) {
            uint8_t reason = s_last_disconnect_reason;
            if (out_reason) {
                *out_reason = reason;
            }
            ESP_LOGW(TAG, "STA disconnected from '%s' (reason=%u, attempt=%d/%d)",
                     ssid, (unsigned)reason, attempts, max_attempts);

            if (attempts >= max_attempts) {
                return (reason == WIFI_REASON_NO_AP_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
            }

            int64_t rem_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
            if (rem_ms < 1500) {
                return (reason == WIFI_REASON_NO_AP_FOUND) ? ESP_ERR_NOT_FOUND : ESP_FAIL;
            }

            vTaskDelay(pdMS_TO_TICKS(300));
            if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
                return ESP_ERR_INVALID_STATE;
            }

            xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
            /* Clear channel hint and relax WPA threshold if needed on retry */
            if (sta_cfg.sta.channel != 0 ||
                (pw_len > 0 && reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD)) {
                sta_cfg.sta.channel = 0;
                if (pw_len > 0 && reason == WIFI_REASON_NO_AP_FOUND_IN_AUTHMODE_THRESHOLD) {
                    sta_cfg.sta.threshold.authmode = WIFI_AUTH_WPA_PSK;
                }
                (void)esp_wifi_set_config(WIFI_IF_STA, &sta_cfg);
            }
            xEventGroupClearBits(s_wifi_evg, EVG_STA_GOT_IP | EVG_STA_DISCONNECTED);
            atomic_store(&s_sta_connecting, true);
            esp_err_t rc = esp_wifi_connect();
            if (rc != ESP_OK) {
                atomic_store(&s_sta_connecting, false);
            }
            xSemaphoreGive(s_radio_mutex);
            if (rc != ESP_OK) {
                return rc;
            }
            attempts++;
        }
    }

    /* Timed out waiting for association or DHCP IP */
    ESP_LOGW(TAG, "STA connect to '%s' timed out after %ums", ssid, (unsigned)timeout_ms);
    xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
    (void)esp_wifi_disconnect();
    atomic_store(&s_sta_connecting, false);
    xSemaphoreGive(s_radio_mutex);

    if (out_reason && *out_reason == 0) {
        *out_reason = s_last_disconnect_reason;
    }
    return ESP_ERR_TIMEOUT;
}

static void mark_profile_connected_locked(const char *ssid)
{
    snprintf(s_last_ssid, sizeof(s_last_ssid), "%s", ssid);
    int idx = find_profile_idx_locked(ssid);
    if (idx >= 0) {
        s_profiles[idx].order = ++s_next_order;
    }
    (void)nvs_persist_locked();
}

static int cmp_profile_order_desc(const void *a, const void *b)
{
    const wifi_nvs_profile_t *pa = (const wifi_nvs_profile_t *)a;
    const wifi_nvs_profile_t *pb = (const wifi_nvs_profile_t *)b;
    if (pa->used != pb->used) {
        return pa->used ? -1 : 1;
    }
    if (pa->order > pb->order) {
        return -1;
    }
    if (pa->order < pb->order) {
        return 1;
    }
    return 0;
}

static size_t snapshot_profiles_ordered(wifi_nvs_profile_t out_list[WIFI_MGR_MAX_PROFILES], char out_last[33])
{
    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    memcpy(out_list, s_profiles, sizeof(s_profiles));
    snprintf(out_last, 33, "%s", s_last_ssid);
    xSemaphoreGive(s_state_mutex);

    qsort(out_list, WIFI_MGR_MAX_PROFILES, sizeof(wifi_nvs_profile_t), cmp_profile_order_desc);
    size_t cnt = 0;
    for (size_t i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
        if (out_list[i].used && out_list[i].ssid[0] != '\0') {
            cnt++;
        }
    }
    return cnt;
}

/* Try saved profiles within budget_ms: preferred last_ssid first, then scan + best RSSI */
static esp_err_t roam_saved_profiles(uint32_t budget_ms)
{
    wifi_nvs_profile_t profs[WIFI_MGR_MAX_PROFILES];
    char last_ssid[33];
    size_t prof_cnt = snapshot_profiles_ordered(profs, last_ssid);
    if (prof_cnt == 0) {
        return ESP_ERR_NOT_FOUND;
    }

    int64_t deadline_us = esp_timer_get_time() + (int64_t)budget_ms * 1000LL;

    /* 1. Try last_ssid (or top MRU profile #0) directly first for fast boot */
    int first_idx = 0;
    if (last_ssid[0] != '\0') {
        for (size_t i = 0; i < prof_cnt; ++i) {
            if (strcmp(profs[i].ssid, last_ssid) == 0) {
                first_idx = (int)i;
                break;
            }
        }
    }

    uint32_t cap_ms = (prof_cnt == 1) ? 13000U : 9500U;
    uint32_t first_timeout = budget_ms < cap_ms ? budget_ms : cap_ms;
    uint8_t reason = 0;
    esp_err_t err = try_connect_sta_once(
        profs[first_idx].ssid,
        profs[first_idx].password,
        0,
        first_timeout,
        (prof_cnt == 1) ? 2 : 1,
        &reason);

    if (err == ESP_OK) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        mark_profile_connected_locked(profs[first_idx].ssid);
        xSemaphoreGive(s_state_mutex);
        return ESP_OK;
    }
    if (err == ESP_ERR_INVALID_STATE) {
        return err;
    }

    /* 2. While budget remains, scan nearby APs and try matching saved profiles by best RSSI */
    while (esp_timer_get_time() + 1800000LL < deadline_us) {
        if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
            return ESP_ERR_INVALID_STATE;
        }

        prof_cnt = snapshot_profiles_ordered(profs, last_ssid);
        if (prof_cnt == 0) {
            return ESP_ERR_NOT_FOUND;
        }

        wifi_mgr_scan_ap_t *scan_aps = (wifi_mgr_scan_ap_t *)calloc(WIFI_MGR_MAX_SCAN_APS, sizeof(wifi_mgr_scan_ap_t));
        size_t scan_cnt = 0;
        if (scan_aps) {
            (void)perform_scan_internal(scan_aps, WIFI_MGR_MAX_SCAN_APS, &scan_cnt, true);
        }

        bool tried_any = false;
        /* Scan results are already sorted by RSSI descending */
        for (size_t s = 0; s < scan_cnt; ++s) {
            if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
                free(scan_aps);
                return ESP_ERR_INVALID_STATE;
            }
            for (size_t p = 0; p < prof_cnt; ++p) {
                if (strcmp(scan_aps[s].ssid, profs[p].ssid) == 0) {
                    int64_t rem_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
                    if (rem_ms < 1500) {
                        break;
                    }
                    uint32_t t_ms = rem_ms > 8500 ? 8500U : (uint32_t)rem_ms;
                    tried_any = true;
                    err = try_connect_sta_once(profs[p].ssid, profs[p].password,
                                               scan_aps[s].channel, t_ms, 1, &reason);
                    if (err == ESP_OK) {
                        free(scan_aps);
                        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                        mark_profile_connected_locked(profs[p].ssid);
                        xSemaphoreGive(s_state_mutex);
                        return ESP_OK;
                    }
                    if (err == ESP_ERR_INVALID_STATE) {
                        free(scan_aps);
                        return err;
                    }
                }
            }
        }
        free(scan_aps);

        if (!tried_any) {
            /* Saved SSIDs might be temporarily hidden or booting; try MRU list */
            for (size_t p = 0; p < prof_cnt; ++p) {
                int64_t rem_ms = (deadline_us - esp_timer_get_time()) / 1000LL;
                if (rem_ms < 2000) {
                    break;
                }
                uint32_t t_ms = rem_ms > 8000 ? 8000U : (uint32_t)rem_ms;
                err = try_connect_sta_once(profs[p].ssid, profs[p].password, 0, t_ms, 1, &reason);
                if (err == ESP_OK) {
                    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                    mark_profile_connected_locked(profs[p].ssid);
                    xSemaphoreGive(s_state_mutex);
                    return ESP_OK;
                }
                if (err == ESP_ERR_INVALID_STATE) {
                    return err;
                }
            }
        }

        if (esp_timer_get_time() + 1500000LL < deadline_us) {
            vTaskDelay(pdMS_TO_TICKS(500));
        }
    }

    return ESP_ERR_TIMEOUT;
}

/* -------------------------------------------------------------------------- */
/* Worker Task Command Handlers                                               */
/* -------------------------------------------------------------------------- */

static void enter_ap_provisioning(void)
{
    (void)set_radio_ap_state(true, true, WIFI_MGR_MODE_AP_PROVISIONING);
}

static void enter_ap_direct(void)
{
    xSemaphoreTake(s_radio_mutex, portMAX_DELAY);
    if (s_sta_connected || atomic_load(&s_sta_connecting)) {
        (void)esp_wifi_disconnect();
        atomic_store(&s_sta_connecting, false);
    }
    xSemaphoreGive(s_radio_mutex);

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_sta_connected = false;
    s_sta_ip[0] = '\0';
    s_sta_rssi = 0;
    xSemaphoreGive(s_state_mutex);

    (void)set_radio_ap_state(true, false, WIFI_MGR_MODE_AP_DIRECT);
}

static void handle_boot_or_resume_sta(void)
{
    if (s_direct_ap) {
        enter_ap_direct();
        return;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    size_t prof_cnt = count_used_profiles_locked();
    bool already_conn = s_sta_connected;
    xSemaphoreGive(s_state_mutex);

    if (already_conn) {
        (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
        return;
    }

    if (prof_cnt == 0) {
        ESP_LOGI(TAG, "No saved Wi-Fi profiles in NVS; starting '%s' provisioning portal", WIFI_MGR_AP_SSID);
        enter_ap_provisioning();
        return;
    }

    (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
    esp_err_t rc = roam_saved_profiles(WIFI_BOOT_ROAM_TIMEOUT_MS);
    if (rc == ESP_OK) {
        (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
    } else if (rc != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "No STA IP within %us; falling back to '%s' provisioning SoftAP",
                 WIFI_BOOT_ROAM_TIMEOUT_MS / 1000U, WIFI_MGR_AP_SSID);
        enter_ap_provisioning();
    }
}

static void handle_connect_test(const wifi_cmd_t *cmd)
{
    bool was_ap_active = s_ap_active;
    bool prev_direct = s_direct_ap;

    char prev_ssid[33] = "";
    char prev_pass[65] = "";
    bool has_prev_profile = false;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    const char *lookup_ssid = (s_sta_connected && s_sta_ssid[0] != '\0') ? s_sta_ssid : s_last_ssid;
    int prev_idx = find_profile_idx_locked(lookup_ssid);
    if (prev_idx >= 0) {
        snprintf(prev_ssid, sizeof(prev_ssid), "%s", s_profiles[prev_idx].ssid);
        snprintf(prev_pass, sizeof(prev_pass), "%s", s_profiles[prev_idx].password);
        has_prev_profile = true;
    }
    s_mode = WIFI_MGR_MODE_TESTING;
    snprintf(s_test_state, sizeof(s_test_state), "testing");
    snprintf(s_test_ssid, sizeof(s_test_ssid), "%s", cmd->ssid);
    s_last_error[0] = '\0';
    xSemaphoreGive(s_state_mutex);

    if (was_ap_active) {
        (void)set_radio_ap_state(true, !prev_direct, WIFI_MGR_MODE_TESTING);
    } else {
        (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_TESTING);
    }

    uint8_t fail_reason = 0;
    esp_err_t rc = try_connect_sta_once(cmd->ssid, cmd->password, 0, WIFI_CONNECT_TEST_MS, 2, &fail_reason);

    if (rc == ESP_ERR_INVALID_STATE) {
        /* Preempted by newer command in queue */
        return;
    }

    if (rc == ESP_OK) {
        xSemaphoreTake(s_state_mutex, portMAX_DELAY);
        if (cmd->save_profile) {
            upsert_profile_locked(cmd->ssid, cmd->password);
        }
        mark_profile_connected_locked(cmd->ssid);
        snprintf(s_test_state, sizeof(s_test_state), "connected");
        s_last_error[0] = '\0';
        s_manual_ap_portal = false;
        bool cur_direct = s_direct_ap;
        xSemaphoreGive(s_state_mutex);

        ESP_LOGI(TAG, "Async connect-test succeeded for '%s' (IP=%s)", cmd->ssid, s_sta_ip);

        if (!cur_direct && s_ap_active) {
            /* Keep SoftAP open for 4s so phone/browser polls "connected" + new IP */
            int64_t hold_until = esp_timer_get_time() + (int64_t)WIFI_POST_CONNECT_AP_HOLD_MS * 1000LL;
            while (esp_timer_get_time() < hold_until) {
                if (uxQueueMessagesWaiting(s_cmd_queue) > 0) {
                    return;
                }
                vTaskDelay(pdMS_TO_TICKS(200));
            }
            if (!s_direct_ap) {
                (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
            } else {
                (void)set_radio_ap_state(true, false, WIFI_MGR_MODE_AP_DIRECT);
            }
        } else if (cur_direct) {
            (void)set_radio_ap_state(true, false, WIFI_MGR_MODE_AP_DIRECT);
        } else {
            (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
        }
        return;
    }

    /* Connect-test failed: map reason to descriptive Chinese error, preserve NVS */
    const char *err_msg = "获取 IP 超时";
    if (fail_reason == WIFI_REASON_NO_AP_FOUND || rc == ESP_ERR_NOT_FOUND) {
        err_msg = "未找到该 Wi-Fi";
    } else if (is_auth_failure_reason(fail_reason)) {
        err_msg = "密码错误或认证失败";
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    snprintf(s_test_state, sizeof(s_test_state), "failed");
    snprintf(s_last_error, sizeof(s_last_error), "%s", err_msg);
    bool cur_direct = s_direct_ap;
    xSemaphoreGive(s_state_mutex);

    ESP_LOGW(TAG, "Async connect-test failed for '%s': %s (reason=%u)",
             cmd->ssid, err_msg, (unsigned)fail_reason);

    if (cur_direct) {
        (void)set_radio_ap_state(true, false, WIFI_MGR_MODE_AP_DIRECT);
    } else if (was_ap_active) {
        enter_ap_provisioning();
    } else {
        /* Restore previous STA profile so the board never becomes unreachable */
        esp_err_t restore_rc = ESP_FAIL;
        if (has_prev_profile && strcmp(prev_ssid, cmd->ssid) != 0) {
            uint8_t dummy_reason = 0;
            restore_rc = try_connect_sta_once(prev_ssid, prev_pass, 0, 10000U, 2, &dummy_reason);
        }
        if (restore_rc != ESP_OK && restore_rc != ESP_ERR_INVALID_STATE) {
            restore_rc = roam_saved_profiles(WIFI_RESTORE_STA_MS);
        }
        if (restore_rc == ESP_OK) {
            (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
        } else if (restore_rc != ESP_ERR_INVALID_STATE) {
            enter_ap_provisioning();
        }
    }
}

static void wifi_mgr_task_fn(void *arg)
{
    (void)arg;
    int64_t last_self_heal_us = esp_timer_get_time();
    int64_t last_rssi_poll_us = 0;

    while (true) {
        wifi_cmd_t cmd;
        if (xQueueReceive(s_cmd_queue, &cmd, pdMS_TO_TICKS(500)) == pdTRUE) {
            switch (cmd.type) {
            case WIFI_CMD_BOOT:
                handle_boot_or_resume_sta();
                last_self_heal_us = esp_timer_get_time();
                break;

            case WIFI_CMD_CONNECT_TEST:
                handle_connect_test(&cmd);
                last_self_heal_us = esp_timer_get_time();
                break;

            case WIFI_CMD_SET_DIRECT_AP:
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_manual_ap_portal = false;
                xSemaphoreGive(s_state_mutex);
                handle_boot_or_resume_sta();
                last_self_heal_us = esp_timer_get_time();
                break;

            case WIFI_CMD_START_AP_PORTAL:
                xSemaphoreTake(s_state_mutex, portMAX_DELAY);
                s_manual_ap_portal = true;
                xSemaphoreGive(s_state_mutex);
                enter_ap_provisioning();
                last_self_heal_us = esp_timer_get_time();
                break;

            default:
                break;
            }
            continue;
        }

        int64_t now_us = esp_timer_get_time();
        if (s_sta_connected && (now_us - last_rssi_poll_us) >= 5000000LL) {
            last_rssi_poll_us = now_us;
            refresh_sta_rssi_if_connected();
        }

        if (s_direct_ap) {
            continue;
        }

        if (s_mode == WIFI_MGR_MODE_STA && !s_sta_connected) {
            ESP_LOGW(TAG, "STA connection lost; attempting auto-roam across saved Wi-Fi profiles...");
            esp_err_t rc = roam_saved_profiles(WIFI_BOOT_ROAM_TIMEOUT_MS);
            if (rc == ESP_OK) {
                (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
            } else if (rc != ESP_ERR_INVALID_STATE) {
                ESP_LOGW(TAG, "STA unreachable after 20s; opening '%s' provisioning SoftAP", WIFI_MGR_AP_SSID);
                enter_ap_provisioning();
                last_self_heal_us = esp_timer_get_time();
            }
        } else if (s_mode == WIFI_MGR_MODE_AP_PROVISIONING && !s_manual_ap_portal) {
            xSemaphoreTake(s_state_mutex, portMAX_DELAY);
            uint8_t clients = s_ap_clients;
            size_t prof_cnt = count_used_profiles_locked();
            xSemaphoreGive(s_state_mutex);

            if (clients > 0) {
                last_self_heal_us = now_us;
            } else if (prof_cnt > 0 &&
                       (now_us - last_self_heal_us) >= (int64_t)WIFI_SELF_HEAL_INTERVAL_MS * 1000LL) {
                ESP_LOGI(TAG, "Self-heal check: retrying saved STA profiles while SoftAP has 0 clients...");
                esp_err_t rc = roam_saved_profiles(12000U);
                last_self_heal_us = esp_timer_get_time();
                if (rc == ESP_OK && !s_direct_ap) {
                    ESP_LOGI(TAG, "Self-heal reconnected to '%s'; closing SoftAP", s_sta_ssid);
                    (void)set_radio_ap_state(false, false, WIFI_MGR_MODE_STA);
                }
            }
        }
    }
}

/* -------------------------------------------------------------------------- */
/* mDNS Initialization                                                        */
/* -------------------------------------------------------------------------- */

static void init_mdns_service(void)
{
    esp_err_t err = mdns_init();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_init failed (non-fatal): %s", esp_err_to_name(err));
        return;
    }

    err = mdns_hostname_set(WIFI_MGR_MDNS_HOSTNAME);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_hostname_set failed: %s", esp_err_to_name(err));
    }

    (void)mdns_instance_name_set("ESPCUA ESP32-P4 IP-KVM");

    err = mdns_service_add("ESPCUA Web KVM", "_http", "_tcp", (uint16_t)CONFIG_KVM_HTTP_PORT, NULL, 0);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "mdns_service_add(_http) failed: %s", esp_err_to_name(err));
    } else {
        (void)mdns_service_txt_item_set("_http", "_tcp", "board", "esp32p4");
        (void)mdns_service_txt_item_set("_http", "_tcp", "path", "/");
        ESP_LOGI(TAG, "mDNS active: http://%s.local:%d/", WIFI_MGR_MDNS_HOSTNAME, CONFIG_KVM_HTTP_PORT);
    }
}

/* -------------------------------------------------------------------------- */
/* Public C API                                                               */
/* -------------------------------------------------------------------------- */

esp_err_t wifi_manager_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_state_mutex = xSemaphoreCreateMutex();
    s_radio_mutex = xSemaphoreCreateMutex();
    s_wifi_evg = xEventGroupCreate();
    s_cmd_queue = xQueueCreate(8, sizeof(wifi_cmd_t));
    s_dns_done_sem = xSemaphoreCreateBinary();
    if (!s_state_mutex || !s_radio_mutex || !s_wifi_evg || !s_cmd_queue || !s_dns_done_sem) {
        return ESP_ERR_NO_MEM;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    nvs_load_or_seed_locked();
    if (s_direct_ap) {
        s_mode = WIFI_MGR_MODE_AP_DIRECT;
    } else if (count_used_profiles_locked() == 0) {
        s_mode = WIFI_MGR_MODE_AP_PROVISIONING;
    } else {
        s_mode = WIFI_MGR_MODE_STA;
    }
    xSemaphoreGive(s_state_mutex);

    s_sta_netif = esp_netif_create_default_wifi_sta();
    s_ap_netif = esp_netif_create_default_wifi_ap();
    if (!s_sta_netif || !s_ap_netif) {
        ESP_LOGE(TAG, "Failed to create default Wi-Fi STA/AP netifs");
        return ESP_FAIL;
    }

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_wifi_init(&cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
        return err;
    }

    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        WIFI_EVENT, ESP_EVENT_ANY_ID, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_GOT_IP, &wifi_event_handler, NULL, NULL));
    ESP_ERROR_CHECK(esp_event_handler_instance_register(
        IP_EVENT, IP_EVENT_STA_LOST_IP, &wifi_event_handler, NULL, NULL));

    init_mdns_service();

    if (xTaskCreate(wifi_mgr_task_fn, "wifi_mgr", 6144, NULL, 4, &s_worker_task) != pdPASS) {
        ESP_LOGE(TAG, "Failed to create wifi_mgr worker task");
        return ESP_ERR_NO_MEM;
    }

    s_initialized = true;

    wifi_cmd_t boot_cmd;
    memset(&boot_cmd, 0, sizeof(boot_cmd));
    boot_cmd.type = WIFI_CMD_BOOT;
    (void)xQueueSend(s_cmd_queue, &boot_cmd, portMAX_DELAY);
    xEventGroupSetBits(s_wifi_evg, EVG_CMD_PENDING);

    return ESP_OK;
}

esp_err_t wifi_manager_get_status(wifi_mgr_status_t *out)
{
    if (!out) {
        return ESP_ERR_INVALID_ARG;
    }
    memset(out, 0, sizeof(*out));

    if (!s_initialized) {
        out->mode = WIFI_MGR_MODE_STA;
        out->mode_str = "sta";
        snprintf(out->ap_ssid, sizeof(out->ap_ssid), "%s", WIFI_MGR_AP_SSID);
        snprintf(out->ap_ip, sizeof(out->ap_ip), "192.168.4.1");
        snprintf(out->mdns_host, sizeof(out->mdns_host), "%s.local", WIFI_MGR_MDNS_HOSTNAME);
        snprintf(out->test_state, sizeof(out->test_state), "idle");
        return ESP_ERR_INVALID_STATE;
    }

    wifi_nvs_profile_t ordered[WIFI_MGR_MAX_PROFILES];

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    out->mode = s_mode;
    out->mode_str = mode_to_str(s_mode);
    out->sta_connected = s_sta_connected;
    if (s_sta_connected) {
        snprintf(out->sta_ssid, sizeof(out->sta_ssid), "%s", s_sta_ssid);
        snprintf(out->sta_ip, sizeof(out->sta_ip), "%s", s_sta_ip);
        out->sta_rssi = s_sta_rssi;
    }
    out->ap_active = s_ap_active;
    out->direct_ap_mode = s_direct_ap;
    snprintf(out->ap_ssid, sizeof(out->ap_ssid), "%s", WIFI_MGR_AP_SSID);
    snprintf(out->ap_ip, sizeof(out->ap_ip), "%s", s_ap_ip);
    out->ap_clients = s_ap_active ? s_ap_clients : 0;
    snprintf(out->mdns_host, sizeof(out->mdns_host), "%s.local", WIFI_MGR_MDNS_HOSTNAME);
    snprintf(out->test_state, sizeof(out->test_state), "%s", s_test_state);
    snprintf(out->test_ssid, sizeof(out->test_ssid), "%s", s_test_ssid);
    snprintf(out->last_error, sizeof(out->last_error), "%s", s_last_error);

    memcpy(ordered, s_profiles, sizeof(s_profiles));
    char last_ssid_copy[33];
    snprintf(last_ssid_copy, sizeof(last_ssid_copy), "%s", s_last_ssid);
    xSemaphoreGive(s_state_mutex);

    qsort(ordered, WIFI_MGR_MAX_PROFILES, sizeof(wifi_nvs_profile_t), cmp_profile_order_desc);

    size_t k = 0;
    for (size_t i = 0; i < WIFI_MGR_MAX_PROFILES && k < WIFI_MGR_MAX_PROFILES; ++i) {
        if (!ordered[i].used || ordered[i].ssid[0] == '\0') {
            continue;
        }
        snprintf(out->profiles[k].ssid, sizeof(out->profiles[k].ssid), "%s", ordered[i].ssid);
        out->profiles[k].has_password = (ordered[i].password[0] != '\0');
        out->profiles[k].is_current = (out->sta_connected && strcmp(ordered[i].ssid, out->sta_ssid) == 0);
        out->profiles[k].is_last_used = (last_ssid_copy[0] != '\0' && strcmp(ordered[i].ssid, last_ssid_copy) == 0);
        k++;
    }
    out->profile_count = k;

    return ESP_OK;
}

esp_err_t wifi_manager_scan(wifi_mgr_scan_ap_t *out_aps, size_t max_aps, size_t *out_count)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    bool allow_cancel = (s_mode != WIFI_MGR_MODE_TESTING);
    return perform_scan_internal(out_aps, max_aps, out_count, allow_cancel);
}

esp_err_t wifi_manager_connect_async(const char *ssid, const char *password, bool save_profile)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    if (password && strlen(password) > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    wifi_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_CONNECT_TEST;
    snprintf(cmd.ssid, sizeof(cmd.ssid), "%s", ssid);
    cmd.save_profile = save_profile;

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    if (password == NULL) {
        int idx = find_profile_idx_locked(ssid);
        if (idx < 0) {
            xSemaphoreGive(s_state_mutex);
            return ESP_ERR_NOT_FOUND;
        }
        snprintf(cmd.password, sizeof(cmd.password), "%s", s_profiles[idx].password);
    } else {
        snprintf(cmd.password, sizeof(cmd.password), "%s", password);
    }

    s_mode = WIFI_MGR_MODE_TESTING;
    snprintf(s_test_state, sizeof(s_test_state), "testing");
    snprintf(s_test_ssid, sizeof(s_test_ssid), "%s", ssid);
    s_last_error[0] = '\0';
    xSemaphoreGive(s_state_mutex);

    if (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xEventGroupSetBits(s_wifi_evg, EVG_CMD_PENDING);
    return ESP_OK;
}

esp_err_t wifi_manager_save_profile(const char *ssid, const char *password)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid) {
        return ESP_ERR_INVALID_ARG;
    }
    size_t ssid_len = strlen(ssid);
    if (ssid_len == 0 || ssid_len > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    const char *pw = password ? password : "";
    if (strlen(pw) > 64) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    upsert_profile_locked(ssid, pw);
    if (s_last_ssid[0] == '\0') {
        snprintf(s_last_ssid, sizeof(s_last_ssid), "%s", ssid);
    }
    esp_err_t err = nvs_persist_locked();
    xSemaphoreGive(s_state_mutex);

    ESP_LOGI(TAG, "Saved Wi-Fi profile '%s' to NVS (open=%s)", ssid, (pw[0] == '\0') ? "yes" : "no");
    return err;
}

esp_err_t wifi_manager_delete_profile(const char *ssid)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!ssid || ssid[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    int idx = find_profile_idx_locked(ssid);
    if (idx < 0) {
        xSemaphoreGive(s_state_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    memset(&s_profiles[idx], 0, sizeof(s_profiles[idx]));
    if (strcmp(s_last_ssid, ssid) == 0) {
        s_last_ssid[0] = '\0';
        uint32_t best_order = 0;
        for (size_t i = 0; i < WIFI_MGR_MAX_PROFILES; ++i) {
            if (s_profiles[i].used && s_profiles[i].order >= best_order) {
                best_order = s_profiles[i].order;
                snprintf(s_last_ssid, sizeof(s_last_ssid), "%s", s_profiles[i].ssid);
            }
        }
    }
    esp_err_t err = nvs_persist_locked();
    xSemaphoreGive(s_state_mutex);

    ESP_LOGI(TAG, "Deleted Wi-Fi profile '%s' from NVS", ssid);
    return err;
}

esp_err_t wifi_manager_clear_profiles(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    memset(s_profiles, 0, sizeof(s_profiles));
    s_last_ssid[0] = '\0';
    esp_err_t err = nvs_persist_locked();
    xSemaphoreGive(s_state_mutex);

    ESP_LOGI(TAG, "Cleared all saved Wi-Fi profiles from NVS");
    return err;
}

esp_err_t wifi_manager_set_direct_ap(bool enable)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_state_mutex, portMAX_DELAY);
    s_direct_ap = enable;
    s_manual_ap_portal = false;
    if (enable) {
        s_mode = WIFI_MGR_MODE_AP_DIRECT;
    }
    esp_err_t err = nvs_persist_locked();
    xSemaphoreGive(s_state_mutex);

    wifi_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_SET_DIRECT_AP;
    cmd.enable = enable;
    if (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xEventGroupSetBits(s_wifi_evg, EVG_CMD_PENDING);

    ESP_LOGI(TAG, "Direct AP mode %s", enable ? "ENABLED" : "DISABLED");
    return err;
}

esp_err_t wifi_manager_start_ap_portal(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    wifi_cmd_t cmd;
    memset(&cmd, 0, sizeof(cmd));
    cmd.type = WIFI_CMD_START_AP_PORTAL;
    if (xQueueSend(s_cmd_queue, &cmd, pdMS_TO_TICKS(200)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    xEventGroupSetBits(s_wifi_evg, EVG_CMD_PENDING);
    return ESP_OK;
}

bool wifi_manager_is_ap_active(void)
{
    return atomic_load(&s_ap_active_atomic);
}
