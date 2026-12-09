#pragma once

#include <stdbool.h>
#include <stdint.h>

#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define MAX30003_FIFO_DEPTH 32u

typedef struct {
    uint64_t index;
    int32_t counts;
} max30003_sample_t;

typedef struct {
    max30003_sample_t samples[MAX30003_FIFO_DEPTH];
    unsigned count;
    bool overflow;
    bool reserved_tag;
} max30003_batch_t;

esp_err_t max30003_start(bool internal_calibration, TaskHandle_t owner);
void max30003_read_batch(uint64_t *next_sample, max30003_batch_t *batch);
