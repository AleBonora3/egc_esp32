#include "ecg_clock.h"

#include <stddef.h>
#include <sys/time.h>

#include "esp_timer.h"

bool ecg_clock_sync(ecg_clock_t *clock, int64_t utc_ms)
{
    // Rifiuta date non plausibili e valori oltre il formato ISO a quattro cifre.
    if (utc_ms < INT64_C(946684800000) || utc_ms > INT64_C(253402300799999)) {
        return false;
    }
    const struct timeval time = {
        .tv_sec = (time_t)(utc_ms / 1000),
        .tv_usec = (int)(utc_ms % 1000 * 1000),
    };
    int64_t reference = esp_timer_get_time();
    if (settimeofday(&time, NULL) != 0) {
        return false;
    }
    *clock = (ecg_clock_t){.utc_ms = utc_ms, .monotonic_us = reference};
    return true;
}

int64_t ecg_clock_at(const ecg_clock_t *clock, int64_t monotonic_us)
{
    if (clock->utc_ms == 0) {
        return 0;
    }
    return clock->utc_ms + (monotonic_us - clock->monotonic_us) / 1000;
}
