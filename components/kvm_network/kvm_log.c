#include "kvm_log.h"
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"

#define KVM_LOG_FMT_SLOTS    4
#define KVM_LOG_FMT_BUF_SIZE 256

static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static kvm_log_entry_t *s_ring = NULL;
static size_t s_count = 0;
static uint32_t s_latest_seq = 0;
static vprintf_like_t s_prev_vprintf = &vprintf;
static bool s_initialized = false;

// Lock-free BSS scratch buffers to avoid allocating 256 bytes on small FreeRTOS task stacks
static char s_fmt_bufs[KVM_LOG_FMT_SLOTS][KVM_LOG_FMT_BUF_SIZE];
static atomic_bool s_fmt_busy[KVM_LOG_FMT_SLOTS];

static size_t sanitize_log_line_inplace(char *buf)
{
    const char *r = buf;
    char *w = buf;

    while (*r != '\0' && (size_t)(w - buf) < KVM_LOG_LINE_MAX_LEN) {
        // Strip ANSI escape sequences matching \x1b[[0-9;]*m
        if (*r == '\x1b' && *(r + 1) == '[') {
            const char *p = r + 2;
            while ((*p >= '0' && *p <= '9') || *p == ';') {
                p++;
            }
            if (*p == 'm') {
                r = p + 1;
                continue;
            }
        }
        *w++ = *r++;
    }
    *w = '\0';

    // Strip trailing CR / LF
    while (w > buf && (*(w - 1) == '\r' || *(w - 1) == '\n')) {
        *--w = '\0';
    }

    return (size_t)(w - buf);
}

static __attribute__((noinline)) void kvm_log_capture(const char *fmt, va_list args)
{
    int buf_idx = -1;
    for (int i = 0; i < KVM_LOG_FMT_SLOTS; i++) {
        if (!atomic_exchange_explicit(&s_fmt_busy[i], true, memory_order_acquire)) {
            buf_idx = i;
            break;
        }
    }
    if (buf_idx < 0) {
        return;
    }

    char *line = s_fmt_bufs[buf_idx];
    int formatted = vsnprintf(line, KVM_LOG_FMT_BUF_SIZE, fmt, args);
    if (formatted > 0 && s_ring) {
        size_t clean_len = sanitize_log_line_inplace(line);
        if (clean_len > 0) {
            uint32_t ts_ms = (uint32_t)(esp_timer_get_time() / 1000ULL);

            portENTER_CRITICAL(&s_log_mux);
            if (s_ring) {
                uint32_t seq = ++s_latest_seq;
                size_t slot = (size_t)((seq - 1U) % KVM_LOG_RING_CAPACITY);
                kvm_log_entry_t *dst = &s_ring[slot];
                dst->seq = seq;
                dst->ts_ms = ts_ms;
                memcpy(dst->line, line, clean_len + 1U);
                if (s_count < KVM_LOG_RING_CAPACITY) {
                    s_count++;
                }
            }
            portEXIT_CRITICAL(&s_log_mux);
        }
    }

    atomic_store_explicit(&s_fmt_busy[buf_idx], false, memory_order_release);
}

static int kvm_log_vprintf(const char *fmt, va_list args)
{
    if (!fmt) {
        return 0;
    }

    if (s_ring) {
        va_list args_copy;
        va_copy(args_copy, args);
        kvm_log_capture(fmt, args_copy);
        va_end(args_copy);
    }

    vprintf_like_t prev = s_prev_vprintf;
    return prev ? prev(fmt, args) : 0;
}

esp_err_t kvm_log_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    kvm_log_entry_t *ring = (kvm_log_entry_t *)heap_caps_calloc(
        KVM_LOG_RING_CAPACITY,
        sizeof(kvm_log_entry_t),
        MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (!ring) {
        ring = (kvm_log_entry_t *)calloc(KVM_LOG_RING_CAPACITY, sizeof(kvm_log_entry_t));
    }
    if (!ring) {
        return ESP_ERR_NO_MEM;
    }

    portENTER_CRITICAL(&s_log_mux);
    if (s_ring != NULL) {
        portEXIT_CRITICAL(&s_log_mux);
        free(ring);
        return ESP_OK;
    }
    s_ring = ring;
    s_count = 0;
    s_latest_seq = 0;
    portEXIT_CRITICAL(&s_log_mux);

    vprintf_like_t prev = esp_log_set_vprintf(kvm_log_vprintf);
    if (prev && prev != kvm_log_vprintf) {
        s_prev_vprintf = prev;
    }
    s_initialized = true;
    return ESP_OK;
}

size_t kvm_log_get_since(uint32_t since_seq,
                         kvm_log_entry_t *out_entries,
                         size_t max_entries,
                         uint32_t *out_next_seq,
                         uint32_t *out_dropped)
{
    size_t copied = 0;
    uint32_t next_seq = since_seq;
    uint32_t dropped = 0;

    portENTER_CRITICAL(&s_log_mux);
    if (!s_ring || s_count == 0) {
        next_seq = 0;
        dropped = 0;
    } else if (since_seq >= s_latest_seq) {
        next_seq = s_latest_seq;
        dropped = 0;
    } else {
        uint32_t oldest_seq = s_latest_seq - (uint32_t)s_count + 1U;
        uint32_t wanted_seq = since_seq + 1U;
        uint32_t start_seq = wanted_seq;

        if (wanted_seq < oldest_seq) {
            dropped = oldest_seq - wanted_seq;
            start_seq = oldest_seq;
        }

        if (out_entries && max_entries > 0) {
            uint32_t avail = s_latest_seq - start_seq + 1U;
            size_t to_copy = (size_t)avail;
            if (to_copy > max_entries) {
                to_copy = max_entries;
            }
            for (size_t i = 0; i < to_copy; i++) {
                uint32_t seq = start_seq + (uint32_t)i;
                size_t slot = (size_t)((seq - 1U) % KVM_LOG_RING_CAPACITY);
                out_entries[i] = s_ring[slot];
            }
            copied = to_copy;
            next_seq = start_seq + (uint32_t)copied - 1U;
        } else {
            next_seq = s_latest_seq;
        }
    }
    portEXIT_CRITICAL(&s_log_mux);

    if (out_next_seq) {
        *out_next_seq = next_seq;
    }
    if (out_dropped) {
        *out_dropped = dropped;
    }
    return copied;
}
