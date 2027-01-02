/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (c) 2026 Borman22 */

#include "bms_ble.h"
#include "config.h"

#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "esp_bt.h"
#include "esp_bt_main.h"
#include "esp_gap_ble_api.h"
#include "esp_gattc_api.h"
#include "esp_gatt_defs.h"
#include "esp_bt_defs.h"

static const char *TAG = "bms_ble";

#define BUFFER_SIZE     512
#define SETTINGS_LEN    300     /* длина кадра настроек */
#define BMS_SVC_UUID16  0xffe0
#define BMS_CHR_UUID16  0xffe1
#define PROFILE_APP_ID  0

/*
 * Команды инициализации JK-BMS, захвачены из официального приложения.
 * CMD_INIT     — первичная инициализация, без неё BMS игнорирует последующие команды.
 * CMD_GET_INFO — запрос потоковых данных; без него стриминг останавливается ~через 50 фреймов.
 * Обе команды пишутся в характеристику FFE1 до записи CCCD.
 */
static const uint8_t CMD_INIT[20]     = {0xaa,0x55,0x90,0xeb,0x97,0x00,0xdf,0x52,0x88,0x67,0x9d,0x0a,0x09,0x6b,0x9a,0xf6,0x70,0x9a,0x17,0xfd};
static const uint8_t CMD_GET_INFO[20] = {0xaa,0x55,0x90,0xeb,0x96,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10};

/* Состояние GATT-соединения. Меняется в callback-ах Bluedroid, читается из cmd_task. */
static esp_gatt_if_t       s_gattc_if         = ESP_GATT_IF_NONE;
static uint16_t            s_conn_id          = 0;
static esp_bd_addr_t       s_remote_bda;
static esp_ble_addr_type_t s_remote_addr_type = BLE_ADDR_TYPE_PUBLIC;
static uint16_t            s_svc_start        = 0;
static uint16_t            s_svc_end          = 0;
static uint16_t            s_chr_handle       = 0;
static uint16_t            s_cccd_handle      = 0;
static bool                s_connecting       = false;  /* open отправлен, ответа ещё нет — не открывать повторно */
static bool                s_connected        = false;

/* Фрейм JK-BMS приходит несколькими notify-пакетами; здесь он накапливается целиком */
static uint8_t  s_buf[BUFFER_SIZE];
static size_t   s_buf_idx     = 0;
static uint32_t s_parse_count = 0;  /* успешно разобранных фреймов — по нему работает watchdog */
static uint32_t s_notif_count = 0;  /* принятых notify-пакетов (только для отладки) */
static int8_t   s_balancer_enabled = -1; /* из кадра настроек, -1 — ещё не получен */
static uint8_t  s_settings[SETTINGS_LEN]; /* последний кадр настроек, под s_mutex; действителен при s_balancer_enabled >= 0 */
static uint8_t  s_seen_types  = 0;  /* биты уже встреченных типов кадров (для лога) */

/* Последние данные BMS и список замеченных устройств; оба под одним мьютексом.
 * Мьютекс здесь допустим: callback-и Bluedroid и читатели — обычные задачи. */
static bms_data_t        s_data  = {0};
static SemaphoreHandle_t s_mutex;

static ble_seen_t s_seen[BLE_SEEN_MAX];
static int        s_seen_count = 0;

/* Активный скан: имя устройства (в том числе название JK-BMS) обычно лежит не в самой
 * рекламе, а в ответе на scan request, при пассивном скане его не видно.
 * Окно 80 мс из интервала 100 мс оставляет радио время для WiFi. */
static esp_ble_scan_params_t s_scan_params = {
    .scan_type          = BLE_SCAN_TYPE_ACTIVE,
    .own_addr_type      = BLE_ADDR_TYPE_PUBLIC,
    .scan_filter_policy = BLE_SCAN_FILTER_ALLOW_ALL,
    .scan_interval      = 0x00A0,
    .scan_window        = 0x0050,
    .scan_duplicate     = BLE_SCAN_DUPLICATE_DISABLE,
};

static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param);
static void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                 esp_ble_gattc_cb_param_t *param);
static void cmd_task(void *arg);

