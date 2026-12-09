#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    int64_t utc_ms;
    int64_t monotonic_us;
} ecg_clock_t;

bool ecg_clock_sync(ecg_clock_t *clock, int64_t utc_ms);
int64_t ecg_clock_at(const ecg_clock_t *clock, int64_t monotonic_us);
