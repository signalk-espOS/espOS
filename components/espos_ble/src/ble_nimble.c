/* SPDX-FileCopyrightText: 2026 Jean-Laurent Girod
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sdkconfig.h"
#ifdef CONFIG_ESPOS_BLE_NIMBLE

#include <stdatomic.h>
#include <string.h>

#include "ble_proto.h"
#include "ble_types.h"
#include "esp_bt.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "host/ble_hs.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"

static const char *TAG = "espos_ble_nimble";

static espos_ble_callbacks_t callbacks;
/* initialised: the port and its host task exist. synced: the host is in
 * sync with the controller. A host reset clears only synced, and NimBLE
 * syncs again on its own, so a start in that window must not init twice. */
static atomic_bool initialised, synced;
static atomic_uint hits;
static uint8_t own_type;
static char mac[ESPOS_BLE_ADDR_LEN];
static espos_ble_addr_types_t peers;
static portMUX_TYPE peers_lock = portMUX_INITIALIZER_UNLOCKED;

/* NimBLE keeps a discovery and a connect in one shared "master" state. With
 * BT_NIMBLE_HOST_ALLOW_CONNECT_WITH_SCAN a connect overwrites a running
 * discovery's state and the reset after it clears it, while the controller
 * may scan on: the host then no longer knows a scan runs, routes no reports
 * to the discovery callback, and a cancel during the connect would wipe the
 * connect's state. So reports come through a GAP event listener, this file
 * tracks whether the controller scans, and every change to the scan, and
 * every connect, happens under scan_mx with no connect running. */
static SemaphoreHandle_t scan_mx;
static StaticSemaphore_t scan_mx_buf;
static bool scan_wanted;                    /* under scan_mx */
static struct ble_gap_disc_params scan_params; /* under scan_mx */
static atomic_bool scanning, active_scan;
/* scan_wanted for the host task: a stop during a connect reaches the radio
 * only when the connect ends, and the gateway must hear nothing after it. */
static atomic_bool forwarding;
/* The slot whose connect runs, so a close cancels only its own, and
 * whether a scan stop has cancelled it already. Under scan_mx. */
static const void *connect_owner;
static bool stop_cancelled;
/* Bumped whenever the scan ends without this file ending it (a host reset,
 * the end of the discovery), together with clearing scanning under
 * state_lock, so a start racing it does not mark the scan running. */
static portMUX_TYPE state_lock = portMUX_INITIALIZER_UNLOCKED;
static unsigned scan_gen;

static void scan_dropped(void)
{
    portENTER_CRITICAL(&state_lock);
    scan_gen++;
    atomic_store(&scanning, false);
    portEXIT_CRITICAL(&state_lock);
}
static struct ble_gap_event_listener listener;

/* Bluedroid hands over a scannable advertisement and its scan response as
 * one record; NimBLE reports them apart. A scannable advertisement waits here
 * for its response, which follows within a millisecond when it comes at all,
 * and goes alone after HELD_MAX_MS. A few wait at once, keyed by address, so
 * other advertisers heard in between do not split them; when all are taken
 * the oldest goes alone. Host task only: the timer runs on the host's event
 * queue. */
#define HELD_MAX_MS 100
#define HELD_SLOTS  4
static espos_ble_adv_t held[HELD_SLOTS];
static bool holding[HELD_SLOTS];
static struct ble_npl_callout held_timer;

void espos_ble_nimble_gatt_init(const espos_ble_callbacks_t *cb);

static void reverse_address(uint8_t out[6], const uint8_t in[6])
{
    for (size_t i = 0; i < 6; i++) out[i] = in[5 - i];
}

static uint32_t now_ms(void) { return (uint32_t)(esp_timer_get_time() / 1000); }

static void emit(const espos_ble_adv_t *adv)
{
    if (!atomic_load(&forwarding)) return;
    atomic_fetch_add(&hits, 1);
    if (callbacks.on_advertisement) callbacks.on_advertisement(adv, callbacks.arg);
}

static void flush_slot(size_t i)
{
    holding[i] = false;
    emit(&held[i]);
}