// ─── Тревоги BMS ──────────────────────────────────────────────────────────────

/* Названия битов — по syssi/esphome-jk-bms. NULL — бит не показываем:
 * 3 («аномалия датчика тока») BMS выставляет регулярно и без причины. */
static const char *const ERROR_NAMES[32] = {
    "Wire resistance", "MOSFET overtemperature", "Cell count mismatch", NULL,
    "Battery fully charged", "Pack overvoltage", "Charge overcurrent", "Charge short circuit",
    "Charge overtemperature", "Charge undertemperature", "Coprocessor communication error", "Cell undervoltage",
    "Pack undervoltage", "Discharge overcurrent", "Discharge short circuit", "Discharge overtemperature",
    "Charge MOSFET abnormal", "Discharge MOSFET abnormal", "GPS disconnected", "Modify password",
    "Discharge on failed", "Battery overtemperature", "Temperature sensor anomaly", "PL module anomaly",
    "SCP release failed", "Discharge OCP II", "Discharge OCP III", "Discharge undertemperature",
    "GPS remote lock",
};

/* Ток и крайние ячейки для строк лога о событиях BMS. Саму причину отключения BMS
 * не сообщает, поэтому по этим значениям можно понять, при каком токе и напряжении
 * оно произошло. Номера ячеек — с 1, как на странице. */
static void format_context(char *dst, size_t len, const bms_data_t *d)
{
    int hi = -1, lo = -1;
    for (int i = 0; i < 8; i++) {
        if (d->cell_voltage[i] == 0) continue;
        if (hi < 0 || d->cell_voltage[i] > d->cell_voltage[hi]) hi = i;
        if (lo < 0 || d->cell_voltage[i] < d->cell_voltage[lo]) lo = i;
    }
    if (hi < 0) { dst[0] = '\0'; return; }
    snprintf(dst, len, "current %ld mA, cell max %u mV #%d, min %u mV #%d",
             (long)d->current, d->cell_voltage[hi], hi + 1, d->cell_voltage[lo], lo + 1);
}

/* Состояние ключей заряда и разряда внутри BMS (не путать с нашим реле).
 * *prev = -1 до первого кадра, поэтому начальное состояние тоже попадает в лог. */
static void log_mosfet(const char *name, int8_t *prev, uint8_t now, const char *ctx)
{
    int8_t on = now ? 1 : 0;
    if (on == *prev) return;
    *prev = on;
    if (on) ESP_LOGI(TAG, "BMS %s MOSFET: on (%s)", name, ctx);
    else    ESP_LOGW(TAG, "BMS %s MOSFET: off (%s)", name, ctx);
}

/* В лог пишутся только изменения: появление и снятие каждой тревоги */
static void log_errors(uint32_t now, const char *ctx)
{
    static uint32_t prev = 0;
    uint32_t changed = now ^ prev;
    prev = now;
    for (int i = 0; changed; i++, changed >>= 1) {
        if (!(changed & 1) || i == 3) continue;
        const char *name = ERROR_NAMES[i] ? ERROR_NAMES[i] : "unknown";
        if (now & (1UL << i)) ESP_LOGW(TAG, "BMS alarm: %s (bit %d) (%s)", name, i, ctx);
        else                  ESP_LOGI(TAG, "BMS alarm cleared: %s (bit %d) (%s)", name, i, ctx);
    }
}

// ─── Buffer parsing ───────────────────────────────────────────────────────────

