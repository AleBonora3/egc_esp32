#include "ecg_pipeline.h"

#include <string.h>

#include "esp_timer.h"

#include "ecg_clock.h"
#include "ecg_detector.h"
#include "ecg_sd.h"

#define NO_SAMPLES_US 2000000

typedef struct {
    const ecg_io_t *io;
    ecg_result_t result;
    ecg_detector_t detector;
    uint64_t slots;
    uint64_t first_index;
    uint64_t previous_index;
    uint64_t total_rr_us;
    uint64_t rr_count;
    int64_t requested_us;
    int64_t first_us;
    int64_t last_us;
    uint32_t epoch;
} ecg_session_t;

static void send_frame(ecg_session_t *session, const ecg_frame_t *frame)
{
    ecg_sd_frame(frame);
    if (xQueueSend(session->io->frames, frame, 0) != pdTRUE) {
        ++session->result.export_drops;
    }
}

static void report_beat(ecg_session_t *session, const ecg_beat_t *beat)
{
    ++session->result.beats;
    if (beat->rr_us != 0) {
        session->total_rr_us += beat->rr_us;
        ++session->rr_count;
    }
    ecg_frame_t frame = {.kind = ECG_FRAME_BEAT, .index = beat->index, .rr_us = beat->rr_us};
    send_frame(session, &frame);
}

static void finish_segment(ecg_session_t *session)
{
    ecg_beat_t beat;
    while (ecg_detector_finish(&session->detector, &beat)) {
        report_beat(session, &beat);
    }
}

static void end_session(ecg_session_t *session, ecg_end_status_t status, int64_t now)
{
    if (status == ECG_COMPLETE || status == ECG_STOPPED) {
        finish_segment(session);
    }
    ecg_result_t *result = &session->result;
    result->status = status;
    if (result->samples != 0) {
        result->elapsed_us = (uint64_t)(now - session->first_us);
    }
    if (session->total_rr_us != 0) {
        result->bpm_tenths = (600000000u * session->rr_count + session->total_rr_us / 2) /
                             session->total_rr_us;
    }
    xQueueOverwrite(session->io->results, result);
    result->id = 0;
}

static void handle_control(ecg_session_t *session, ecg_clock_t *clock, const ecg_command_t *command)
{
    int64_t now = esp_timer_get_time();
    if (command->kind == ECG_START) {
        const ecg_io_t *io = session->io;
        memset(session, 0, sizeof(*session));
        session->io = io;
        session->result.id = command->id;
        session->slots = (uint64_t)command->seconds * ECG_SAMPLE_RATE;
        session->requested_us = now;
        session->last_us = now;
        if (command->utc_ms != 0 && !ecg_clock_sync(clock, command->utc_ms)) {
            end_session(session, ECG_CLOCK_ERROR, now);
        }
    } else if (command->kind == ECG_STOP && command->id == session->result.id) {
        end_session(session, ECG_STOPPED, now);
    } else if (command->kind == ECG_SET_TIME) {
        bool synced = ecg_clock_sync(clock, command->utc_ms);
        ecg_frame_t frame = {.kind = ECG_FRAME_CLOCK, .utc_ms = synced ? command->utc_ms : 0};
        // La risposta a un comando orario non fa parte dei dati ECG esportati.
        xQueueSend(session->io->frames, &frame, 0);
    }
}

static void process_sample(ecg_session_t *session, const ecg_clock_t *clock, const ecg_input_t *sample)
{
    bool first = session->result.samples == 0;
    if (first) {
        if (sample->observed_us < session->requested_us ||
            (session->io->source_mode == ECG_SYNTHETIC && sample->index % ECG_SAMPLE_RATE != 0)) {
            return;
        }
        session->first_index = sample->index;
        session->first_us = sample->observed_us;
        // Un nuovo settimeofday cambia l'ora di sistema, non l'inizio già registrato.
        session->result.utc_ms = ecg_clock_at(clock, sample->observed_us);
        ecg_sd_start(session->result.id, session->result.utc_ms);
    } else if (sample->index != session->previous_index + 1 || sample->epoch != session->epoch) {
        ++session->result.gaps;
        session->result.unknown_gaps += (uint32_t)(sample->epoch - session->epoch);
        finish_segment(session);
        ecg_sd_gap(sample->index - session->first_index, sample->epoch - session->epoch);
        memset(&session->detector, 0, sizeof(session->detector));
    }

    uint64_t index = sample->index - session->first_index;
    int64_t now = esp_timer_get_time();
    if (index >= session->slots) {
        end_session(session, ECG_COMPLETE, now);
        return;
    }

    session->previous_index = sample->index;
    session->epoch = sample->epoch;
    session->last_us = sample->observed_us;
    ++session->result.samples;
    ecg_frame_t frame = {.kind = ECG_FRAME_SAMPLE, .index = index, .counts = sample->counts};
    send_frame(session, &frame);

    if (sample->counts <= -131072 || sample->counts >= 131071) {
        ++session->result.invalid;
        finish_segment(session);
        memset(&session->detector, 0, sizeof(session->detector));
    } else if (session->io->source_mode != ECG_CALIBRATION) {
        ecg_beat_t beat;
        if (ecg_detector_feed(&session->detector, index, sample->counts, &beat)) {
            report_beat(session, &beat);
        }
    }
    if (index + 1 == session->slots) {
        end_session(session, ECG_COMPLETE, now);
    }
}

void ecg_analysis_task(void *arg)
{
    const ecg_io_t *io = arg;
    // Un solo task di analisi. I buffer del detector risiedono in RAM statica.
    static ecg_session_t session;
    session.io = io;
    ecg_clock_t clock = {0};
    for (;;) {
        ecg_command_t command;
        while (xQueueReceive(io->commands, &command, 0) == pdTRUE) {
            handle_control(&session, &clock, &command);
        }
        ecg_input_t sample;
        bool received = xQueueReceive(io->samples, &sample, pdMS_TO_TICKS(20)) == pdTRUE;
        if (session.result.id == 0) {
            continue;
        }
        if (received) {
            process_sample(&session, &clock, &sample);
        }
        int64_t now = esp_timer_get_time();
        if (session.result.id != 0 && now - session.last_us >= NO_SAMPLES_US) {
            end_session(&session, ECG_TIMEOUT, now);
        }
    }
}