/* Times the oldest one waiting; with none waiting, stops the timer. */
static void arm_held_timer(void)
{
    uint32_t now = now_ms(), wait = 0;
    bool any = false;
    for (size_t i = 0; i < HELD_SLOTS; i++) {
        if (!holding[i]) continue;
        uint32_t age = now - held[i].received_ms;
        uint32_t left = age >= HELD_MAX_MS ? 1 : HELD_MAX_MS - age;
        if (!any || left < wait) wait = left;
        any = true;
    }
    if (any) {
        /* One tick more: the conversion rounds down, and a timer early by
         * less than a tick would find nothing due and fire again at once. */
        ble_npl_callout_reset(&held_timer, ble_npl_time_ms_to_ticks32(wait) + 1);
    } else {
        ble_npl_callout_stop(&held_timer);
    }
}

static void flush_held(void)
{
    for (size_t i = 0; i < HELD_SLOTS; i++) {
        if (holding[i]) flush_slot(i);
    }
    ble_npl_callout_stop(&held_timer);
}

static void held_expired(struct ble_npl_event *ev)
{
    (void)ev;
    uint32_t now = now_ms();
    for (size_t i = 0; i < HELD_SLOTS; i++) {
        if (holding[i] && now - held[i].received_ms >= HELD_MAX_MS) flush_slot(i);
    }
    arm_held_timer();
}

static int held_by(const uint8_t address[6])
{
    for (size_t i = 0; i < HELD_SLOTS; i++) {
        if (holding[i] && !memcmp(held[i].address, address, 6)) return (int)i;
    }
    return -1;
}

static void hold(const espos_ble_adv_t *adv)
{
    int slot = held_by(adv->address);
    /* The same advertiser again: its response did not come. */
    if (slot >= 0) flush_slot((size_t)slot);
    slot = -1;
    for (size_t i = 0; i < HELD_SLOTS && slot < 0; i++) {
        if (!holding[i]) slot = (int)i;
    }
    if (slot < 0) {
        slot = 0;
        for (size_t i = 1; i < HELD_SLOTS; i++) {
            if ((int32_t)(held[i].received_ms - held[slot].received_ms) < 0) slot = (int)i;
        }
        flush_slot((size_t)slot);
    }
    held[slot] = *adv;
    holding[slot] = true;
    arm_held_timer();
}

static int scan_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    if (event->type != BLE_GAP_EVENT_DISC) return 0;
    const struct ble_gap_disc_desc *report = &event->disc;
    uint8_t address[6];
    reverse_address(address, report->addr.val);
    portENTER_CRITICAL(&peers_lock);
    espos_ble_addr_types_note(&peers, address, report->addr.type);
    portEXIT_CRITICAL(&peers_lock);

    if (report->event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_RSP) {
        int slot = held_by(address);
        if (slot >= 0) {
            /* Truncated past the limit, as the Bluedroid scanner does. */
            espos_ble_adv_t *adv = &held[slot];
            size_t room = ESPOS_BLE_ADV_DATA_MAX - adv->adv_data_len;
            size_t len = report->length_data < room ? report->length_data : room;
            memcpy(adv->adv_data + adv->adv_data_len, report->data, len);
            adv->adv_data_len += (uint8_t)len;
            flush_slot((size_t)slot);
            arm_held_timer();
            return 0;
        }
    }

    espos_ble_adv_t adv = {
        .received_ms = now_ms(),
        .rssi = report->rssi,
    };
    memcpy(adv.address, address, sizeof(address));
    size_t len = report->length_data;
    if (len > ESPOS_BLE_ADV_DATA_MAX) len = ESPOS_BLE_ADV_DATA_MAX;
    memcpy(adv.adv_data, report->data, len);
    adv.adv_data_len = (uint8_t)len;

    bool scannable = report->event_type == BLE_HCI_ADV_RPT_EVTYPE_ADV_IND ||
                     report->event_type == BLE_HCI_ADV_RPT_EVTYPE_SCAN_IND;
    if (atomic_load(&active_scan) && scannable) {
        hold(&adv);
        return 0;
    }
    emit(&adv);
    return 0;
}

uint8_t espos_ble_peer_addr_type(const uint8_t address[6])
{
    portENTER_CRITICAL(&peers_lock);
    uint8_t type = espos_ble_addr_types_get(&peers, address);
    portEXIT_CRITICAL(&peers_lock);
    return type;
}

static int disc_event(struct ble_gap_event *event, void *arg)
{
    (void)arg;
    /* Reports arrive through the listener; only the end matters here. */
    if (event->type == BLE_GAP_EVENT_DISC_COMPLETE) {
        scan_dropped();
        flush_held();
    }
    return 0;
}

/* Brings the controller in line with scan_wanted. restart: start a running
 * scan again, for new parameters or after a connect. Caller holds scan_mx. */
