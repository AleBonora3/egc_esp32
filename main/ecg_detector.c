#include "ecg_detector.h"

#include <math.h>

#define FIR_RADIUS 24u
#define ENERGY_RADIUS 9u
#define FEATURE_DELAY (FIR_RADIUS + ENERGY_RADIUS)
#define PEAK_CONTEXT 52u
#define LOCALIZE_RADIUS 12u
#define RAW_RADIUS 3u
#define REFRACTORY_SAMPLES 48u
#define MIN_ENERGY 20.0f
#define ENERGY_FRACTION 0.14f

_Static_assert(ECG_HISTORY_SIZE > 2 * PEAK_CONTEXT, "Cronologia energia insufficiente");
_Static_assert(ECG_HISTORY_SIZE > FEATURE_DELAY + PEAK_CONTEXT + LOCALIZE_RADIUS + RAW_RADIUS,
               "Cronologia campioni insufficiente");

// FIR simmetrico di 49 coefficienti, passabanda nominale 6–24 Hz.
// Coefficienti scipy.signal.firwin, con rimozione della componente continua.
static const float fir[FIR_RADIUS + 1] = {
    -0.000700358f, -0.000919778f, -0.001503687f, -0.002597047f, -0.004208385f,
    -0.006043019f, -0.007479837f, -0.007786266f, -0.006540534f, -0.004087153f,
    -0.001768089f, -0.001708375f, -0.006098861f, -0.016154899f, -0.031136500f,
    -0.047888148f, -0.061236377f, -0.065291009f, -0.055332439f, -0.029677509f,
    0.009168906f, 0.054592196f, 0.097296399f, 0.127726367f, 0.138748787f,
};

static unsigned slot(uint64_t position)
{
    return (unsigned)(position % ECG_HISTORY_SIZE);
}

static float threshold(const ecg_detector_t *detector)
{
    float sorted[ECG_QRS_ENERGY_HISTORY];
    for (unsigned i = 0; i < detector->energy_count; ++i) {
        float value = detector->accepted_energy[i];
        unsigned j = i;
        while (j > 0 && sorted[j - 1] > value) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = value;
    }
    unsigned n = detector->energy_count;
    float median = n == 0 ? 0.0f : (sorted[n / 2] + sorted[(n - 1) / 2]) * 0.5f;
    return fmaxf(MIN_ENERGY, ENERGY_FRACTION * median);
}

static bool detect_center(ecg_detector_t *detector, uint64_t center, uint64_t last_energy,
                          ecg_beat_t *beat)
{
    float level = detector->energy[slot(center)];
    if (level <= MIN_ENERGY || level <= detector->energy[slot(center - 1)] ||
        level < detector->energy[slot(center + 1)] || level < threshold(detector)) {
        return false;
    }

    // Confronta il candidato con 203 ms per lato. Un'onda più debole prima
    // del QRS non deve avviare il periodo refrattario.
    uint64_t left = center > FEATURE_DELAY + PEAK_CONTEXT ? center - PEAK_CONTEXT : FEATURE_DELAY;
    uint64_t right = center + PEAK_CONTEXT;
    if (right > last_energy) {
        right = last_energy;
    }
    for (uint64_t i = left; i <= right; ++i) {
        float other = detector->energy[slot(i)];
        if (other > level || (i < center && other == level)) {
            return false;
        }
    }

    // L'energia individua il complesso. Raffina il timestamp sul campione
    // originale vicino alla deflessione dominante di qualunque polarità.
    uint64_t filtered_peak = center;
    left = center > FIR_RADIUS + LOCALIZE_RADIUS ? center - LOCALIZE_RADIUS : FIR_RADIUS;
    right = center + LOCALIZE_RADIUS;
    if (right >= detector->received - FIR_RADIUS) {
        right = detector->received - FIR_RADIUS - 1;
    }
    for (uint64_t i = left; i <= right; ++i) {
        if (fabsf(detector->filtered[slot(i)]) > fabsf(detector->filtered[slot(filtered_peak)])) {
            filtered_peak = i;
        }
    }
    int polarity = detector->filtered[slot(filtered_peak)] >= 0.0f ? 1 : -1;
    uint64_t peak = filtered_peak;
    for (uint64_t i = filtered_peak - RAW_RADIUS; i <= filtered_peak + RAW_RADIUS; ++i) {
        if (polarity * detector->raw[slot(i)] > polarity * detector->raw[slot(peak)]) {
            peak = i;
        }
    }
    if (detector->have_previous_peak &&
        peak < detector->previous_peak + REFRACTORY_SAMPLES) {
        return false;
    }

    *beat = (ecg_beat_t){.index = detector->first_index + peak};
    if (detector->have_previous_peak) {
        uint64_t samples = peak - detector->previous_peak;
        beat->rr_us = (samples * 1000000u + ECG_SAMPLE_RATE / 2) / ECG_SAMPLE_RATE;
    }
    detector->previous_peak = peak;
    detector->have_previous_peak = true;
    detector->accepted_energy[detector->energy_head] = level;
    detector->energy_head = (detector->energy_head + 1) % ECG_QRS_ENERGY_HISTORY;
    if (detector->energy_count < ECG_QRS_ENERGY_HISTORY) {
        ++detector->energy_count;
    }
    return true;
}

bool ecg_detector_feed(ecg_detector_t *detector, uint64_t index, int32_t counts, ecg_beat_t *beat)
{
    if (detector->received == 0) {
        detector->first_index = index;
        detector->next_center = FEATURE_DELAY + 1;
    }
    uint64_t position = detector->received++;
    detector->raw[slot(position)] = counts;
    if (position < 2 * FIR_RADIUS) {
        return false;
    }

    uint64_t center = position - FIR_RADIUS;
    int32_t reference = detector->raw[slot(center)];
    float filtered = fir[FIR_RADIUS] * (float)reference;
    for (unsigned i = 0; i < FIR_RADIUS; ++i) {
        int32_t pair = detector->raw[slot(position - i)] + detector->raw[slot(position - 2 * FIR_RADIUS + i)];
        filtered += fir[i] * (float)pair;
    }
    detector->filtered[slot(center)] = filtered;
    if (position < 2 * FEATURE_DELAY) {
        return false;
    }

    center -= ENERGY_RADIUS;
    float sum = 0.0f;
    for (uint64_t i = center - ENERGY_RADIUS; i <= center + ENERGY_RADIUS; ++i) {
        float value = detector->filtered[slot(i)];
        sum += value * value;
    }
    detector->energy[slot(center)] = sum / (2 * ENERGY_RADIUS + 1);
    if (center < detector->next_center + PEAK_CONTEXT) {
        return false;
    }

    return detect_center(detector, detector->next_center++, center, beat);
}

bool ecg_detector_finish(ecg_detector_t *detector, ecg_beat_t *beat)
{
    if (detector->received <= 2 * FEATURE_DELAY) {
        return false;
    }
    uint64_t last_energy = detector->received - 1 - FEATURE_DELAY;
    while (detector->next_center < last_energy) {
        if (detect_center(detector, detector->next_center++, last_energy, beat)) {
            return true;
        }
    }
    return false;
}