/*
 * Раскладка фрейма JK-BMS (смещения в байтах, little-endian если не указано иное).
 * Смещения получены реверс-инжинирингом захваченных пакетов BLE.
 *
 *  4        — тип кадра: 0x01 настройки, 0x02 данные ячеек, 0x03 сведения об устройстве
 *
 * Кадр настроек (0x01):
 *  126      — переключатель балансира (1 байт, 0/1)
 *
 * Кадр данных ячеек (0x02):
 *  166      — биты тревог         (4 байта)
 *  170      — ток балансировки     (2 байта, signed, mA)
 *  172      — состояние балансира  (1 байт: 0 выкл, 1 заряжающая, 2 разряжающая)
 *  198/199  — ключи заряда / разряда BMS (1 байт, 0/1)
 *  6        — cell_voltage[0..7]  (2 байта каждый, шаг 2)
 *  74       — avg_voltage          (2 байта)
 *  80       — cell_resistance[0..7] (2 байта каждый, шаг 2)
 *  150      — battery_voltage      (2 байта)
 *  154      — power                (4 байта, signed)
 *  158      — current              (4 байта, signed)
 *  162/164  — temp1 / temp2        (2 байта, 0.1°C)
 *  173      — soc                  (1 байт, %)
 *  174/178  — cap_remain / cap_full (4 байта, mAh)
 *  254      — temp_mos             (2 байта, 0.1°C)
 */
static void parse_buffer(void)
{
    /* Фрейм короче 256 байт неполный: последнее нужное поле (temp_mos) лежит по смещению 254 */
    if (s_buf_idx < 256) return;

    const uint8_t *b = s_buf;
    uint8_t type = b[4];

    /* По разу на соединение: видно, какие кадры реально присылает BMS */
    if (type < 8 && !(s_seen_types & (1 << type))) {
        s_seen_types |= 1 << type;
        ESP_LOGI(TAG, "Frame type 0x%02X, %u bytes", type, (unsigned)s_buf_idx);
    }

    if (type == 0x01) {
        if (s_buf_idx < SETTINGS_LEN) return;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        memcpy(s_settings, b, SETTINGS_LEN);
        xSemaphoreGive(s_mutex);
        s_balancer_enabled = b[126] ? 1 : 0;
        ESP_LOGI(TAG, "Balancer switch: %s", s_balancer_enabled ? "on" : "off");
        return;
    }
    if (type != 0x02) return;

    bms_data_t d = {0};
    d.balancer_enabled = s_balancer_enabled;
    d.balance_current  = (int16_t)(b[170] | (b[171] << 8));
    d.balancing        = b[172];
    d.charge_mos       = b[198] ? 1 : 0;
    d.discharge_mos    = b[199] ? 1 : 0;
    d.errors = (uint32_t)b[166] | ((uint32_t)b[167] << 8) | ((uint32_t)b[168] << 16) | ((uint32_t)b[169] << 24);

    for (int i = 0; i < 8; i++) {
        d.cell_voltage[i]    = b[6  + i * 2] | (b[7  + i * 2] << 8);
        d.cell_resistance[i] = b[80 + i * 2] | (b[81 + i * 2] << 8);
    }

    d.avg_voltage     = b[74]  | (b[75]  << 8);
    d.battery_voltage = b[150] | (b[151] << 8);
    d.soc             = b[173];
    d.temp1           = b[162] | (b[163] << 8);
    d.temp2           = b[164] | (b[165] << 8);
    d.temp_mos        = b[254] | (b[255] << 8);
    d.cap_remain = (uint32_t)b[174] | ((uint32_t)b[175] << 8) | ((uint32_t)b[176] << 16) | ((uint32_t)b[177] << 24);
    d.cap_full   = (uint32_t)b[178] | ((uint32_t)b[179] << 8) | ((uint32_t)b[180] << 16) | ((uint32_t)b[181] << 24);
    d.power      = (int32_t)((uint32_t)b[154] | ((uint32_t)b[155] << 8) | ((uint32_t)b[156] << 16) | ((uint32_t)b[157] << 24));
    d.current    = (int32_t)((uint32_t)b[158] | ((uint32_t)b[159] << 8) | ((uint32_t)b[160] << 16) | ((uint32_t)b[161] << 24));
    /* BMS иногда кодирует знак тока и мощности независимо — выравниваем */
    if (d.current < 0 && d.power > 0) d.power = -d.power;

    /* Диапазон 1–60 В охватывает все продуктовые линейки JK-BMS; вне диапазона — мусор */
    if (d.battery_voltage < 1000 || d.battery_voltage > 60000) return;
    d.valid = true;
    /* Значения из предыдущего кадра: к моменту отключения ток в новом уже может быть нулевым.
       s_data пишет только этот поток, поэтому читаем без мьютекса. */
    static int8_t charge_mos = -1, discharge_mos = -1;
    char ctx[80];
    format_context(ctx, sizeof(ctx), s_data.valid ? &s_data : &d);
    log_mosfet("charge", &charge_mos, d.charge_mos, ctx);
    log_mosfet("discharge", &discharge_mos, d.discharge_mos, ctx);
    log_errors(d.errors, ctx);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_data = d;
    xSemaphoreGive(s_mutex);

    ++s_parse_count;
}