static esp_err_t reconcile(bool restart)
{
    /* on_sync, and the end of the connect, call this again. */
    if (!atomic_load(&synced) || ble_gap_conn_active()) return ESP_OK;
    if (atomic_load(&scanning) && (!scan_wanted || restart)) {
        /* Sends the disable even when the host lost track of the discovery. */
        int rc = ble_gap_disc_cancel();
        /* Command Disallowed: the controller was not scanning. */
        if (rc != 0 && rc != BLE_HS_EALREADY && rc != BLE_HS_HCI_ERR(BLE_ERR_CMD_DISALLOWED)) {
            ESP_LOGE(TAG, "scan stop failed: %d", rc);
            return ESP_FAIL;
        }
        atomic_store(&scanning, false);
    }
    if (!scan_wanted || atomic_load(&scanning)) return ESP_OK;
    atomic_store(&active_scan, !scan_params.passive);
    for (int tries = 0; tries < 2; tries++) {
        portENTER_CRITICAL(&state_lock);
        unsigned gen = scan_gen;
        portEXIT_CRITICAL(&state_lock);
        int rc = ble_gap_disc(own_type, BLE_HS_FOREVER, &scan_params, disc_event, NULL);
        portENTER_CRITICAL(&state_lock);
        bool same = scan_gen == gen;
        if (same && rc == 0) atomic_store(&scanning, true);
        portEXIT_CRITICAL(&state_lock);
        if (same) {
            if (rc == 0) return ESP_OK;
            ESP_LOGE(TAG, "scan start failed: %d", rc);
            return ESP_FAIL;
        }
        /* The scan ended or the host reset meanwhile, before the start or
         * after it: stop whatever runs, then start again, or leave that to
         * on_sync, which waits for scan_mx. The disable is best effort: a
         * refusal means the controller does not scan, and the retry
         * reports any other trouble. */
        if (rc == 0) ble_gap_disc_cancel();
        if (!atomic_load(&synced)) return ESP_OK;
    }
    ESP_LOGE(TAG, "scan start kept racing the end of the scan");
    return ESP_FAIL;
}

/* BLE_HS_EAPP when closing is set: checked under scan_mx, so a close either
 * stops the start or finds the connect its own to cancel. */
int espos_ble_nimble_connect(const ble_addr_t *peer, ble_gap_event_fn *cb, void *arg, const atomic_bool *closing)
{
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    int rc = BLE_HS_EAPP;
    if (!closing || !atomic_load(closing)) {
        rc = ble_gap_connect(own_type, peer, 30000, NULL, cb, arg);
        if (rc == 0) {
            connect_owner = arg;
            stop_cancelled = false;
        }
    }
    xSemaphoreGive(scan_mx);
    return rc;
}

/* A connect holds the scan on (see scan_mx); with the scan no longer
 * wanted, cancelling the connect is what stops it, from the connect's end.
 * Once per connect. Caller holds scan_mx. */
static esp_err_t cancel_for_stop(void)
{
    if (stop_cancelled || scan_wanted || !atomic_load(&synced) || !atomic_load(&scanning) ||
        !ble_gap_conn_active()) {
        return ESP_OK;
    }
    int rc = ble_gap_conn_cancel();
    /* Already: the connect ended meanwhile, and its end stops the scan. */
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "connect cancel for scan stop failed: %d", rc);
        return ESP_FAIL;
    }
    stop_cancelled = true;
    return ESP_OK;
}

/* BLE_HS_EALREADY when owner's connect is not the one running. */
int espos_ble_nimble_connect_cancel(const void *owner)
{
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    int rc = owner && connect_owner == owner ? ble_gap_conn_cancel() : BLE_HS_EALREADY;
    xSemaphoreGive(scan_mx);
    return rc;
}

/* Called on the host task when owner's connect has ended, either way. A
 * connect another task started since then keeps its owner, and holds the
 * scan as any connect does. */
void espos_ble_nimble_connect_done(const void *owner)
{
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    if (connect_owner == owner) connect_owner = NULL;
    if (ble_gap_conn_active()) {
        cancel_for_stop();
    } else {
        reconcile(true);
    }
    xSemaphoreGive(scan_mx);
}

static int on_gap_event(struct ble_gap_event *event, void *arg)
{
    if (event->type == BLE_GAP_EVENT_DISC) return scan_event(event, arg);
    return 0;
}

static void on_reset(int reason)
{
    ESP_LOGW(TAG, "host reset: %d", reason);
    atomic_store(&synced, false);
    scan_dropped();
}

