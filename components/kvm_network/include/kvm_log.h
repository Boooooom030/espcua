#pragma once

#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define KVM_LOG_RING_CAPACITY 128
#define KVM_LOG_LINE_MAX_LEN  224

typedef struct {
    uint32_t seq;
    uint32_t ts_ms;
    char line[KVM_LOG_LINE_MAX_LEN + 1];
} kvm_log_entry_t;

/**
 * @brief Initialize the firmware log ring buffer in PSRAM (with internal RAM fallback)
 *        and hook esp_log_set_vprintf() while forwarding to original serial output.
 *
 * @return ESP_OK on success, or ESP_ERR_NO_MEM on allocation failure.
 */
esp_err_t kvm_log_init(void);

/**
 * @brief Fetch log entries with sequence number strictly greater than since_seq.
 *
 * @param since_seq     Last sequence number received by caller (0 for initial fetch).
 * @param out_entries   Caller-provided buffer of kvm_log_entry_t to copy entries into.
 * @param max_entries   Maximum number of entries to write into out_entries.
 * @param out_next_seq  Optional output: sequence number cursor to pass as `since` on next poll.
 * @param out_dropped   Optional output: number of log entries missed if ring wrapped past since_seq.
 * @return Number of entries written to out_entries.
 */
size_t kvm_log_get_since(uint32_t since_seq,
                         kvm_log_entry_t *out_entries,
                         size_t max_entries,
                         uint32_t *out_next_seq,
                         uint32_t *out_dropped);

#ifdef __cplusplus
}
#endif