/*
 * Фрейм не имеет признака конца, поэтому его граница определяется по началу
 * следующего: увидели заголовок → разбираем то, что накопили, и начинаем заново.
 * Последствие: данные обновляются с задержкой в один фрейм (~500 мс).
 */
static void handle_notification(const uint8_t *data, uint16_t len)
{
    /* 55 AA EB 90 — сигнатура начала нового фрейма JK-BMS.
     * При её появлении парсим накопленный предыдущий фрейм и сбрасываем буфер. */
    if (len >= 4 && data[0] == 0x55 && data[1] == 0xAA &&
        data[2] == 0xEB && data[3] == 0x90) {
        if (s_buf_idx > 0) parse_buffer();
        s_buf_idx = 0;
    }
    if (s_buf_idx + len <= BUFFER_SIZE) {
        memcpy(s_buf + s_buf_idx, data, len);
        s_buf_idx += len;
    } else {
        ESP_LOGW(TAG, "Buffer overflow, dropping fragment");
    }
}

// ─── Init commands + watchdog task ───────────────────────────────────────────

/*
 * Запускается после регистрации notify. Выполняет обязательную последовательность
 * из CLAUDE.md (INIT → GET_INFO → CCCD), затем остаётся сторожем потока данных.
 * После каждой паузы проверяем s_connected: если связь пропала, пока мы ждали,
 * писать в закрытое соединение нельзя — задача тихо завершается.
 */
static void cmd_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(200)); /* BMS нужно время обработать подключение */
    if (!s_connected) { vTaskDelete(NULL); return; }

    esp_ble_gattc_write_char(s_gattc_if, s_conn_id, s_chr_handle,
                              sizeof(CMD_INIT), (uint8_t *)CMD_INIT,
                              ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);

    vTaskDelay(pdMS_TO_TICKS(500)); /* ждём подтверждения CMD_INIT перед следующей командой */
    if (!s_connected) { vTaskDelete(NULL); return; }

    esp_ble_gattc_write_char(s_gattc_if, s_conn_id, s_chr_handle,
                              sizeof(CMD_GET_INFO), (uint8_t *)CMD_GET_INFO,
                              ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);

    vTaskDelay(pdMS_TO_TICKS(1000)); /* ждём пока BMS начнёт стриминг перед записью CCCD */
    if (!s_connected) { vTaskDelete(NULL); return; }

    if (s_cccd_handle != 0) {
        uint8_t notify_en[] = {0x01, 0x00};
        ESP_LOGI(TAG, "Writing CCCD (enable notify)");
        esp_ble_gattc_write_char_descr(s_gattc_if, s_conn_id, s_cccd_handle,
                                       sizeof(notify_en), notify_en,
                                       ESP_GATT_WRITE_TYPE_NO_RSP, ESP_GATT_AUTH_REQ_NONE);
    }

    /* Watchdog: BMS иногда молча перестаёт слать данные при живом соединении.
       Если за 5 с не разобрано ни одного нового фрейма — рвём связь; DISCONNECT_EVT
       запустит скан и переподключение. */
    uint32_t last_count = s_parse_count;
    int settings_retries = 0;
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(5000));
        if (!s_connected) break;

        /* Кадр настроек BMS присылает в ответ на GET_INFO. Первый запрос ушёл до CCCD,
           и ответ мог потеряться — повторяем тот же запрос на чтение, не больше 3 раз. */
        if (s_balancer_enabled < 0 && settings_retries < 3) {
            settings_retries++;
            ESP_LOGI(TAG, "No settings frame yet, requesting again (%d)", settings_retries);
            esp_ble_gattc_write_char(s_gattc_if, s_conn_id, s_chr_handle,
                                      sizeof(CMD_GET_INFO), (uint8_t *)CMD_GET_INFO,
                                      ESP_GATT_WRITE_TYPE_RSP, ESP_GATT_AUTH_REQ_NONE);
        }

        if (s_parse_count == last_count) {
            ESP_LOGW(TAG, "Stream stopped after %lu frames, reconnecting",
                     (unsigned long)s_parse_count);
            esp_ble_gattc_close(s_gattc_if, s_conn_id);
            break;
        }
        ESP_LOGD(TAG, "Watchdog: notif=%lu parse=%lu",
                 (unsigned long)s_notif_count, (unsigned long)s_parse_count);
        last_count = s_parse_count;
    }
    vTaskDelete(NULL);
}

