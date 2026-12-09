#pragma once

#include <stdint.h>

#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"

// Strutture dati per la pipeline di acquisizione ed elaborazione ECG.

//Campioni del sensore o sintetici, con istante osservato e indice di epoca.
typedef struct {
    uint64_t index;
    int64_t observed_us;
    int32_t counts;
    uint32_t epoch;
} ecg_input_t;

// Handle della coda di campioni, per la compatibilità con FreeRTOS.
typedef enum { ECG_START, ECG_STOP, ECG_SET_TIME } ecg_command_kind_t;

// Comando inviato al task di acquisizione per avviare o fermare l'acquisizione, o impostare l'orologio.
typedef struct {
    ecg_command_kind_t kind;
    uint32_t id;
    uint32_t seconds;
    int64_t utc_ms;
} ecg_command_t;

// Frame di dati inviato al client, con campione, battito o orologio.
typedef enum { ECG_FRAME_SAMPLE, ECG_FRAME_BEAT, ECG_FRAME_CLOCK } ecg_frame_kind_t;

// Frame di dati inviato al task di elaborazione.
typedef struct {
    ecg_frame_kind_t kind;
    uint64_t index;
    union {
        int32_t counts;
        uint64_t rr_us;
        int64_t utc_ms;
    };
} ecg_frame_t;

// Stato finale dell'elaborazione ECG, inviato al client.
typedef enum { ECG_COMPLETE, ECG_TIMEOUT, ECG_STOPPED, ECG_CLOCK_ERROR } ecg_end_status_t;

// Risultato finale dell'elaborazione ECG, inviato al client.
typedef struct {
    uint32_t id;
    ecg_end_status_t status;
    int64_t utc_ms;
    uint64_t elapsed_us;
    uint64_t samples;
    uint64_t beats;
    uint64_t bpm_tenths;
    uint64_t gaps;
    uint64_t unknown_gaps;
    uint64_t invalid;
    uint64_t export_drops;
} ecg_result_t;

// Struttura di diagnostica del task di acquisizione, inviata al task di elaborazione.
typedef struct {
    uint64_t irq_count;
    uint64_t timeouts;
    uint64_t dropped;
    uint64_t overflows;
    uint64_t reserved_tags;
    unsigned peak_queued;
} ecg_diagnostics_t;

// Struttura di I/O della pipeline ECG, con code per campioni, comandi, frame, risultati e diagnostica.
typedef struct {
    QueueHandle_t samples;
    QueueHandle_t commands;
    QueueHandle_t frames;
    QueueHandle_t results;
    QueueHandle_t diagnostics;
    const char *source;
    enum { ECG_CALIBRATION, ECG_EXTERNAL, ECG_SYNTHETIC } source_mode;
    unsigned queue_capacity;
} ecg_io_t;

void ecg_analysis_task(void *arg);
void ecg_serial_task(void *arg);
