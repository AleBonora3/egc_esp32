#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>

#include "esp_err.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#include "ecg_ble.h"
#include "ecg_detector.h"
#include "ecg_pipeline.h"
#include "ecg_sd.h"
#include "max30003.h"

#define ECG_QUEUE_CAPACITY 256u
#define ECG_OUTPUT_CAPACITY 512u

#if defined(CONFIG_ECG_SYNTHETIC_SOURCE)
#define ECG_SOURCE_MODE ECG_SYNTHETIC
static const char source[] = "sintetica";
#elif defined(CONFIG_ECG_BENCH_EXTERNAL_INPUT)
#define ECG_SOURCE_MODE ECG_EXTERNAL
static const char source[] = "esterna";
#else
#define ECG_SOURCE_MODE ECG_CALIBRATION
static const char source[] = "calibrazione";
#endif

static void publish_sample(QueueHandle_t samples, ecg_input_t sample, ecg_diagnostics_t *diag)
{
    if (xQueueSend(samples, &sample, 0) != pdTRUE) {
        ++diag->dropped;
        diag->peak_queued = ECG_QUEUE_CAPACITY;
    }
}

static int32_t synthetic_counts(uint64_t index)
{
    int phase = (int)(index % ECG_SAMPLE_RATE);
    int distance = abs(phase - 80);
    int32_t qrs = distance < 4 ? (4 - distance) * 3000 : 0;
    return qrs + phase / 8;
}

static void acquisition_task(void *arg)
{
    const ecg_io_t *io = arg;
    const bool synthetic = io->source_mode == ECG_SYNTHETIC;
    const bool calibration = io->source_mode == ECG_CALIBRATION;
    if (!synthetic && max30003_start(calibration, xTaskGetCurrentTaskHandle()) != ESP_OK) {
        // Il task di elaborazione può segnalare il timeout al client anche senza sensore.
        vTaskDelete(NULL);
        return;
    }

    uint64_t next_index = 0;
    uint32_t epoch = 0;
    int64_t origin_us = esp_timer_get_time();
    int64_t next_report_us = origin_us + 1000000;
    ecg_diagnostics_t diag = {0};
    for (;;) {
        if (synthetic) {
            vTaskDelay(1);
            int64_t now = esp_timer_get_time();
            uint64_t due = (uint64_t)(now - origin_us) * ECG_SAMPLE_RATE / 1000000u + 1;
            if (due > next_index + ECG_SAMPLE_RATE) {
                next_index = due - ECG_SAMPLE_RATE;
            }
            while (next_index < due) {
                uint64_t index = next_index++;
#ifdef CONFIG_ECG_SYNTHETIC_GAPS
                if (index % 4096 >= 2176 && index % 4096 < 2192) {
                    continue;
                }
#endif
                int64_t at = origin_us + (int64_t)(index * 1000000u / ECG_SAMPLE_RATE);
                publish_sample(io->samples, (ecg_input_t){index, at, synthetic_counts(index), 0}, &diag);
            }
        } else {
            uint32_t notifications = ulTaskNotifyTake(pdTRUE, pdMS_TO_TICKS(40));
            diag.irq_count += notifications;
            diag.timeouts += notifications == 0;

            max30003_batch_t batch;
            max30003_read_batch(&next_index, &batch);
            diag.overflows += batch.overflow;
            diag.reserved_tags += batch.reserved_tag;
            epoch += batch.overflow || batch.reserved_tag;
            int64_t observed = esp_timer_get_time();
            for (unsigned i = 0; i < batch.count; ++i) {
                max30003_sample_t sample = batch.samples[i];
                // Stima l'istante nel blocco FIFO usando la griglia del sensore.
                uint64_t age_us = (next_index - 1 - sample.index) * 1000000u / ECG_SAMPLE_RATE;
                publish_sample(io->samples, (ecg_input_t){sample.index, observed - (int64_t)age_us,
                                             sample.counts, epoch}, &diag);
            }
        }

        unsigned queued = uxQueueMessagesWaiting(io->samples);
        if (queued > diag.peak_queued) {
            diag.peak_queued = queued;
        }
        int64_t now = esp_timer_get_time();
        if (now >= next_report_us) {
            xQueueOverwrite(io->diagnostics, &diag);
            next_report_us = now + 1000000;
        }
    }
}

void app_main(void)
{
    static ecg_io_t io;
    io = (ecg_io_t){
        .samples = xQueueCreate(ECG_QUEUE_CAPACITY, sizeof(ecg_input_t)),
        .commands = xQueueCreate(4, sizeof(ecg_command_t)),
        .frames = xQueueCreate(ECG_OUTPUT_CAPACITY, sizeof(ecg_frame_t)),
        .results = xQueueCreate(1, sizeof(ecg_result_t)),
        .diagnostics = xQueueCreate(1, sizeof(ecg_diagnostics_t)),
        .source = source,
        .source_mode = ECG_SOURCE_MODE,
        .queue_capacity = ECG_QUEUE_CAPACITY,
    };
    ESP_ERROR_CHECK(io.samples && io.commands && io.frames && io.results && io.diagnostics
                    ? ESP_OK : ESP_ERR_NO_MEM);
    ecg_sd_init(io.source_mode);
    ecg_ble_init();
    printf("# ECG ESP32-S3 | %s | %u campioni/s nominali\n", source, ECG_SAMPLE_RATE);
    ESP_ERROR_CHECK(xTaskCreate(ecg_serial_task, "ecg_serial", 4096, &io,
                               tskIDLE_PRIORITY + 1, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(ecg_analysis_task, "ecg_analysis", 4096, &io,
                               tskIDLE_PRIORITY + 2, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
    ESP_ERROR_CHECK(xTaskCreate(acquisition_task, "ecg_acquisition", 4096, &io,
                               tskIDLE_PRIORITY + 3, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM);
}
