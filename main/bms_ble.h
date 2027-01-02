/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 Borman22 */

#pragma once

#include <stdint.h>
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    uint16_t cell_voltage[8];    // mV
    uint16_t cell_resistance[8]; // mOhm
    uint16_t avg_voltage;        // mV
    uint16_t battery_voltage;    // mV
    uint8_t  soc;                // %
    uint16_t temp1;              // 0.1 °C
    uint16_t temp2;              // 0.1 °C
    uint16_t temp_mos;           // 0.1 °C
    uint32_t cap_remain;         // mAh
    uint32_t cap_full;           // mAh
    int32_t  power;              // mW
    int32_t  current;            // mA
    int8_t   balancer_enabled;   // настройка BMS: 1/0, -1 — кадр настроек ещё не получен
    uint8_t  balancing;          // 0 — не балансирует, 1 — заряжающая, 2 — разряжающая
    int16_t  balance_current;    // mA
    uint32_t errors;             // биты тревог BMS, 0 — тревог нет
    uint8_t  charge_mos;         // ключ заряда внутри BMS: 1 — включён
    uint8_t  discharge_mos;      // ключ разряда внутри BMS: 1 — включён
    bool     valid;
} bms_data_t;

void bms_ble_init(void);
void bms_get_data(bms_data_t *out);

/* Настройки самой BMS (только чтение) в виде JSON. Значения — в единицах протокола,
 * перевод и подписи — на странице. Пока кадр настроек не получен: {"valid":false}. */
int bms_settings_to_json(char *dst, size_t max_len);

/* ── BLE device scan ─────────────────────────────────────────────────────── */

#define BLE_SEEN_MAX 20

typedef struct {
    char   addr[18];    /* "AA:BB:CC:DD:EE:FF" */
    char   name[32];    /* из advertising data, пусто если не известно */
    int8_t rssi;
    bool   is_jk_bms;  /* true если UUID 0xFFE0 в adv data или имя "JK-..." */
} ble_seen_t;

/* Вернуть список устройств замеченных при сканировании.
 * Возвращает количество записанных элементов (не более max_count). */
int bms_get_seen_devices(ble_seen_t *out, int max_count);
