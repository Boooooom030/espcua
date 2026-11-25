#pragma once
#include <stdbool.h>
#include <stdint.h>
#include <stddef.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WIFI_MGR_MAX_PROFILES   5
#define WIFI_MGR_MAX_SCAN_APS   20
#define WIFI_MGR_AP_SSID        "ESPCUA-Setup"
#define WIFI_MGR_MDNS_HOSTNAME  "espcua"

typedef enum {
    WIFI_MGR_MODE_STA = 0,
    WIFI_MGR_MODE_AP_PROVISIONING,
    WIFI_MGR_MODE_AP_DIRECT,
    WIFI_MGR_MODE_TESTING,
} wifi_mgr_mode_t;

typedef struct {
    char ssid[33];
    bool has_password;
    bool is_current;
    bool is_last_used;
} wifi_mgr_profile_info_t;

typedef struct {
    char ssid[33];
    int8_t rssi;
    uint8_t channel;
    uint8_t authmode;
    bool open;
} wifi_mgr_scan_ap_t;

typedef struct {
    wifi_mgr_mode_t mode;
    const char *mode_str;        // "sta" | "ap_provisioning" | "ap_direct" | "testing"
    bool sta_connected;
    char sta_ssid[33];
    char sta_ip[16];
    int8_t sta_rssi;
    bool ap_active;
    bool direct_ap_mode;
    char ap_ssid[33];
    char ap_ip[16];
    uint8_t ap_clients;
    char mdns_host[32];          // "espcua.local"
    char test_state[16];         // "idle" | "testing" | "connected" | "failed"
    char test_ssid[33];
    char last_error[96];
    size_t profile_count;
    wifi_mgr_profile_info_t profiles[WIFI_MGR_MAX_PROFILES];
} wifi_mgr_status_t;

esp_err_t wifi_manager_init(void);
esp_err_t wifi_manager_get_status(wifi_mgr_status_t *out);
esp_err_t wifi_manager_scan(wifi_mgr_scan_ap_t *out_aps, size_t max_aps, size_t *out_count);
esp_err_t wifi_manager_connect_async(const char *ssid, const char *password, bool save_profile);
esp_err_t wifi_manager_save_profile(const char *ssid, const char *password);
esp_err_t wifi_manager_delete_profile(const char *ssid);
esp_err_t wifi_manager_clear_profiles(void);
esp_err_t wifi_manager_set_direct_ap(bool enable);
esp_err_t wifi_manager_start_ap_portal(void);
bool wifi_manager_is_ap_active(void);

#ifdef __cplusplus
}
#endif