// ─── Seen device tracking ─────────────────────────────────────────────────────

/*
 * Разбор рекламного пакета: он состоит из блоков [длина][тип][данные].
 * Достаём имя (типы 0x08/0x09) и признак JK-BMS — сервис FFE0 в списке 16-битных
 * UUID (0x02/0x03) либо имя на «JK-» / «JK_». Нужно только для подсказки в интерфейсе,
 * подключение выполняется по MAC из настроек.
 */
static void parse_adv_data(const uint8_t *adv, uint8_t adv_len,
                            char *name_out, bool *is_jk_out)
{
    *is_jk_out = false;
    name_out[0] = '\0';

    for (int i = 0; i < adv_len; ) {
        uint8_t len  = adv[i];
        if (len == 0 || i + len >= adv_len) break;
        uint8_t type = adv[i + 1];

        if (type == 0x08 || type == 0x09) {
            /* Local Name */
            int nlen = len - 1;
            if (nlen > 31) nlen = 31;
            memcpy(name_out, &adv[i + 2], nlen);
            name_out[nlen] = '\0';
        } else if (type == 0x02 || type == 0x03) {
            /* 16-bit Service UUID list */
            for (int j = 0; j + 1 < len - 1; j += 2) {
                uint16_t uuid = adv[i + 2 + j] | ((uint16_t)adv[i + 3 + j] << 8);
                if (uuid == 0xFFE0) *is_jk_out = true;
            }
        }
        i += len + 1;
    }

    /* Дополнительно: имя начинается с "JK-" или "JK_" */
    if (!*is_jk_out && (strncmp(name_out, "JK-", 3) == 0 || strncmp(name_out, "JK_", 3) == 0))
        *is_jk_out = true;
}

/* Добавить или обновить устройство в списке замеченных (ключ — MAC). При переполнении новые игнорируются. */
static void seen_update(const esp_ble_gap_cb_param_t *p)
{
    const uint8_t *bda = p->scan_rst.bda;
    char addr[18];
    snprintf(addr, sizeof(addr), "%02X:%02X:%02X:%02X:%02X:%02X",
             bda[0], bda[1], bda[2], bda[3], bda[4], bda[5]);

    char  name[32];
    bool  is_jk;
    /* Ответ на scan request лежит в том же буфере сразу после рекламы */
    parse_adv_data(p->scan_rst.ble_adv, p->scan_rst.adv_data_len + p->scan_rst.scan_rsp_len,
                   name, &is_jk);

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    /* Найти уже существующую запись по адресу */
    for (int i = 0; i < s_seen_count; i++) {
        if (strcmp(s_seen[i].addr, addr) == 0) {
            s_seen[i].rssi = p->scan_rst.rssi;
            if (name[0]) strlcpy(s_seen[i].name, name, sizeof(s_seen[i].name));
            if (is_jk) s_seen[i].is_jk_bms = true;
            xSemaphoreGive(s_mutex);
            return;
        }
    }

    /* Новое устройство */
    if (s_seen_count < BLE_SEEN_MAX) {
        ble_seen_t *e = &s_seen[s_seen_count++];
        strlcpy(e->addr, addr, sizeof(e->addr));
        strlcpy(e->name, name, sizeof(e->name));
        e->rssi      = p->scan_rst.rssi;
        e->is_jk_bms = is_jk;
    }

    xSemaphoreGive(s_mutex);
}

