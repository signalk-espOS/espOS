/* SPDX-FileCopyrightText: 2026 Jean-Laurent Girod
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"
#ifdef CONFIG_ESPOS_BLE_NIMBLE

#include <stdatomic.h>
#include <stdio.h>
#include <string.h>

#include "ble_proto.h"
#include "ble_types.h"
#include "esp_bt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

static espos_ble_callbacks_t callbacks;
static atomic_bool synced;
static atomic_uint hits;
static uint8_t own_type;
static char mac[ESPOS_BLE_ADDR_LEN];
static espos_ble_addr_types_t peers;
static portMUX_TYPE peers_lock = portMUX_INITIALIZER_UNLOCKED;

void espos_ble_nimble_gatt_init(const espos_ble_callbacks_t *cb, uint8_t address_type);

static void reverse_address(uint8_t out[6], const uint8_t in[6])
{
    for (size_t i = 0; i < 6; i++) out[i] = in[5 - i];
}

static int scan_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type != BLE_GAP_EVENT_DISC) return 0;
    const struct ble_gap_disc_desc *report = &event->disc;
    if (report->length_data > ESPOS_BLE_ADV_DATA_MAX) return 0;
    espos_ble_adv_t adv = {
        .rssi = report->rssi,
        .adv_data_len = report->length_data,
        .received_us = esp_timer_get_time(),
    };
    uint8_t address[6];
    reverse_address(address, report->addr.val);
    snprintf(adv.address, sizeof(adv.address), "%02X:%02X:%02X:%02X:%02X:%02X",
             address[0], address[1], address[2], address[3], address[4], address[5]);
    portENTER_CRITICAL(&peers_lock);
    espos_ble_addr_types_note(&peers, address, report->addr.type);
    portEXIT_CRITICAL(&peers_lock);
    memcpy(adv.adv_data, report->data, adv.adv_data_len);
    struct ble_hs_adv_fields fields;
    if (ble_hs_adv_parse_fields(&fields, report->data, report->length_data) == 0 && fields.name) {
        size_t len = fields.name_len;
        if (len >= sizeof(adv.name)) len = sizeof(adv.name) - 1;
        memcpy(adv.name, fields.name, len);
        adv.name[len] = '\0';
    }
    atomic_fetch_add(&hits, 1);
    if (callbacks.on_advertisement) callbacks.on_advertisement(&adv, callbacks.arg);
    return 0;
}

uint8_t espos_ble_peer_addr_type(const uint8_t address[6])
{
    portENTER_CRITICAL(&peers_lock);
    uint8_t type = espos_ble_addr_types_get(&peers, address);
    portEXIT_CRITICAL(&peers_lock);
    return type;
}

static void on_reset(int reason)
{
    (void)reason;
    atomic_store(&synced, false);
}

static void on_sync(void)
{
    uint8_t raw[6], address[6];
    if (ble_hs_id_infer_auto(0, &own_type) || ble_hs_id_copy_addr(own_type, raw, NULL)) return;
    reverse_address(address, raw);
    snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
             address[0], address[1], address[2], address[3], address[4], address[5]);
    espos_ble_nimble_gatt_init(&callbacks, own_type);
    atomic_store(&synced, true);
}

static void host_task(void *arg)
{
    (void)arg;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t espos_ble_backend_controller_only(void)
{
    if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) return ESP_OK;
    esp_bt_controller_mem_release(ESP_BT_MODE_CLASSIC_BT);
    esp_bt_controller_config_t config = BT_CONTROLLER_INIT_CONFIG_DEFAULT();
    esp_err_t err = esp_bt_controller_init(&config);
    if (err != ESP_OK) return err;
    err = esp_bt_controller_enable(ESP_BT_MODE_BLE);
    if (err != ESP_OK) esp_bt_controller_deinit();
    return err;
}

esp_err_t espos_ble_backend_init(const espos_ble_callbacks_t *cb)
{
    if (atomic_load(&synced)) return ESP_OK;
    callbacks = *cb;
    esp_err_t err = esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED
                        ? esp_nimble_init()
                        : nimble_port_init();
    if (err != ESP_OK) return err;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    nimble_port_freertos_init(host_task);
    TickType_t start = xTaskGetTickCount();
    while (!atomic_load(&synced)) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(2000)) {
            espos_ble_backend_deinit();
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

esp_err_t espos_ble_backend_deinit(void)
{
    if (nimble_port_stop()) return ESP_FAIL;
    atomic_store(&synced, false);
    return nimble_port_deinit();
}

esp_err_t espos_ble_scan_start(bool active, bool coded, uint16_t interval_ms, uint16_t window_ms)
{
    (void)coded;
    if (!atomic_load(&synced)) return ESP_ERR_INVALID_STATE;
    struct ble_gap_disc_params params = {
        .passive = !active,
        .itvl = interval_ms * 8U / 5U,
        .window = window_ms * 8U / 5U,
    };
    int rc = ble_gap_disc(own_type, BLE_HS_FOREVER, &params, scan_event, NULL);
    return rc == 0 || rc == BLE_HS_EALREADY ? ESP_OK : ESP_FAIL;
}

esp_err_t espos_ble_scan_stop(void)
{
    if (!atomic_load(&synced) || !ble_gap_disc_active()) return ESP_OK;
    return ble_gap_disc_cancel() == 0 ? ESP_OK : ESP_FAIL;
}

bool espos_ble_is_scanning(void) { return atomic_load(&synced) && ble_gap_disc_active(); }
bool espos_ble_scan_extended(void) { return false; }
uint32_t espos_ble_ext_adv_dropped(void) { return 0; }
esp_err_t espos_ble_gap_reclaim(void) { return ESP_OK; }
uint32_t espos_ble_scan_hits(void) { return atomic_load(&hits); }
const char *espos_ble_mac(void) { return mac; }
#endif
