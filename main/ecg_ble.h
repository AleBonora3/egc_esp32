#pragma once

#include <stdbool.h>
#include <stddef.h>

void ecg_ble_init(void);
bool ecg_ble_connected_securely(void);
void ecg_ble_confirm(bool accept);
void ecg_ble_forget_bonds(void);
bool ecg_ble_send(char kind, const void *data, size_t length);