// ─── GAP event handler ────────────────────────────────────────────────────────

static void gap_event_handler(esp_gap_ble_cb_event_t event, esp_ble_gap_cb_param_t *param)
{
    switch (event) {

    case ESP_GAP_BLE_SCAN_PARAM_SET_COMPLETE_EVT:
        ESP_LOGI(TAG, "Scanning for BMS...");
        esp_ble_gap_start_scanning(0);
        break;

    case ESP_GAP_BLE_SCAN_RESULT_EVT:
        if (param->scan_rst.search_evt == ESP_GAP_SEARCH_INQ_RES_EVT) {
            seen_update(param);
            /* Нашли устройство с MAC из настроек: останавливаем скан и подключаемся.
               s_connecting защищает от повторного open, пока приходят новые пакеты рекламы. */
            const app_config_t *cfg = settings_get();
            if (!s_connecting && cfg->bms_addr_set &&
                memcmp(param->scan_rst.bda, cfg->bms_addr, sizeof(esp_bd_addr_t)) == 0) {
                s_connecting = true;
                esp_ble_gap_stop_scanning();
                memcpy(s_remote_bda, param->scan_rst.bda, sizeof(esp_bd_addr_t));
                s_remote_addr_type = param->scan_rst.ble_addr_type;
                ESP_LOGI(TAG, "Found BMS, connecting...");
                esp_ble_gattc_open(s_gattc_if, s_remote_bda, s_remote_addr_type, true);
            }
        }
        break;

    default:
        break;
    }
}

// ─── GATTC event handler ──────────────────────────────────────────────────────

