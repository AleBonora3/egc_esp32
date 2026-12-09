#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ECG_SAMPLE_RATE 256u
#define ECG_FILTER_WIDTH 31u

typedef struct {
    uint64_t index;
    uint64_t rr_us;
} ecg_beat_t;

typedef struct {
    int32_t window[ECG_FILTER_WIDTH];
    int32_t sum;
    unsigned head;
    unsigned filled;
    int32_t noise_q8;
    uint32_t peak_level_q8;
    uint32_t candidate_level;
    uint64_t candidate_start;
    uint64_t candidate_peak;
    uint64_t previous_peak;
    bool have_previous_peak;
} ecg_detector_t;

bool ecg_detector_feed(ecg_detector_t *detector, uint64_t index, int32_t counts, ecg_beat_t *beat);
bool ecg_detector_finish(ecg_detector_t *detector, ecg_beat_t *beat);
