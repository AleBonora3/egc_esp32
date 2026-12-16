#include "ecg_pipeline.h"
#include "ecg_ble.h"
#include "ecg_sd.h"
#include "esp_random.h"

#include <errno.h>
#include <inttypes.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include "esp_timer.h"

static bool read_number(char **cursor, uint64_t limit, uint64_t *value)
{
    char *start = *cursor;
    if (*start < '0' || *start > '9') {
        return false;
    }

    char *end;
    errno = 0;
    uint64_t number = strtoull(start, &end, 10);
    if (errno == ERANGE || number > limit || (*end != ' ' && *end != '\0')) {
        return false;
    }
    *value = number;
    *cursor = *end == ' ' ? end + 1 : end;
    return true;
}

static void handle_command(const ecg_io_t *io, char *line, uint32_t *active_id)
{
    ecg_command_t command = {0};
    uint64_t id = 0, seconds = 0, utc_ms = 0;
    char *args;

    if (line[1] == '\0' && strchr("yYnN", line[0])) {
        ecg_ble_confirm(line[0] == 'y' || line[0] == 'Y');
        return;
    }
    if (strcmp(line, "BLE FORGET") == 0) {
        ecg_ble_forget_bonds();
        return;
    }
    if (strcmp(line, "ECG STATUS") == 0) {
        printf("# ECG READY 1 %s\n", io->source);
        return;
    }
    if (strncmp(line, "ECG START ", 10) == 0) {
        args = line + 10;
        if (!read_number(&args, UINT32_MAX, &id) || id == 0 ||
            !read_number(&args, UINT32_MAX, &seconds) || seconds == 0 ||
            !read_number(&args, INT64_MAX, &utc_ms) || *args != '\0') {
            puts("# ECG ERROR invalid_start");
            return;
        }
        if (*active_id != 0) {
            printf("# ECG BUSY %" PRIu32 "\n", *active_id);
            return;
        }
        command = (ecg_command_t){ECG_START, (uint32_t)id, (uint32_t)seconds, (int64_t)utc_ms};
    } else if (strncmp(line, "ECG STOP ", 9) == 0) {
        args = line + 9;
        if (!read_number(&args, UINT32_MAX, &id) || id == 0 || *args != '\0' ||
            id != *active_id) {
            return;
        }
        command = (ecg_command_t){.kind = ECG_STOP, .id = (uint32_t)id};
    } else if (strncmp(line, "ECG TIME ", 9) == 0) {
        args = line + 9;
        if (!read_number(&args, INT64_MAX, &utc_ms) || *args != '\0') {
            puts("# ECG ERROR invalid_time");
            return;
        }
        command = (ecg_command_t){.kind = ECG_SET_TIME, .utc_ms = (int64_t)utc_ms};
    } else {
        return;
    }

    if (command.kind == ECG_START && !ecg_sd_claim()) {
        puts("# ECG ERROR sd_transfer_busy");
        return;
    }
    if (xQueueSend(io->commands, &command, 0) != pdTRUE) {
        if (command.kind == ECG_START) {
            ecg_sd_release();
        }
        puts("# ECG ERROR command_queue_full");
    } else if (command.kind == ECG_START) {
        *active_id = command.id;
        printf("# ECG BEGIN %" PRIu32 "\n", command.id);
    }
}

static void print_frame(const ecg_frame_t *frame)
{
    if (frame->kind == ECG_FRAME_SAMPLE) {
        printf("S,%" PRIu64 ",%" PRId32 "\n", frame->index, frame->counts);
    } else if (frame->kind == ECG_FRAME_BEAT) {
        printf("R,%" PRIu64 ",%" PRIu64 "\n", frame->index, frame->rr_us);
    } else {
        printf("# ECG TIME %" PRId64 "\n", frame->utc_ms);
    }
}

static void print_result(const ecg_result_t *result)
{
    static const char *const statuses[] = {
        [ECG_COMPLETE] = "complete", [ECG_TIMEOUT] = "timeout",
        [ECG_STOPPED] = "stopped", [ECG_CLOCK_ERROR] = "clock_error",
    };
    printf("# ECG END %" PRIu32 " %" PRId64 " %" PRIu64 " %" PRIu64 " %" PRIu64
           " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %" PRIu64 " %s\n",
           result->id, result->utc_ms, result->elapsed_us, result->samples, result->beats,
           result->bpm_tenths, result->gaps, result->unknown_gaps, result->invalid,
           result->export_drops, statuses[result->status]);
}

void ecg_serial_task(void *arg)
{
    const ecg_io_t *io = arg;
    char command_line[80];
    size_t used = 0;
    bool discard_line = false;
    uint32_t active_id = 0;
    int64_t next_status_us = 0;
    ecg_result_t result = {0};
    bool local = CONFIG_ECG_SD_AUTOSTART_SECONDS > 0;
    if (local) {
        snprintf(command_line, sizeof(command_line), "ECG START %" PRIu32 " %u 0",
                 esp_random() | 1u, (unsigned)CONFIG_ECG_SD_AUTOSTART_SECONDS);
        handle_command(io, command_line, &active_id);
    }

    for (;;) {
        // La console ESP-IDF usa letture non bloccanti nella configurazione standard.
        char input[64];
        ssize_t length = read(STDIN_FILENO, input, sizeof(input));
        for (ssize_t i = 0; i < length; ++i) {
            char byte = input[i];
            if (byte == '\n' || byte == '\r') {
                if (!discard_line && used != 0) {
                    command_line[used] = '\0';
                    handle_command(io, command_line, &active_id);
                }
                used = 0;
                discard_line = false;
            } else if (byte < ' ' || byte > '~' || used == sizeof(command_line) - 1) {
                discard_line = true;
            } else if (!discard_line) {
                command_line[used++] = byte;
            }
        }

        ecg_frame_t frame;
        if (xQueueReceive(io->frames, &frame, pdMS_TO_TICKS(20)) == pdTRUE) {
            if (!local || frame.kind == ECG_FRAME_CLOCK) {
                print_frame(&frame);
            }
        }

        if (result.id == 0) {
            xQueueReceive(io->results, &result, 0);
        }
        // L'elaborazione pubblica il risultato solo dopo aver accodato tutti i frame.
        if (result.id != 0 && uxQueueMessagesWaiting(io->frames) == 0) {
            ecg_sd_finish(&result);
            ecg_sd_release();
            print_result(&result);
            local = false;
            result.id = 0;
            active_id = 0;
        }

        int64_t now = esp_timer_get_time();
        // A riposo lasciamo leggibili il confronto numerico e l'esito BLE.
        // Una registrazione USB resta indipendente dal collegamento radio.
        if (active_id == 0 && !ecg_ble_connected_securely()) {
            next_status_us = now + 5000000;
            continue;
        }
        if (active_id != 0 && next_status_us > now + 1000000) {
            next_status_us = now;
        }
        if (now >= next_status_us) {
            printf("# ECG READY 1 %s\n", io->source);
            ecg_diagnostics_t diag;
            if (xQueueReceive(io->diagnostics, &diag, 0) == pdTRUE) {
                printf("# IRQ: fronti=%" PRIu64 " letture_timeout=%" PRIu64 "\n",
                       diag.irq_count, diag.timeouts);
                printf("# CODA: picco_osservato=%u/%u scartati=%" PRIu64
                       " overflow_fifo=%" PRIu64 " tag_riservati=%" PRIu64 "\n",
                       diag.peak_queued, io->queue_capacity, diag.dropped, diag.overflows,
                       diag.reserved_tags);
            }
            next_status_us = now + 1000000;
        }
    }
}