static void gattc_event_handler(esp_gattc_cb_event_t event, esp_gatt_if_t gattc_if,
                                  esp_ble_gattc_cb_param_t *param)
{
    switch (event) {

    /*
     * Цепочка подключения (каждый шаг — отдельное событие):
     * REG → скан → OPEN → MTU → поиск сервиса FFE0 → поиск характеристики FFE1 и её CCCD
     * → register_for_notify → cmd_task. Любая неудача закрывает соединение,
     * и DISCONNECT_EVT снова запускает скан.
     */
    case ESP_GATTC_REG_EVT:
        s_gattc_if = gattc_if;
        esp_ble_gap_set_scan_params(&s_scan_params);
        break;

    case ESP_GATTC_OPEN_EVT:
        s_connecting = false;
        /* Подключиться не удалось — возвращаемся к сканированию */
        if (param->open.status != ESP_GATT_OK) {
            ESP_LOGW(TAG, "Connect failed (%d), scanning again", param->open.status);
            esp_ble_gap_set_scan_params(&s_scan_params);
            break;
        }
        s_conn_id   = param->open.conn_id;
        s_connected = true;
        ESP_LOGI(TAG, "Connected to BMS");
        esp_ble_gattc_send_mtu_req(gattc_if, s_conn_id);
        break;

    case ESP_GATTC_CFG_MTU_EVT:
        ESP_LOGI(TAG, "MTU=%u", param->cfg_mtu.mtu);
        {
            esp_bt_uuid_t svc_uuid = {
                .len = ESP_UUID_LEN_16,
                .uuid = { .uuid16 = BMS_SVC_UUID16 },
            };
            esp_ble_gattc_search_service(gattc_if, param->cfg_mtu.conn_id, &svc_uuid);
        }
        break;

    case ESP_GATTC_SEARCH_RES_EVT:
        if (param->search_res.srvc_id.uuid.len == ESP_UUID_LEN_16 &&
            param->search_res.srvc_id.uuid.uuid.uuid16 == BMS_SVC_UUID16) {
            s_svc_start = param->search_res.start_handle;
            s_svc_end   = param->search_res.end_handle;
            ESP_LOGI(TAG, "FFE0 svc 0x%04x-0x%04x", s_svc_start, s_svc_end);
        }
        break;

    case ESP_GATTC_SEARCH_CMPL_EVT:
        if (param->search_cmpl.status != ESP_GATT_OK || s_svc_start == 0) {
            ESP_LOGE(TAG, "FFE0 service not found");
            esp_ble_gattc_close(gattc_if, param->search_cmpl.conn_id);
            break;
        }
        {
            esp_bt_uuid_t chr_uuid = {
                .len = ESP_UUID_LEN_16,
                .uuid = { .uuid16 = BMS_CHR_UUID16 },
            };
            uint16_t count = 1;
            esp_gattc_char_elem_t chr_elem;
            esp_gatt_status_t st = esp_ble_gattc_get_char_by_uuid(
                gattc_if, param->search_cmpl.conn_id,
                s_svc_start, s_svc_end, chr_uuid, &chr_elem, &count);
            if (st == ESP_GATT_OK && count > 0) {
                s_chr_handle = chr_elem.char_handle;
                ESP_LOGI(TAG, "FFE1 chr_handle=0x%04x", s_chr_handle);

                esp_bt_uuid_t cccd_uuid = {
                    .len = ESP_UUID_LEN_16,
                    .uuid = { .uuid16 = ESP_GATT_UUID_CHAR_CLIENT_CONFIG },
                };
                esp_gattc_descr_elem_t descr_elem;
                uint16_t descr_count = 1;
                if (esp_ble_gattc_get_descr_by_char_handle(gattc_if,
                        param->search_cmpl.conn_id, s_chr_handle,
                        cccd_uuid, &descr_elem, &descr_count) == ESP_GATT_OK
                    && descr_count > 0) {
                    s_cccd_handle = descr_elem.handle;
                    ESP_LOGI(TAG, "CCCD handle=0x%04x", s_cccd_handle);
                } else {
                    s_cccd_handle = 0;
                    ESP_LOGW(TAG, "CCCD not found");
                }

                esp_ble_gattc_register_for_notify(gattc_if, s_remote_bda, s_chr_handle);
            } else {
                ESP_LOGE(TAG, "FFE1 not found (st=%d)", st);
                esp_ble_gattc_close(gattc_if, param->search_cmpl.conn_id);
            }
        }
        break;

    case ESP_GATTC_REG_FOR_NOTIFY_EVT:
        if (param->reg_for_notify.status == ESP_GATT_OK) {
            ESP_LOGI(TAG, "Notify registered, starting cmd_task");
            xTaskCreate(cmd_task, "bms_cmd", 2048, NULL, 5, NULL);
        } else {
            ESP_LOGE(TAG, "Register notify failed: %d", param->reg_for_notify.status);
        }
        break;

    case ESP_GATTC_WRITE_CHAR_EVT:
        if (param->write.status != ESP_GATT_OK) {
            ESP_LOGE(TAG, "Write failed: %d", param->write.status);
        }
        break;

    case ESP_GATTC_NOTIFY_EVT:
        if (param->notify.handle == s_chr_handle) {
            s_notif_count++;
            ESP_LOGD(TAG, "notif#%lu len=%u parse=%lu",
                     (unsigned long)s_notif_count,
                     param->notify.value_len,
                     (unsigned long)s_parse_count);
            handle_notification(param->notify.value, param->notify.value_len);
        }
        break;

    /* Любой разрыв: сбросить всё состояние соединения и данные (valid=false, чтобы
       интерфейс и зарядка не опирались на устаревшие значения) и искать BMS заново */
    case ESP_GATTC_DISCONNECT_EVT:
        ESP_LOGI(TAG, "Disconnected (reason %d), scanning again",
                 param->disconnect.reason);
        s_connected   = false;
        s_chr_handle  = 0;
        s_cccd_handle = 0;
        s_svc_start   = 0;
        s_svc_end     = 0;
        s_buf_idx     = 0;
        s_notif_count = 0;
        s_parse_count = 0;
        s_balancer_enabled = -1;
        s_seen_types  = 0;
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_data.valid = false;
        xSemaphoreGive(s_mutex);
        esp_ble_gap_set_scan_params(&s_scan_params);
        break;

    default:
        break;
    }
}

// ─── Public API ───────────────────────────────────────────────────────────────

/* Поднять BLE-стек (Bluedroid, только BLE-режим) и зарегистрировать GATT-клиента.
 * Дальше всё идёт по событиям: REG_EVT запускает скан. */
