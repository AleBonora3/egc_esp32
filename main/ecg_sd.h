#pragma once

#include "ecg_pipeline.h"

void ecg_sd_init(unsigned source);
bool ecg_sd_claim(void);
void ecg_sd_release(void);
bool ecg_sd_request(bool list, uint32_t file_id);
void ecg_sd_start(uint32_t id, int64_t utc_ms);
void ecg_sd_frame(const ecg_frame_t *frame);
void ecg_sd_gap(uint64_t index, uint32_t unknown);
void ecg_sd_finish(const ecg_result_t *result);