static void on_sync(void)
{
    uint8_t raw[6], address[6];
    if (ble_hs_id_infer_auto(0, &own_type) || ble_hs_id_copy_addr(own_type, raw, NULL)) return;
    reverse_address(address, raw);
    espos_ble_format_mac(address, mac);
    espos_ble_nimble_gatt_init(&callbacks);
    atomic_store(&synced, true);
    /* A reset ends the discovery; nothing above this file restarts it. */
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    reconcile(false);
    xSemaphoreGive(scan_mx);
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
    if (atomic_load(&initialised)) return ESP_OK;
    if (!scan_mx) scan_mx = xSemaphoreCreateMutexStatic(&scan_mx_buf);
    callbacks = *cb;
    esp_err_t err = esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED
                        ? esp_nimble_init()
                        : nimble_port_init();
    if (err != ESP_OK) return err;
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    int rc = ble_gap_event_listener_register(&listener, on_gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        nimble_port_deinit();
        return ESP_FAIL;
    }
    memset(holding, 0, sizeof(holding));
    ble_npl_callout_init(&held_timer, nimble_port_get_dflt_eventq(), held_expired, NULL);
    nimble_port_freertos_init(host_task);
    atomic_store(&initialised, true);
    /* Waited for so the MAC is known when the gateway first reports, but a
     * slow sync is no failure: tearing the host down here would race its
     * task, and on_sync starts a scan asked for meanwhile. */
    TickType_t start = xTaskGetTickCount();
    while (!atomic_load(&synced)) {
        if (xTaskGetTickCount() - start >= pdMS_TO_TICKS(2000)) {
            ESP_LOGW(TAG, "host not in sync after 2 s; scanning starts when it is");
            break;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

esp_err_t espos_ble_backend_deinit(void)
{
    if (!atomic_load(&initialised)) return ESP_OK;
    if (nimble_port_stop()) return ESP_FAIL;
    atomic_store(&synced, false);
    atomic_store(&initialised, false);
    atomic_store(&scanning, false);
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    scan_wanted = false;
    atomic_store(&forwarding, false);
    xSemaphoreGive(scan_mx);
    memset(holding, 0, sizeof(holding));
    ble_npl_callout_deinit(&held_timer);
    return nimble_port_deinit();
}

/* The HCI range, as the Bluedroid backend clamps it. */
static uint16_t ms_to_units(uint32_t ms)
{
    uint32_t units = ms * 1000U / 625U;
    if (units < 0x0004) units = 0x0004;
    if (units > 0x4000) units = 0x4000;
    return (uint16_t)units;
}

esp_err_t espos_ble_scan_start(bool active, bool coded, uint16_t interval_ms, uint16_t window_ms)
{
    (void)coded;
    if (!atomic_load(&initialised)) return ESP_ERR_INVALID_STATE;
    uint16_t interval = ms_to_units(interval_ms);
    uint16_t window = ms_to_units(window_ms);
    /* The controller refuses a window longer than the interval. */
    if (window > interval) window = interval;
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    scan_wanted = true;
    atomic_store(&forwarding, true);
    scan_params = (struct ble_gap_disc_params) {
        .passive = !active,
        .itvl = interval,
        .window = window,
    };
    esp_err_t err = reconcile(true);
    xSemaphoreGive(scan_mx);
    return err;
}

/* The scan cannot be stopped while a connect runs (see scan_mx), so a stop
 * then cancels the connect, whose end stops the scan within milliseconds.
 * The session reports "connect cancelled" and may be opened again: that
 * connect runs without the scan, as Bluedroid's would. */
esp_err_t espos_ble_scan_stop(void)
{
    if (!scan_mx) return ESP_OK;
    xSemaphoreTake(scan_mx, portMAX_DELAY);
    scan_wanted = false;
    atomic_store(&forwarding, false);
    esp_err_t err = ble_gap_conn_active() ? cancel_for_stop() : reconcile(false);
    xSemaphoreGive(scan_mx);
    return err;
}

bool espos_ble_is_scanning(void) { return atomic_load(&synced) && atomic_load(&scanning); }
bool espos_ble_scan_extended(void) { return false; }
uint32_t espos_ble_ext_adv_dropped(void) { return 0; }
esp_err_t espos_ble_gap_reclaim(void) { return ESP_OK; }
uint32_t espos_ble_scan_hits(void) { return atomic_load(&hits); }
const char *espos_ble_mac(void) { return mac; }
#endif