void bms_ble_init(void)
{
    s_mutex = xSemaphoreCreateMutex();

    esp_bt_controller_config_t bt_cfg = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_bt_controller_init(&bt_cfg));
    ESP_ERROR_CHECK(esp_bt_controller_enable(ESP_BT_MODE_BLE));
    ESP_ERROR_CHECK(esp_bluedroid_init());
    ESP_ERROR_CHECK(esp_bluedroid_enable());

    ESP_ERROR_CHECK(esp_ble_gap_register_callback(gap_event_handler));
    ESP_ERROR_CHECK(esp_ble_gattc_register_callback(gattc_event_handler));
    ESP_ERROR_CHECK(esp_ble_gattc_app_register(PROFILE_APP_ID));

    ESP_LOGI(TAG, "Bluedroid BLE initialized, waiting for scan...");
}

/* Копия последних данных (потокобезопасно). При отсутствии связи out->valid == false. */
void bms_get_data(bms_data_t *out)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    *out = s_data;
    xSemaphoreGive(s_mutex);
}

/* 32-битные поля кадра настроек: имя в JSON и смещение */
static const struct { const char *key; uint16_t off; } SETTINGS_FIELDS[] = {
    {"sleep_v", 6},    {"uvp", 10},       {"uvpr", 14},      {"ovp", 18},       {"ovpr", 22},
    {"bal_diff", 26},  {"soc100_v", 30},  {"soc0_v", 34},    {"req_chg_v", 38}, {"req_float_v", 42},
    {"off_v", 46},     {"chg_a", 50},     {"chg_delay", 54}, {"chg_rec", 58},   {"dis_a", 62},
    {"dis_delay", 66}, {"dis_rec", 70},   {"scp_rec", 74},   {"bal_a", 78},     {"cotp", 82},
    {"cotpr", 86},     {"dotp", 90},      {"dotpr", 94},     {"cutp", 98},      {"cutpr", 102},
    {"motp", 106},     {"motpr", 110},    {"cells", 114},    {"sw_chg", 118},   {"sw_dis", 122},
    {"sw_bal", 126},   {"capacity", 130}, {"scp_delay", 134},{"bal_v", 138},    {"address", 270},
    {"precharge", 274},
};

static int32_t get_i32(const uint8_t *b)
{
    return (int32_t)((uint32_t)b[0] | ((uint32_t)b[1] << 8) | ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24));
}

int bms_settings_to_json(char *dst, size_t max_len)
{
    uint8_t b[SETTINGS_LEN];
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    bool valid = s_data.valid && s_balancer_enabled >= 0;
    memcpy(b, s_settings, sizeof(b));
    xSemaphoreGive(s_mutex);

    if (!valid) return snprintf(dst, max_len, "{\"valid\":false}");

    int n = snprintf(dst, max_len, "{\"valid\":true");
    for (size_t i = 0; i < sizeof(SETTINGS_FIELDS) / sizeof(SETTINGS_FIELDS[0]); i++)
        n += snprintf(dst + n, max_len - n, ",\"%s\":%ld",
                      SETTINGS_FIELDS[i].key, (long)get_i32(b + SETTINGS_FIELDS[i].off));

    n += snprintf(dst + n, max_len - n,
                  ",\"flags\":%u,\"heat_start\":%d,\"heat_stop\":%d,\"dutp\":%d,\"dutpr\":%d,\"wire\":[",
                  b[282] | (b[283] << 8), (int8_t)b[284], (int8_t)b[285], (int8_t)b[296], (int8_t)b[297]);
    for (int i = 0; i < 8; i++)
        n += snprintf(dst + n, max_len - n, "%s%ld", i ? "," : "", (long)get_i32(b + 142 + i * 4));
    n += snprintf(dst + n, max_len - n, "]}");
    return n;
}

int bms_get_seen_devices(ble_seen_t *out, int max_count)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_seen_count < max_count ? s_seen_count : max_count;
    memcpy(out, s_seen, n * sizeof(ble_seen_t));
    xSemaphoreGive(s_mutex);
    return n;
}
