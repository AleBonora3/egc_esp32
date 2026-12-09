#pragma once

#include <stdbool.h>
#include <stdint.h>

#define ECG_SAMPLE_RATE 256u
#define ECG_HISTORY_SIZE 128u
#define ECG_QRS_ENERGY_HISTORY 5u

typedef struct {
    uint64_t index;
    uint64_t rr_us;
} ecg_beat_t;

typedef struct {
    int32_t raw[ECG_HISTORY_SIZE];
    float filtered[ECG_HISTORY_SIZE];
    float energy[ECG_HISTORY_SIZE];
    float accepted_energy[ECG_QRS_ENERGY_HISTORY];
    uint64_t first_index;
    uint64_t received;
    uint64_t next_center;
    uint64_t previous_peak;
    unsigned energy_count;
    unsigned energy_head;
    bool have_previous_peak;
} ecg_detector_t;

// Alimentare con indici consecutivi. Azzerare lo stato a gap, saturazione o nuova sessione.
bool ecg_detector_feed(ecg_detector_t *detector, uint64_t index, int32_t counts, ecg_beat_t *beat);
// A fine tratto continuo, richiamare finché restituisce true.
bool ecg_detector_finish(ecg_detector_t *detector, ecg_beat_t *beat);
