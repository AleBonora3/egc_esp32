#include "ecg_detector.h"

#define QRS_SEARCH_SAMPLES 24u
#define REFRACTORY_SAMPLES 64u
#define MIN_PEAK_COUNTS 12u

bool ecg_detector_finish(ecg_detector_t *detector, ecg_beat_t *beat)
{
    if (detector->candidate_level == 0) {
        return false;
    }

    uint64_t peak = detector->candidate_peak;
    *beat = (ecg_beat_t){.index = peak};
    if (detector->have_previous_peak) {
        uint64_t samples = peak - detector->previous_peak;
        beat->rr_us = (samples * 1000000u + ECG_SAMPLE_RATE / 2) / ECG_SAMPLE_RATE;
    }
    detector->previous_peak = peak;
    detector->have_previous_peak = true;
    detector->peak_level_q8 = detector->candidate_level * 256u;
    detector->candidate_level = 0;
    return true;
}

bool ecg_detector_feed(ecg_detector_t *detector, uint64_t index, int32_t counts, ecg_beat_t *beat)
{
    detector->sum += counts - detector->window[detector->head];
    detector->window[detector->head] = counts;
    detector->head = (detector->head + 1) % ECG_FILTER_WIDTH;
    if (detector->filled < ECG_FILTER_WIDTH && ++detector->filled < ECG_FILTER_WIDTH) {
        return false;
    }

    // Confronta la media di 3 campioni con la media di 31, entrambe centrate
    // sul campione di 15 posizioni prima. Il valore assoluto accetta le due polarità.
    unsigned center = (detector->head + ECG_FILTER_WIDTH / 2) % ECG_FILTER_WIDTH;
    unsigned left = (center + ECG_FILTER_WIDTH - 1) % ECG_FILTER_WIDTH;
    unsigned right = (center + 1) % ECG_FILTER_WIDTH;
    int32_t fast = (detector->window[left] + detector->window[center] + detector->window[right]) / 3;
    int32_t filtered = fast - detector->sum / (int32_t)ECG_FILTER_WIDTH;
    uint32_t level = (uint32_t)(filtered < 0 ? -filtered : filtered);
    uint64_t position = index - ECG_FILTER_WIDTH / 2;

    detector->peak_level_q8 -= (detector->peak_level_q8 + 1023u) / 1024u;
    if (detector->candidate_level != 0) {
        if (level > detector->candidate_level) {
            detector->candidate_level = level;
            detector->candidate_peak = position;
        }
        return position - detector->candidate_start + 1 >= QRS_SEARCH_SAMPLES &&
               ecg_detector_finish(detector, beat);
    }

    uint32_t threshold = MIN_PEAK_COUNTS + (uint32_t)detector->noise_q8 * 5u / 256u;
    uint32_t peak_threshold = detector->peak_level_q8 / (4u * 256u);
    if (peak_threshold > threshold) {
        threshold = peak_threshold;
    }
    if (detector->have_previous_peak && position - detector->previous_peak < REFRACTORY_SAMPLES) {
        return false;
    }
    if (level > threshold) {
        detector->candidate_start = position;
        detector->candidate_peak = position;
        detector->candidate_level = level;
    } else {
        detector->noise_q8 += ((int32_t)(level * 256u) - detector->noise_q8) / 64;
    }
    return false;
}
