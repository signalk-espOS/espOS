/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_wifi core: owns the state machine behind a mutex, loads the "wifi"
 * config namespace, follows config changes, exposes status/scan JSON and
 * publishes SSE events. Driver specifics live in the port.
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "freertos/timers.h"
#include "cJSON.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_event.h"
#include "espos_health.h"
#include "espos_httpd.h"
#include "espos_httpd_sse.h"
#include "espos_net.h"
#include "espos_wifi.h"
#include "espos_wifi_priv.h"
#include "wifi_bssid.h"
#include "wifi_ps.h"
#include "wifi_stall.h"
#include "wifi_txp.h"

static const char *TAG = "espos_wifi";

#define SCAN_MAX 20

static struct {
    SemaphoreHandle_t lock;
    espos_wifi_sm_t sm;
    const espos_wifi_driver_t *drv;
    bool started;
    char hostname[33];
    char portal_ssid[33];
    char portal_psk[65];
    /* scan cache */
    espos_wifi_scan_entry_t scan[SCAN_MAX];
    size_t scan_count;
    bool scanning;
    uint32_t scan_done_ms;
    uint32_t scan_ms; /* when the running scan started, or was queued */
    /* A scan asked for while the station's own scan or the band check had
     * the radio: `scanning` is set, and the drainer starts it once the radio
     * is free, instead of the web UI being told to come back (espOS #430). */
    bool scan_queued;
    bool scan_dispatched; /* its ACT_SCAN is queued for the drainer */
    /* Counts web scans: a busy return from the unlocked driver call may
     * requeue only the scan it was made for, not one written off or
     * finished meanwhile, nor a newer one. */
    uint32_t scan_gen;
    /* The config slot each of sm.cfg.nets came from (load_cfg). */
    uint8_t net_slot[ESPOS_WIFI_MAX_NETWORKS];
    uint8_t bad_pin_slots;    /* load_cfg's, published with net_slot */
    uint8_t unread_pin_slots; /* likewise */
    /* Since when each slot's pin has failed to read (bit N of unread_tracked
     * set): past ESPOS_WIFI_PIN_UNREAD_GRACE_MS it joins unpinned. */
    uint8_t unread_tracked;
    /* Slots whose pin outlasted the grace once: a later failed read joins
     * them unpinned at once, or flaky storage would drop the link each time. */
    uint8_t unread_gave_up;
    uint32_t unread_since_ms[ESPOS_WIFI_MAX_NETWORKS];
    char cfg_rev[ESPOS_CONFIG_REVISION_LEN]; /* taken before the machine's credentials were read */
    /* A config reload the timer queue would not take: the stall tick asks
     * again, or WiFi keeps old credentials and the refusal revision with them.
     * Only a failed request sets it and only the reload clears it: a request
     * that succeeds must not cancel the debt of one that failed meanwhile. */
    atomic_bool cfg_reload_owed;
    /* espos_config_write_stamp() before the last read of the config: a write
     * since, which no notification brought (a full subscriber table, a reset
     * to the default over an unreadable value), is caught on the stall tick. */
    uint64_t cfg_read_stamp;
    /* scan_running() wrote a scan off: the stall tick tells the page, which
     * otherwise waits for a wifi_scan event that never comes. */
    bool scan_lost;
    bool scan_failed; /* the last accepted scan never produced a result */
    bool verifying; /* espos_wifi_set_verifying(); kept across stop/start */
    /* The port's short scan for the 5 GHz AP (wifi_band.c) runs: a scan
     * asked for meanwhile waits (scan_queued), since its results would go to
     * the band check instead. */
    bool band_scanning;
    uint32_t band_scan_ms; /* when it started (port clock) */
    TimerHandle_t cfg_debounce;
    espos_wifi_txp_t txp;  /* wifi.tx_power on its way to the driver (wifi_txp.c) */
    /* Driver actions requested by the SM are queued under the lock and run
     * after it is released: driver calls may block on the WiFi task (or the
     * hosted RPC task), which itself needs to deliver events into the SM. */
    struct {
        enum { ACT_NONE,
               ACT_CONNECT,
               ACT_DISCONNECT,
               ACT_PORTAL_START,
               ACT_PORTAL_STOP,
               ACT_FRESH_RECONNECT,
               ACT_TX_POWER,
               ACT_DEINIT,
               ACT_BAND_SCAN,
               ACT_BAND_MOVE,
               ACT_SCAN } type;
        espos_wifi_net_t net;
        uint32_t radio_gen;  /* radio_gen when queued */
        uint32_t portal_gen; /* portal_gen when queued */
    } actions[8];
    size_t action_head, action_count;
    /* Bumped whenever the machine queues a connect or disconnect, so a fresh
     * reconnect can tell whether its failure still belongs to the attempt it
     * was queued in. */
    uint32_t radio_gen;
    /* The same for portal starts and stops: a failed start that a later one
     * superseded must not tell the machine the portal is down. */
    uint32_t portal_gen;
    char *pending_status_json;   /* latest snapshot to publish (coalesced) */
    /* The link as espos_net should hear it, decided under the lock on every
     * SM status change and delivered by the drainer outside it:
     * espos_net_report() takes its own lock and runs subscriber callbacks,
     * neither of which may happen under ours. */
    struct {
        bool pending;
        bool up;
        espos_wifi_ip_t ip;
        int8_t rssi;
    } net_report;
    /* wifiStalled (wifi_stall.c), judged under the lock on every status change
     * and reported by the drainer, for the same reason as net_report: a health
     * sink may do real work, and none of it may run under ours. */
    struct {
        espos_wifi_stall_t tracker;
        uint32_t ms;     /* wifi.stall_s, 0 = off */
        bool suppressed; /* an earlier boot restarted for wifiStalled and nothing has connected since */
        bool alarm;      /* what was last queued */
        bool pending;
        TimerHandle_t timer;
    } stall;
    /* Runs every queued driver action, report and status publish. Never the
     * caller's task: dispatch comes from the WiFi/IP event loop, timers and
     * HTTP handlers, and a driver call can block for as long as the radio (on
     * a P4, an RPC to the co-processor) takes to answer. */
    TaskHandle_t drainer;
    /* espos_wifi_stop() queues the driver's deinit behind the actions the
     * stop issued; the drainer gives `stopped` once it has run. */
    SemaphoreHandle_t stopped;
    bool stopping;
    esp_err_t stop_err;
    /* Numbers each stop, and the last one whose deinit ran: a waiter that
     * takes another stop's give can tell, and hands it back. */
    uint32_t stop_seq, stop_done;
    int stop_waiters;
    bool sm_ready;
    bool api_registered;
} s;

static bool scan_running(void);
static bool band_running(void);

static void lock(void)
{
    xSemaphoreTake(s.lock, portMAX_DELAY);
}

static void unlock(void)
{
    xSemaphoreGive(s.lock);
}

const char *espos_wifi_short_id(void)
{
    return espos_net_short_id(); /* deprecated wrapper, see the header */
}

/* ---------------------------------------------------------- config load */

/* How long a slot whose pin fails to read waits for it before joining
 * unpinned. Expiry is checked on a reload, which the stall tick (10 s) asks
 * for, so the join comes one tick after the first failed read: half a tick
 * absorbs timer jitter, and the join stays well inside the shortest OTA
 * confirm window (30 s). */
#define ESPOS_WIFI_PIN_UNREAD_GRACE_MS 5000u

/* Under the lock: the slots whose pin has failed to read for the grace, now
 * or earlier this run. */
static uint8_t pin_unread_expired_locked(uint32_t now)
{
    uint8_t m = 0;
    for (int i = 0; i < ESPOS_WIFI_MAX_NETWORKS; i++) {
        if ((s.unread_tracked & (1u << i)) && now - s.unread_since_ms[i] >= ESPOS_WIFI_PIN_UNREAD_GRACE_MS) {
            s.unread_gave_up |= (uint8_t)(1u << i);
        }
        m |= (uint8_t)(s.unread_gave_up & (1u << i));
    }
    return m;
}

/* Under the lock: a slot's grace runs from its first failed read in a row. */
static void pin_unread_track_locked(uint8_t unread, uint32_t now)
{
    for (int i = 0; i < ESPOS_WIFI_MAX_NETWORKS; i++) {
        uint8_t bit = (uint8_t)(1u << i);
        if (!(unread & bit)) {
            s.unread_tracked &= (uint8_t)~bit;
        } else if (!(s.unread_tracked & bit)) {
            s.unread_tracked |= bit;
            s.unread_since_ms[i] = now;
        }
    }
}

/* `slot[i]`: the config slot (ssidN) nets[i] came from; empty and invalid
 * slots are skipped, so the index alone does not name one. A pin that is no
 * BSSID joins unpinned and is flagged. False: a pin could not be read and its
 * slot was left out for now; the caller reads again. */
static bool load_cfg(espos_wifi_cfg_t *c, uint8_t slot[ESPOS_WIFI_MAX_NETWORKS], uint8_t unpin_unread,
                     uint8_t *bad_pin_slots, uint8_t *unread_pin_slots)
{
    bool complete = true;
    *bad_pin_slots = 0;
    *unread_pin_slots = 0;
    memset(c, 0, sizeof(*c));
    static const char *const ssid_keys[] = { ESPOS_CFG_WIFI_SSID0, ESPOS_CFG_WIFI_SSID1, ESPOS_CFG_WIFI_SSID2, ESPOS_CFG_WIFI_SSID3 };
    static const char *const psk_keys[] = { ESPOS_CFG_WIFI_PSK0, ESPOS_CFG_WIFI_PSK1, ESPOS_CFG_WIFI_PSK2, ESPOS_CFG_WIFI_PSK3 };
    static const char *const bssid_keys[] = { ESPOS_CFG_WIFI_BSSID0, ESPOS_CFG_WIFI_BSSID1, ESPOS_CFG_WIFI_BSSID2, ESPOS_CFG_WIFI_BSSID3 };
    espos_config_get_bool(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_STA_ENABLED, &c->sta_enabled);
    for (int i = 0; i < 4 && i < ESPOS_WIFI_MAX_NETWORKS; i++) {
        char ssid[33] = { 0 };
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ssid_keys[i], ssid, sizeof(ssid), NULL);
        if (ssid[0] == '\0') {
            continue; /* empty slots are skipped; order of the rest is kept */
        }
        char psk[65] = { 0 };
        espos_config_get_str(ESPOS_CFG_NS_WIFI, psk_keys[i], psk, sizeof(psk), NULL);
        size_t pl = strlen(psk);
        if (pl > 0 && pl < 8) {
            ESP_LOGW(TAG, "%s: password shorter than 8 characters is not valid WPA; slot skipped", ssid_keys[i]);
            continue;
        }
        char bssid[18] = { 0 };
        esp_err_t berr = espos_config_get_str(ESPOS_CFG_NS_WIFI, bssid_keys[i], bssid, sizeof(bssid), NULL);
        uint8_t pin[6];
        /* A cut or unread value says nothing about the pin: a cut one may still
         * parse, to the wrong AP, and the default an error fills in means none. */
        espos_wifi_bssid_parse_t pinned = berr == ESP_OK || berr == ESP_ERR_NOT_FOUND
                                              ? espos_wifi_parse_bssid(bssid, pin)
                                              : ESPOS_WIFI_BSSID_BAD;
        if (berr != ESP_OK && berr != ESP_ERR_NOT_FOUND && berr != ESP_ERR_INVALID_SIZE) {
            /* A read error, not a value: it may pass, and the pin may be good,
             * so the slot waits for the read again rather than join unpinned,
             * until the grace ends: a storage fault must not cost the device
             * its only network, as releases before 0.45 joined it unpinned. */
            complete = false;
            *unread_pin_slots |= (uint8_t)(1u << i);
            bool unpin = unpin_unread & (1u << i);
            ESP_LOGW(TAG, "%s: pin unreadable (%s); %s", bssid_keys[i], esp_err_to_name(berr),
                     unpin ? "joining without a pin until it reads" : "slot left out until it reads");
            if (!unpin) {
                continue;
            }
            pinned = ESPOS_WIFI_BSSID_NONE;
        }
        if (pinned == ESPOS_WIFI_BSSID_BAD) {
            /* Releases before 0.45 joined such a slot without its pin; skipping
             * it would cut off a device whose only network it is, and the
             * update would roll back. The status names it so it gets fixed. */
            ESP_LOGW(TAG, "%s: '%s' is no BSSID; joining without a pin", bssid_keys[i], bssid);
            *bad_pin_slots |= (uint8_t)(1u << i);
        }
        slot[c->net_count] = (uint8_t)i;
        espos_wifi_net_t *n = &c->nets[c->net_count++];
        strcpy(n->ssid, ssid);
        strcpy(n->psk, psk);
        n->has_bssid = pinned == ESPOS_WIFI_BSSID_OK;
        if (n->has_bssid) {
            memcpy(n->bssid, pin, sizeof(n->bssid));
        }
    }
    int32_t v = 60;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_BACKOFF_MAX_S, &v);
    c->backoff_max_ms = (uint32_t)v * 1000;
    v = 15;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_DHCP_TMO_S, &v);
    c->dhcp_timeout_ms = (uint32_t)v * 1000;
    /* Room for a scan of every channel, which a device that doesn't know its
     * access point's channel yet runs first (docs/wifi.md, "Connect
     * timeout"). The timeout only ends attempts the driver never answers. */
    v = 60;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_CONNECT_TMO_S, &v);
    c->connect_timeout_ms = (uint32_t)v * 1000;
    espos_config_get_bool(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PORTAL_ENABLED, &c->portal_enabled);
    v = 90;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PORTAL_AFTER_S, &v);
    c->portal_after_ms = (uint32_t)v * 1000;
    espos_config_get_bool(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PORTAL_ONLINE, &c->portal_online);

    /* names: build locally, publish under the lock (readers copy under it).
     * The hostname is espos_net's (net.hostname; wifi.hostname until 0.7):
     * the status document keeps carrying it because the UI reads it there. */
    char h[33] = { 0 }, ap[33] = { 0 }, appsk[65] = { 0 };
    espos_net_status_t ns;
    if (espos_net_get_status(&ns) == ESP_OK) {
        strcpy(h, ns.hostname);
    }
    espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PORTAL_SSID, ap, sizeof(ap), NULL);
    espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PORTAL_PSK, appsk, sizeof(appsk), NULL);
    if (appsk[0] && strlen(appsk) < 8) {
        ESP_LOGW(TAG, "portal_psk shorter than 8 chars is invalid for WPA2; portal will be open");
        appsk[0] = '\0';
    }
    lock();
    if (h[0]) {
        strcpy(s.hostname, h);
    } else {
        snprintf(s.hostname, sizeof(s.hostname), "espos-%s", espos_net_short_id());
    }
    if (ap[0]) {
        strcpy(s.portal_ssid, ap);
    } else {
        snprintf(s.portal_ssid, sizeof(s.portal_ssid), "espOS-%s", espos_net_short_id());
    }
    strcpy(s.portal_psk, appsk);
    unlock();
    return complete;
}

void espos_wifi_portal_credentials(char ssid[33], char psk[65])
{
    lock();
    strcpy(ssid, s.portal_ssid);
    strcpy(psk, s.portal_psk);
    unlock();
}

esp_err_t espos_wifi_portal_qr(char *out, size_t out_len)
{
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    char ssid[33], psk[65];
    espos_wifi_portal_credentials(ssid, psk);
    if (!ssid[0]) {
        return ESP_ERR_INVALID_STATE; /* the names are loaded late in start, or a start failed before */
    }
    return espos_wifi_qr_payload(ssid, psk, out, out_len);
}

/* --------------------------------------------------------- SM plumbing */

static char *status_json_locked(void);
static void drain_all(void);

/* Lock held: append a driver action for later. */
static void queue_action(int type, const espos_wifi_net_t *net)
{
    if (s.action_count == sizeof(s.actions) / sizeof(s.actions[0])) {
        ESP_LOGE(TAG, "action queue full; dropping oldest");
        if (s.actions[s.action_head].type == ACT_TX_POWER) {
            espos_wifi_txp_dropped(&s.txp); /* sent again on the stall tick */
        }
        if (s.actions[s.action_head].type == ACT_SCAN) {
            s.scan_dispatched = false; /* still queued: the stall tick dispatches it again */
        }
        s.action_head = (s.action_head + 1) % (sizeof(s.actions) / sizeof(s.actions[0]));
        s.action_count--;
    }
    size_t i = (s.action_head + s.action_count) % (sizeof(s.actions) / sizeof(s.actions[0]));
    s.actions[i].type = type;
    s.actions[i].radio_gen = s.radio_gen;
    s.actions[i].portal_gen = s.portal_gen;
    if (net) {
        s.actions[i].net = *net;
    }
    s.action_count++;
}

/* Deferred wrappers handed to the SM (called with the lock held). */
static esp_err_t q_connect(void *ctx, const espos_wifi_net_t *net)
{
    (void)ctx;
    s.radio_gen++;
    queue_action(ACT_CONNECT, net);
    return ESP_OK;
}
static esp_err_t q_disconnect(void *ctx)
{
    (void)ctx;
    s.radio_gen++;
    queue_action(ACT_DISCONNECT, NULL);
    return ESP_OK;
}
static esp_err_t q_portal_start(void *ctx)
{
    (void)ctx;
    s.portal_gen++;
    queue_action(ACT_PORTAL_START, NULL);
    return ESP_OK;
}
static esp_err_t q_portal_stop(void *ctx)
{
    (void)ctx;
    s.portal_gen++;
    queue_action(ACT_PORTAL_STOP, NULL);
    return ESP_OK;
}

/* Lock held: what espos_net should hear. Identical repeats are cheap no-ops
 * there, so every status change may queue one; the drainer delivers it. */
static void queue_net_report_locked(void)
{
    s.net_report.pending = true;
    s.net_report.up = s.sm.st.state == ESPOS_WIFI_ST_CONNECTED;
    s.net_report.ip = s.sm.st.ip;
    s.net_report.rssi = s.sm.st.link.rssi;
}

/* Lock held. Runs on every status change and from the stall timer, so a
 * setting changed while the alarm is up takes effect within one tick. */
static void queue_stall_report_locked(void)
{
    const espos_wifi_sm_status_t *st = &s.sm.st;
    /* The outage the last restart was for is over once WiFi is back, and no
     * longer unattended once someone has joined the portal. Another transport
     * coming up lifts neither: the AP that stayed off is still off. */
    if (st->state == ESPOS_WIFI_ST_CONNECTED || st->portal_clients > 0) {
        s.stall.suppressed = false;
    }
    espos_wifi_stall_in_t in = {
        .sta_enabled = s.sm.started && s.sm.cfg.sta_enabled, /* a stopped station is not trying */
        .has_networks = s.sm.cfg.net_count > 0,
        .associated = st->state == ESPOS_WIFI_ST_OBTAINING_IP || st->state == ESPOS_WIFI_ST_CONNECTED,
        .other_net_up = s.sm.other_net_up,
        .portal_clients = st->portal_clients,
        .suppressed = s.stall.suppressed,
    };
    bool alarm = espos_wifi_stall_update(&s.stall.tracker, &in, s.drv->sm_port->now_ms(NULL), s.stall.ms);
    if (alarm != s.stall.alarm) {
        s.stall.alarm = alarm;
        s.stall.pending = true;
    }
    /* Latched while raised, so the restart it causes lands in a held-off boot;
     * latched while held off, so any other reset in between keeps it held. */
    if (s.drv->stall_latch) {
        *s.drv->stall_latch = (alarm || s.stall.suppressed) ? ESPOS_WIFI_STALL_LATCHED : 0;
    }
}

static void scan_failed_locked(void);
static void scan_publish(void);

/* Lock held: start a queued scan once no association is in flight. The
 * drainer runs it after the actions queued so far, a disconnect included. */
static void queue_scan_locked(void)
{
    if (s.scan_queued && !s.scan_dispatched && s.sm_ready && !s.sm.connect_in_flight && !band_running()) {
        s.scan_dispatched = true; /* still queued, as the API reports, until it starts */
        queue_action(ACT_SCAN, NULL);
    }
}

/* status_changed from the SM (lock held): snapshot now, publish after unlock. */
static void on_status_changed(void *ctx)
{
    (void)ctx;
    char *json = status_json_locked();
    if (json) {
        free(s.pending_status_json);
        s.pending_status_json = json;
    }
    queue_net_report_locked();
    queue_stall_report_locked();
    queue_scan_locked();
}

/* The status changes alone would do while the station retries, but not for a
 * setting that changes nothing the machine reports, and a backoff of up to
 * 600 s would make the threshold that much late. */
#define STALL_TICK_MS 10000u

static void drain(void);

/* (Re)start the 150 ms window. Never waits: callers include the timer task. */
static void request_cfg_reload(void)
{
    if (xTimerReset(s.cfg_debounce, 0) != pdPASS) {
        atomic_store(&s.cfg_reload_owed, true);
    }
}

static void stall_timer_cb(TimerHandle_t t)
{
    (void)t;
    if (!s.lock || !s.sm_ready) {
        return;
    }
    const uint64_t stamp = espos_config_write_stamp();
    lock();
    bool behind = stamp != s.cfg_read_stamp;
    if ((atomic_load(&s.cfg_reload_owed) || behind) && s.started && s.cfg_debounce) {
        request_cfg_reload(); /* never waits, so the lock may be held */
    }
    queue_stall_report_locked();
    espos_wifi_sm_expire_idle(&s.sm);
    /* A queued scan behind a band scan that never reported back: band_running()
     * lets it go once that one is written off, and nothing else would ask. */
    queue_scan_locked();
    /* A refused or dropped transmit power limit is sent again here: writing
     * the same value never reaches cfg_debounce_cb, which runs on changes only. */
    if (s.drv->set_tx_power && espos_wifi_txp_tick(&s.txp)) {
        queue_action(ACT_TX_POWER, NULL);
    }
    (void)scan_running(); /* writes off a scan whose result never came */
    bool lost = s.scan_lost;
    s.scan_lost = false;
    unlock();
    if (lost) {
        char *json = NULL;
        if (espos_wifi_scan_json(&json) == ESP_OK) {
            espos_httpd_sse_publish("wifi_scan", json);
            free(json);
        }
    }
    drain();
}

/* wifi.stall_s; a non-zero value below the floor is raised to it. */
static int load_tx_power_dbm(void)
{
    int32_t v = 0;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_TX_POWER, &v);
    return (int)v;
}

static uint32_t load_stall_ms(void)
{
    int32_t v = 1800;
    espos_config_get_i32(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_STALL_S, &v);
    if (v <= 0) {
        return 0;
    }
    uint32_t ms = (uint32_t)v * 1000u;
    return ms < ESPOS_WIFI_STALL_MIN_MS ? ESPOS_WIFI_STALL_MIN_MS : ms;
}

/* Hand whatever is queued to the drainer task. Never blocks: the caller may be
 * the event task, and the drainer may be inside a driver call whose completion
 * needs that very task. On the drainer itself it is a no-op, as the drainer
 * looks again before it sleeps. */
static void drain(void)
{
    if (s.drainer && xTaskGetCurrentTaskHandle() != s.drainer) {
        xTaskNotifyGive(s.drainer);
    }
}

/* One task runs the queue in FIFO order, outside the SM lock, which keeps the
 * driver calls in the order the machine issued them. */
static void drain_task(void *arg)
{
    (void)arg;
    for (;;) {
        (void)ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
        drain_all();
    }
}

/* The drainer's loop: until nothing is left. */
static void drain_all(void)
{
    for (;;) {
        lock();
        if (s.net_report.pending) {
            /* espos_net first: the NETWORK_UP/DOWN it posts and the callbacks
             * it runs must not queue behind a driver call that may block on
             * the radio. */
            bool up = s.net_report.up;
            espos_wifi_ip_t ip = s.net_report.ip;
            int8_t rssi = s.net_report.rssi;
            s.net_report.pending = false;
            unlock();
            espos_net_report(ESPOS_NET_IF_WIFI_STA, up, ip.ip, ip.netmask, ip.gateway, rssi);
            continue;
        }
        if (s.stall.pending) {
            bool alarm = s.stall.alarm;
            uint32_t mins = s.stall.ms / 60000u;
            s.stall.pending = false;
            unlock();
            if (alarm) {
                /* The threshold, not the running time: a message that changes
                 * is a new delta to every sink on every attempt. */
                char m[ESPOS_HEALTH_MSG_MAX];
                snprintf(m, sizeof(m), "no WiFi connection for over %u min", (unsigned)mins);
                ESP_LOGW(TAG, "%s; restarting unless it connects", m);
                (void)espos_health_report_ex(ESPOS_WIFI_STALL_KEY, ESPOS_HEALTH_ALARM, m,
                                             ESPOS_HEALTH_F_REBOOT_ON_ALARM);
            } else {
                (void)espos_health_report_ex(ESPOS_WIFI_STALL_KEY, ESPOS_HEALTH_NORMAL, "",
                                             ESPOS_HEALTH_F_REBOOT_ON_ALARM);
            }
            continue;
        }
        if (s.action_count == 0) {
            char *json = s.pending_status_json;
            s.pending_status_json = NULL;
            unlock();
            if (json) {
                espos_httpd_sse_publish("wifi", json);
                free(json);
            }
            break;
        }
        int type = s.actions[s.action_head].type;
        espos_wifi_net_t net = s.actions[s.action_head].net;
        uint32_t queued_gen = s.actions[s.action_head].radio_gen;
        uint32_t queued_portal_gen = s.actions[s.action_head].portal_gen;
        s.action_head = (s.action_head + 1) % (sizeof(s.actions) / sizeof(s.actions[0]));
        s.action_count--;
        unlock();
        const espos_wifi_port_t *p = s.drv->sm_port;
        esp_err_t err = ESP_OK;
        switch (type) {
        case ACT_CONNECT:
            err = p->connect(NULL, &net);
            if (err != ESP_OK) {
                /* the SM saw ESP_OK from the wrapper; report the failure as an event */
                int reason = ESPOS_WIFI_REASON_CONNECT_TIMEOUT;
                lock();
                /* a stop, or a newer attempt queued while it ran, leaves the machine alone */
                if (s.sm_ready && s.radio_gen == queued_gen && s.sm.st.state == ESPOS_WIFI_ST_CONNECTING) {
                    espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_STA_DISCONNECTED, &reason);
                }
                unlock();
            }
            break;
        case ACT_DISCONNECT:
            p->disconnect(NULL);
            break;
        case ACT_PORTAL_START:
            if (p->portal_start(NULL) != ESP_OK) {
                lock();
                if (s.sm_ready && s.portal_gen == queued_portal_gen) {
                    espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_PORTAL_FAILED, NULL);
                }
                unlock();
            } else {
                /* Announced BEFORE anyone tries to associate. On a part whose
                 * radio is shared with BLE -- the P4's C6 co-processor -- a
                 * scanner running at the default duty cycle owns half the
                 * airtime, and joining the portal then takes minutes instead
                 * of seconds. Listeners use this to stand down. */
                espos_event_post(ESPOS_EVENT_PORTAL_UP, NULL, 0);
            }
            break;
        case ACT_PORTAL_STOP:
            p->portal_stop(NULL);
            espos_event_post(ESPOS_EVENT_PORTAL_DOWN, NULL, 0);
            break;
        case ACT_FRESH_RECONNECT: {
            /* A connect or disconnect the machine queued after this one has
             * taken the radio over: a disabled station must not be joined
             * again, nor its disconnect wait behind the driver call. */
            lock();
            bool current = s.radio_gen == queued_gen && s.sm.st.state == ESPOS_WIFI_ST_CONNECTING;
            unlock();
            if (!current) {
                break;
            }
            if (s.drv->fresh_reconnect && s.drv->fresh_reconnect() != ESP_OK) {
                /* Only against the attempt it was queued in: while it ran, a
                 * timer or config change may have started a newer one, which
                 * this failure must not send into backoff. */
                int reason = ESPOS_WIFI_REASON_CONNECT_TIMEOUT;
                lock();
                if (s.radio_gen == queued_gen && s.sm.st.state == ESPOS_WIFI_ST_CONNECTING) {
                    espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_STA_DISCONNECTED, &reason);
                }
                unlock();
            }
            break;
        }
        case ACT_TX_POWER: {
            lock();
            int dbm = espos_wifi_txp_begin(&s.txp); /* the newest value */
            unlock();
            esp_err_t e = s.drv->set_tx_power(dbm);
            /* A refusal keeps the request as it is (only a configured 0 lifts
             * the cap) and is retried on the stall tick; the port also tries
             * again on its own at the next radio start or portal change. */
            lock();
            espos_wifi_txp_done(&s.txp, dbm, e == ESP_OK);
            unlock();
            break;
        }
        case ACT_BAND_SCAN: {
            /* Only on a connection, and never across a scan of the web UI's. */
            lock();
            bool go = s.sm_ready && s.sm.st.state == ESPOS_WIFI_ST_CONNECTED && !scan_running() &&
                      !band_running() && s.drv->band_scan;
            if (go) {
                s.band_scanning = true;
                s.band_scan_ms = s.drv->sm_port->now_ms(NULL);
            }
            unlock();
            if (go && s.drv->band_scan() != ESP_OK) {
                lock();
                s.band_scanning = false;
                unlock();
            }
            break;
        }
        case ACT_BAND_MOVE: {
            /* A connect or disconnect the machine queued since the check has
             * the radio now: the move would act behind its back. */
            lock();
            bool go = s.sm_ready && s.radio_gen == queued_gen && s.sm.st.state == ESPOS_WIFI_ST_CONNECTED &&
                      s.drv->band_move;
            unlock();
            if (go) {
                (void)s.drv->band_move();
            }
            break;
        }
        case ACT_SCAN: {
            lock();
            /* Only the scan this action was queued for: one written off since
             * cleared the flag, and a newer one started directly is no
             * business of this action. */
            bool mine = s.scan_dispatched && s.scan_queued;
            s.scan_dispatched = false;
            bool go = mine && s.sm_ready && s.scanning && !band_running();
            uint32_t queued_since = s.scan_ms;
            uint32_t gen = s.scan_gen;
            if (go) {
                s.scan_queued = false;
                s.scan_ms = s.drv->sm_port->now_ms(NULL); /* its own result window from now */
            }
            /* Not go with `scanning` set: a band scan got in first, and the
             * scan stays queued for its end or the stall tick. */
            unlock();
            if (!go) {
                break;
            }
            esp_err_t e = s.drv->scan_start(gen);
            lock();
            bool same = s.scanning && s.scan_gen == gen;
            bool failed = e != ESP_OK && e != ESP_ERR_INVALID_STATE && same;
            if (e == ESP_ERR_INVALID_STATE && same) {
                /* Busy again: the next status change retries. The wait still
                 * counts from the request, so a driver that stays busy cannot
                 * keep the page waiting past the stale limit. */
                s.scan_queued = true;
                s.scan_ms = queued_since;
            } else if (failed) {
                scan_failed_locked(); /* under the check: a newer scan is not this one */
            }
            unlock();
            if (failed) {
                ESP_LOGW(TAG, "queued scan: %s", esp_err_to_name(e));
                scan_publish();
            }
            break;
        }
        case ACT_DEINIT: {
            esp_err_t e = s.drv->deinit ? s.drv->deinit() : ESP_OK;
            lock();
            s.band_scanning = false; /* a scan the stop cut short reports nothing */
            /* A web scan the stop cut short, or one still queued, is reported
             * failed, so the page asking for it stops waiting. */
            bool cut = s.scanning;
            s.scanning = false;
            s.scan_failed = s.scan_failed || cut;
            s.scan_queued = false;
            s.scan_dispatched = false;
            s.stop_err = e;
            s.stop_done = s.stop_seq;
            s.stopping = false;
            unlock();
            if (cut) {
                char *json = NULL;
                if (espos_wifi_scan_json(&json) == ESP_OK) {
                    espos_httpd_sse_publish("wifi_scan", json);
                    free(json);
                }
            }
            xSemaphoreGive(s.stopped);
            break;
        }
        default:
            break;
        }
    }
}

void espos_wifi_dispatch(espos_wifi_event_t ev, const void *arg)
{
    if (!s.lock || !s.sm_ready) {
        return; /* driver events before the machine exists are meaningless */
    }
    lock();
    espos_wifi_sm_event(&s.sm, ev, arg);
    unlock();
    drain();
}

void espos_wifi_request_fresh_reconnect(void)
{
    if (!s.lock) {
        return;
    }
    lock();
    /* Under the lock: a stop's deinit must stay the last thing queued. */
    if (s.sm_ready) {
        queue_action(ACT_FRESH_RECONNECT, NULL);
    }
    unlock();
    drain();
}

void espos_wifi_request_band(bool move)
{
    if (!s.lock) {
        return;
    }
    lock();
    if (s.sm_ready) {
        queue_action(move ? ACT_BAND_MOVE : ACT_BAND_SCAN, NULL);
    }
    unlock();
    drain();
}

void espos_wifi_band_scan_end(void)
{
    if (!s.lock) {
        return;
    }
    lock();
    s.band_scanning = false;
    queue_scan_locked();
    unlock();
    drain();
}

/* A PUT touching several wifi keys notifies once per key; coalesce them so
 * the machine sees one EV_CONFIG with the complete new configuration. */
static void cfg_debounce_cb(TimerHandle_t t)
{
    (void)t;
    if (!s.started) {
        return;
    }
    /* Cleared before the read, so a request refused from here on is owed again. */
    atomic_store(&s.cfg_reload_owed, false);
    char old_ssid[33], old_psk[65];
    lock();
    strcpy(old_ssid, s.portal_ssid);
    strcpy(old_psk, s.portal_psk);
    const uint8_t unpin = pin_unread_expired_locked(s.drv->sm_port->now_ms(NULL));
    unlock();
    espos_wifi_cfg_t c;
    uint8_t slot[ESPOS_WIFI_MAX_NETWORKS] = { 0 };
    char rev[ESPOS_CONFIG_REVISION_LEN] = { 0 };
    const uint64_t read_stamp = espos_config_write_stamp();
    (void)espos_config_revision(rev, sizeof(rev)); /* before the read: a write in between makes it older, never newer */
    uint8_t bad_pins = 0, unread_pins = 0;
    bool complete = load_cfg(&c, slot, unpin, &bad_pins, &unread_pins);
    uint32_t stall_ms = load_stall_ms();
    int tx_power_dbm = load_tx_power_dbm();
    lock();
    pin_unread_track_locked(unread_pins, s.drv->sm_port->now_ms(NULL));
    bool slots_moved = memcmp(s.net_slot, slot, sizeof(s.net_slot)) != 0 || s.bad_pin_slots != bad_pins ||
                       s.unread_pin_slots != unread_pins;
    bool rev_moved = strcmp(s.cfg_rev, rev) != 0;
    memcpy(s.net_slot, slot, sizeof(s.net_slot));
    s.bad_pin_slots = bad_pins;
    s.unread_pin_slots = unread_pins;
    memcpy(s.cfg_rev, rev, sizeof(s.cfg_rev));
    s.cfg_read_stamp = read_stamp;
    if (!complete) {
        atomic_store(&s.cfg_reload_owed, true); /* the stall tick reads again */
    }
    s.stall.ms = stall_ms;
    /* Applied at once, through the drainer like every other driver call. */
    if (s.drv->set_tx_power && s.sm_ready && espos_wifi_txp_request(&s.txp, tx_power_dbm)) {
        queue_action(ACT_TX_POWER, NULL);
    }
    /* Only what the station connects with: a power-save or portal tweak does
     * not make the old networks any likelier to work. New networks deserve a
     * full allowance, including the one restart. */
    if (c.sta_enabled != s.sm.cfg.sta_enabled || c.net_count != s.sm.cfg.net_count ||
        memcmp(c.nets, s.sm.cfg.nets, sizeof(c.nets)) != 0) {
        espos_wifi_stall_reset(&s.stall.tracker);
        s.stall.suppressed = false;
    }
    queue_stall_report_locked();
    /* With the slot mapping, in one step: a status read in between would pair
     * the old networks (and their refusals) with the new slots. */
    if (s.sm_ready) {
        espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_CONFIG, &c);
        /* The machine reports nothing when only slots moved, nor when a
         * password changed and back left the networks as they were: the page
         * would keep the old revision on a refusal and its repair be refused. */
        if (slots_moved || rev_moved) {
            on_status_changed(NULL);
        }
    }
    unlock();
    drain();
    lock();
    bool portal_changed = strcmp(old_ssid, s.portal_ssid) != 0 || strcmp(old_psk, s.portal_psk) != 0;
    unlock();
    if (portal_changed) {
        espos_wifi_dispatch(ESPOS_WIFI_EV_PORTAL_RECONFIG, NULL);
    }
}

static void on_config_change(const char *ns, const char *key, void *arg)
{
    (void)key;
    (void)arg;
    if (strcmp(ns, ESPOS_CFG_NS_WIFI) != 0 || !s.started || !s.cfg_debounce) {
        return;
    }
    request_cfg_reload();
}

/* -------------------------------------------------------------- status */

/* Lock held. Never calls into the driver (a hosted RPC could block while
 * the event task waits for this lock); the live RSSI is added by callers
 * that run outside the lock. */
static void snapshot_locked(espos_wifi_status_t *out)
{
    memset(out, 0, sizeof(*out));
    out->sm = s.sm.st;
    out->backoff_remaining_ms = espos_wifi_sm_backoff_remaining_ms(&s.sm);
    if (out->sm.state == ESPOS_WIFI_ST_CONNECTED) {
        uint32_t nowms = s.drv->sm_port->now_ms(NULL);
        out->connected_s = (nowms - out->sm.connected_since_ms) / 1000;
        out->rssi = out->sm.link.rssi; /* from the association event */
    }
    for (size_t i = 0; i < s.sm.cfg.net_count && i < 8; i++) {
        if (out->sm.refused_mask & (1u << i)) {
            out->refused_key[out->refused_count] = espos_wifi_psk_is_key(s.sm.cfg.nets[i].psk);
            out->refused_slot[out->refused_count] = s.net_slot[i];
            if (s.sm.cfg.nets[i].has_bssid) {
                const uint8_t *b = s.sm.cfg.nets[i].bssid;
                snprintf(out->refused_bssid[out->refused_count], sizeof(out->refused_bssid[0]),
                         "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
            }
            strcpy(out->refused_ssid[out->refused_count++], s.sm.cfg.nets[i].ssid);
        }
    }
    out->bad_pin_slots = s.bad_pin_slots;
    out->unread_pin_slots = s.unread_pin_slots;
    out->network_slot = s.sm.st.net_index >= 0 && (size_t)s.sm.st.net_index < s.sm.cfg.net_count ? (int8_t)s.net_slot[s.sm.st.net_index] : -1;
    _Static_assert(sizeof(out->cfg_rev) == sizeof(s.cfg_rev), "cfg_rev holds a config revision");
    memcpy(out->cfg_rev, s.cfg_rev, sizeof(out->cfg_rev));
    strcpy(out->hostname, s.hostname);
    strcpy(out->portal_ssid, s.portal_ssid);
    snprintf(out->portal_ip, sizeof(out->portal_ip), "%s", s.drv->portal_ip ? s.drv->portal_ip : "");
}

esp_err_t espos_wifi_refresh_rssi(void)
{
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s.drv || !s.drv->rssi) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    lock();
    bool connected = (s.sm.st.state == ESPOS_WIFI_ST_CONNECTED);
    unlock();
    if (!connected) {
        return ESP_ERR_INVALID_STATE;
    }
    /* MAY BLOCK. On co-processor boards this is an RPC to the radio and
     * can take the transport timeout to fail. Never call it from a UI,
     * render or event task — that is exactly the bug this API exists to
     * keep out of espos_wifi_get_status(). */
    int8_t r = s.drv->rssi();
    if (!r) {
        return ESP_FAIL;
    }
    lock();
    s.sm.st.link.rssi = r;
    queue_net_report_locked(); /* espos_net_status_t.rssi follows */
    unlock();
    drain();
    return ESP_OK;
}

esp_err_t espos_wifi_get_status(espos_wifi_status_t *out)
{
    if (!out || !s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    snapshot_locked(out);
    unlock();
    /* Deliberately no driver call here.
     *
     * This used to ask the driver for a live RSSI. On co-processor
     * boards (esp_hosted: P4 host, C6 radio) that is a synchronous RPC
     * across the SDIO link, and callers poll status from wherever they
     * like — including a UI or render task once a second. When the link
     * wedges, every one of those calls blocks for the RPC timeout and
     * the caller's task stalls with it; a status label on a display
     * task is enough to freeze the whole UI. Worse, the timeout path in
     * esp_hosted destroys an already-NULL semaphore
     * (rpc_core.c, wait_for_sync_response) and asserts, so a transport
     * wedge turns into a panic on whichever task happened to ask.
     *
     * A status snapshot must never depend on the radio answering.
     * out->rssi is the value cached at association or by the last
     * espos_wifi_refresh_rssi(); espos_net's copy follows from the
     * espos_wifi task. */
    return ESP_OK;
}

static void bssid_str(const uint8_t b[6], char out[18])
{
    snprintf(out, 18, "%02x:%02x:%02x:%02x:%02x:%02x", b[0], b[1], b[2], b[3], b[4], b[5]);
}

static char *status_to_json(const espos_wifi_status_t *st)
{
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return NULL;
    }
    cJSON_AddStringToObject(root, "state", espos_wifi_state_str(st->sm.state));
    cJSON_AddBoolToObject(root, "sta_enabled", st->sm.sta_enabled);
    cJSON_AddStringToObject(root, "hostname", st->hostname);
    cJSON_AddNumberToObject(root, "network_index", st->sm.net_index);
    if (st->network_slot >= 0) {
        cJSON_AddNumberToObject(root, "network_slot", st->network_slot);
    }
    if (st->sm.state == ESPOS_WIFI_ST_CONNECTED || st->sm.state == ESPOS_WIFI_ST_OBTAINING_IP) {
        char b[18];
        bssid_str(st->sm.link.bssid, b);
        cJSON_AddStringToObject(root, "ssid", st->sm.link.ssid);
        cJSON_AddStringToObject(root, "bssid", b);
        cJSON_AddNumberToObject(root, "channel", st->sm.link.channel);
        cJSON_AddNumberToObject(root, "rssi", st->rssi ? st->rssi : st->sm.link.rssi);
    }
    if (st->sm.state == ESPOS_WIFI_ST_CONNECTED) {
        cJSON_AddStringToObject(root, "ip", st->sm.ip.ip);
        cJSON_AddStringToObject(root, "netmask", st->sm.ip.netmask);
        cJSON_AddStringToObject(root, "gateway", st->sm.ip.gateway);
        cJSON_AddNumberToObject(root, "connected_s", st->connected_s);
    }
    cJSON *reason = cJSON_AddObjectToObject(root, "reason");
    if (reason) {
        cJSON_AddNumberToObject(reason, "code", st->sm.reason);
        cJSON_AddStringToObject(reason, "text", espos_wifi_reason_str(st->sm.reason));
    }
    if (st->sm.state == ESPOS_WIFI_ST_BACKOFF) {
        cJSON_AddNumberToObject(root, "backoff_ms", st->backoff_remaining_ms);
    }
    /* Which saved networks refused their password, so the page can ask for
     * a new one where it is wrong instead of leaving "wrong password" to be
     * read as a typo somewhere (espOS #430). */
    cJSON *refused = cJSON_AddArrayToObject(root, "refused");
    for (uint8_t i = 0; refused && i < st->refused_count; i++) {
        cJSON *r = cJSON_CreateObject();
        if (!r) {
            break;
        }
        cJSON_AddStringToObject(r, "ssid", st->refused_ssid[i]);
        cJSON_AddNumberToObject(r, "slot", st->refused_slot[i]); /* ssidN: two slots may share an SSID */
        cJSON_AddStringToObject(r, "bssid", st->refused_bssid[i]);
        /* For "_expect": the password unchanged since what was refused was read. */
        if (st->cfg_rev[0]) {
            cJSON_AddStringToObject(r, "rev", st->cfg_rev);
        }
        /* The page cannot tell: GET /config masks the password. */
        cJSON_AddBoolToObject(r, "key", st->refused_key[i]);
        cJSON_AddItemToArray(refused, r);
    }
    /* Saved networks joined without a pin that is no BSSID (Config takes any
     * text there) or left out while the pin fails to read: the page is where
     * the operator learns of either. */
    cJSON *bad_pin = cJSON_AddArrayToObject(root, "bad_pin");
    cJSON *pin_unread = cJSON_AddArrayToObject(root, "pin_unread");
    for (int i = 0; bad_pin && pin_unread && i < 8; i++) {
        if (st->bad_pin_slots & (1u << i)) {
            cJSON_AddItemToArray(bad_pin, cJSON_CreateNumber(i));
        }
        if (st->unread_pin_slots & (1u << i)) {
            cJSON_AddItemToArray(pin_unread, cJSON_CreateNumber(i));
        }
    }
    cJSON_AddNumberToObject(root, "attempt", st->sm.attempt);
    cJSON_AddNumberToObject(root, "round", st->sm.round);
    cJSON_AddNumberToObject(root, "connect_count", st->sm.connect_count);
    cJSON_AddNumberToObject(root, "disconnect_count", st->sm.disconnect_count);
    cJSON *portal = cJSON_AddObjectToObject(root, "portal");
    if (portal) {
        cJSON_AddBoolToObject(portal, "active", st->sm.portal_active);
        cJSON_AddStringToObject(portal, "ssid", st->portal_ssid);
        /* Why it is up or down, not only which: "active": false with
         * "force": "down" is an application holding it shut, and reads
         * nothing like the same state as plain "active": false. */
        cJSON_AddStringToObject(portal, "force", espos_wifi_portal_force_str(st->sm.portal_force));
        /* The station waits for the portal's user before its next attempt. */
        cJSON_AddBoolToObject(portal, "hold", st->sm.portal_hold);
        if (st->sm.portal_active) {
            cJSON_AddStringToObject(portal, "ip", st->portal_ip);
            cJSON_AddNumberToObject(portal, "clients", st->sm.portal_clients);
        }
    }
    char *txt = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return txt;
}

static char *status_json_locked(void)
{
    espos_wifi_status_t st;
    snapshot_locked(&st);
    return status_to_json(&st);
}

esp_err_t espos_wifi_status_json(char **out_json)
{
    if (!out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    espos_wifi_status_t st;
    esp_err_t err = espos_wifi_get_status(&st); /* includes the live RSSI */
    if (err != ESP_OK) {
        return err;
    }
    *out_json = status_to_json(&st);
    return *out_json ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ---------------------------------------------------------------- scan */

/* Under the lock. A scan whose result never came (the port wrote its
 * SCAN_DONE off as lost) must not read as running for good: not to the web
 * UI, nor to the band check, which waits for it. */
static bool scan_running(void)
{
    /* A queued scan waits for a round of attempts (no gap between them),
     * each bounded by the connect timeout. */
    uint32_t nets = s.sm.cfg.net_count ? (uint32_t)s.sm.cfg.net_count : 1u;
    uint32_t stale = s.scan_queued ? nets * s.sm.cfg.connect_timeout_ms + ESPOS_WIFI_SCAN_STALE_MS
                                   : ESPOS_WIFI_SCAN_STALE_MS;
    if (s.scanning && s.drv->sm_port->now_ms(NULL) - s.scan_ms >= stale) {
        s.scanning = false; /* and stays so past a clock wrap */
        s.scan_queued = false;
        s.scan_dispatched = false;
        s.scan_lost = true;
        s.scan_failed = true;
    }
    return s.scanning;
}

/* Under the lock. The band scan takes about 120 ms, a few seconds when it
 * covers all of 5 GHz; one still marked running long after that has lost its
 * result, and must keep neither the setup
 * portal from listing networks nor the next check from running. By then the
 * port no longer gives the next result to it (wifi_scanq.c). */
static bool band_running(void)
{
    if (s.band_scanning && s.drv->sm_port->now_ms(NULL) - s.band_scan_ms >= ESPOS_WIFI_BAND_SCAN_STALE_MS) {
        s.band_scanning = false;
    }
    return s.band_scanning;
}

esp_err_t espos_wifi_scan_start(void)
{
    if (!s.lock || !s.drv->scan_start) {
        return ESP_ERR_INVALID_STATE;
    }
    lock();
    /* The endpoints outlive a stop; a scan accepted then would never run. */
    if (!s.started || s.stopping || !s.sm_ready) {
        unlock();
        return ESP_ERR_INVALID_STATE;
    }
    if (scan_running()) {
        queue_scan_locked(); /* a queued one may be free to go by now */
        unlock();
        drain();
        return ESP_OK;
    }
    s.scanning = true;
    s.scan_failed = false;
    s.scan_ms = s.drv->sm_port->now_ms(NULL);
    uint32_t gen = ++s.scan_gen;
    if (band_running() || s.sm.connect_in_flight) {
        s.scan_queued = true; /* started by the drainer once the radio is free */
        unlock();
        return ESP_OK;
    }
    unlock();
    esp_err_t err = s.drv->scan_start(gen);
    if (err == ESP_ERR_INVALID_STATE) {
        /* The driver is busy for a reason the machine does not show (its
         * association, or a scan it runs for one): wait for the next change. */
        lock();
        if (s.scanning && s.scan_gen == gen) {
            s.scan_queued = true;
        }
        unlock();
        return ESP_OK;
    }
    if (err != ESP_OK) {
        lock();
        bool mine = s.scan_gen == gen;
        if (mine) {
            scan_failed_locked(); /* GET /wifi/scan says so too, beside the old results */
        }
        unlock();
        if (mine) {
            scan_publish(); /* other pages waiting on this scan */
        }
    }
    return err;
}

bool espos_wifi_scan_queued(void)
{
    if (!s.lock) {
        return false;
    }
    lock();
    bool q = scan_running() && s.scan_queued;
    unlock();
    return q;
}

/* Lock held. Reported as failed, not as an empty result: the cached results
 * and their age stay what the last scan found. */
static void scan_failed_locked(void)
{
    s.scanning = false;
    s.scan_failed = true;
    s.scan_queued = false;
    s.scan_dispatched = false;
}

static void scan_publish(void)
{
    char *json = NULL;
    if (espos_wifi_scan_json(&json) == ESP_OK) { /* the page stops waiting */
        espos_httpd_sse_publish("wifi_scan", json);
        free(json);
    }
}

void espos_wifi_scan_failed(uint32_t gen)
{
    lock();
    /* The late end of one written off: a newer scan, started or still
     * queued, is not the one that failed. */
    if (gen != s.scan_gen || (s.scanning && s.scan_queued)) {
        unlock();
        return;
    }
    scan_failed_locked();
    unlock();
    scan_publish();
}

void espos_wifi_set_verifying(bool verifying)
{
    s.verifying = verifying;
    if (!s.lock) {
        return; /* applied when the machine is created */
    }
    lock();
    bool change = s.sm_ready && s.sm.verifying != verifying;
    if (change) {
        espos_wifi_sm_set_verifying(&s.sm, verifying);
    }
    unlock();
    if (change) {
        drain();
    }
}

void espos_wifi_scan_done(uint32_t gen, const espos_wifi_scan_entry_t *entries, size_t n)
{
    lock();
    if (gen != s.scan_gen || (s.scanning && s.scan_queued)) {
        /* The late result of a scan written off. A newer scan is on the radio
         * or waiting for it, and this is not its survey; with none, the late
         * survey is still the newest there is. */
        unlock();
        return;
    }
    if (n > SCAN_MAX) {
        n = SCAN_MAX;
    }
    if (n) {
        memcpy(s.scan, entries, n * sizeof(*entries));
    }
    s.scan_count = n;
    s.scanning = false;
    s.scan_failed = false;
    s.scan_queued = false;
    s.scan_dispatched = false;
    s.scan_done_ms = s.drv->sm_port->now_ms(NULL);
    unlock();
    char *json = NULL;
    if (espos_wifi_scan_json(&json) == ESP_OK) {
        espos_httpd_sse_publish("wifi_scan", json);
        free(json);
    }
}

static const char *auth_str(uint8_t a)
{
    /* wifi_auth_mode_t: 0 open, 1 WEP, 2 WPA, 3 WPA2, 4 WPA/WPA2, 5 ENT, 6 WPA3, 7 WPA2/WPA3, 8 WAPI, 9 OWE, 10 WPA3-ENT-192 */
    switch (a) {
    case 0: return "open";
    case 1: return "wep";
    case 2: return "wpa";
    case 3: return "wpa2";
    case 4: return "wpa/wpa2";
    case 5: return "wpa2-enterprise";
    case 6: return "wpa3";
    case 7: return "wpa2/wpa3";
    case 8: return "wapi";
    case 9: return "owe";
    default: return "other";
    }
}

esp_err_t espos_wifi_scan_json(char **out_json)
{
    if (!out_json) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_json = NULL;
    if (!s.lock) {
        return ESP_ERR_INVALID_STATE;
    }
    cJSON *root = cJSON_CreateObject();
    if (!root) {
        return ESP_ERR_NO_MEM;
    }
    lock();
    cJSON_AddBoolToObject(root, "scanning", scan_running());
    cJSON_AddBoolToObject(root, "queued", s.scanning && s.scan_queued);
    cJSON_AddBoolToObject(root, "failed", s.scan_failed);
    if (s.scan_done_ms) {
        cJSON_AddNumberToObject(root, "age_s", (s.drv->sm_port->now_ms(NULL) - s.scan_done_ms) / 1000);
    } else {
        cJSON_AddNullToObject(root, "age_s");
    }
    cJSON *arr = cJSON_AddArrayToObject(root, "results");
    for (size_t i = 0; arr && i < s.scan_count; i++) {
        cJSON *e = cJSON_CreateObject();
        if (!e) {
            break;
        }
        char b[18];
        bssid_str(s.scan[i].bssid, b);
        cJSON_AddStringToObject(e, "ssid", s.scan[i].ssid);
        cJSON_AddStringToObject(e, "bssid", b);
        cJSON_AddNumberToObject(e, "rssi", s.scan[i].rssi);
        cJSON_AddNumberToObject(e, "channel", s.scan[i].channel);
        cJSON_AddStringToObject(e, "auth", auth_str(s.scan[i].authmode));
        cJSON_AddItemToArray(arr, e);
    }
    unlock();
    *out_json = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return *out_json ? ESP_OK : ESP_ERR_NO_MEM;
}

/* ------------------------------------------------------------ SSE hello */

static void sse_hello(int client, void *arg)
{
    (void)arg;
    char *json = NULL;
    if (espos_wifi_status_json(&json) == ESP_OK) {
        espos_httpd_sse_send(client, "wifi", json);
        free(json);
    }
}

/* ------------------------------------------------------------ lifecycle */

/* ------------------------------------------------- the other transports */

/* Whether something that is not this station is carrying the network.
 *
 * Read from espos_net rather than tracked here: it already decides which
 * interface holds the default route, including the preference between
 * Ethernet and WiFi when both are up. */
static bool other_net_up(void)
{
    espos_net_status_t ns;
    if (espos_net_get_status(&ns) != ESP_OK) {
        return false;
    }
    return ns.up && ns.iface != ESPOS_NET_IF_WIFI_STA;
}

/* Take the reading and hand it over as one step, under the lock the machine is
 * already serialised by.
 *
 * Both callers do it this way, which is what keeps them from fighting: reading
 * outside the lock would let a stale snapshot taken before an event land after
 * it and undo it, and the two callers are a task and the event loop. Whoever
 * takes the lock last therefore writes what was true when it looked, and any
 * change after that posts its own event.
 *
 * espos_net's lock is taken inside ours, never the other way round: espos_net
 * posts to the bus (asynchronous) rather than calling subscribers here, and
 * this component's own espos_net_report() calls are made by the drainer
 * outside the lock. */
static void push_other_net(void)
{
    if (!s.lock || !s.sm_ready) {
        return;
    }
    lock();
    bool up = other_net_up();
    espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_OTHER_NET, &up);
    unlock();
    drain();
}

/* On the event bus rather than espos_net_subscribe(): a subscriber callback
 * runs on whichever task reported, and this component is itself one of the
 * reporters -- our own drainer calling espos_net_report() would re-enter us.
 * The bus delivers on the system event task instead, which is also how
 * espos_net's own mDNS watcher listens. */
static void on_network_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    /* Re-read rather than trust the event id: NETWORK_UP also fires when the
     * route merely MOVES, so "up" alone does not say which interface has it,
     * and this station coming up posts the same event. */
    push_other_net();
}

esp_err_t espos_wifi_start(void)
{
    if (s.started) {
        return ESP_OK;
    }
    if (s.stopping) {
        ESP_LOGE(TAG, "espos_wifi_start: the last stop is still shutting the driver down");
        return ESP_ERR_INVALID_STATE;
    }
    /* The /wifi endpoints and the portal's page live on the HTTP server; a
     * portal that comes up with nothing to serve is the worst first
     * impression a device can make. */
    if (!espos_httpd_handle()) {
        ESP_LOGE(TAG, "espos_wifi_start: call espos_httpd_start() first (or espos_start())");
        return ESP_ERR_INVALID_STATE;
    }
    /* The device id, the hostname and the route this station reports into
     * are espos_net's, as is the mDNS responder that used to be started here;
     * the netif gets its hostname from espos_net the moment the port registers it. */
    espos_net_status_t ns;
    if (espos_net_get_status(&ns) != ESP_OK) {
        ESP_LOGE(TAG, "espos_wifi_start: call espos_net_start() first (or espos_start())");
        return ESP_ERR_INVALID_STATE;
    }
    s.drv = espos_wifi_driver();
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
        if (!s.lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s.stopped) {
        s.stopped = xSemaphoreCreateBinary();
        if (!s.stopped) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* Created once and kept across stop/start, like the timers. */
    if (!s.drainer && xTaskCreate(drain_task, "espos_wifi", CONFIG_ESPOS_WIFI_DRAIN_TASK_STACK, NULL,
                                  CONFIG_ESPOS_WIFI_DRAIN_TASK_PRIO, &s.drainer) != pdPASS) {
        s.drainer = NULL;
        return ESP_ERR_NO_MEM;
    }
    if (!s.cfg_debounce) {
        s.cfg_debounce = xTimerCreate("wifi_cfg", pdMS_TO_TICKS(150), pdFALSE, NULL, cfg_debounce_cb);
        if (!s.cfg_debounce) {
            return ESP_ERR_NO_MEM;
        }
    }
    if (!s.stall.timer) {
        s.stall.timer = xTimerCreate("wifi_stall", pdMS_TO_TICKS(STALL_TICK_MS), pdTRUE, NULL, stall_timer_cb);
        if (!s.stall.timer) {
            return ESP_ERR_NO_MEM;
        }
    }
    /* Started before anything else, as the callback idles until the machine
     * is ready: it is what retries every refused request, so without it a
     * start would run with nothing to repair a lost reload or power limit. */
    if (xTimerStart(s.stall.timer, pdMS_TO_TICKS(1000)) != pdPASS) {
        ESP_LOGE(TAG, "espos_wifi_start: the timer queue refused the stall timer");
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = s.drv->init();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "driver init failed: %s", esp_err_to_name(err));
        return err;
    }
    /* After init: the co-processor link has to exist before we can ask
     * it for a heartbeat. Failure here costs wedge detection, not WiFi,
     * so it is logged inside and never fails the start. */
    (void)espos_wifi_hosted_watchdog_start();
    espos_wifi_cfg_t cfg;
    /* Published with the machine below: a status read in between must not
     * pair the last start's refusals with this start's slots. */
    uint8_t slot[ESPOS_WIFI_MAX_NETWORKS] = { 0 };
    char rev[ESPOS_CONFIG_REVISION_LEN] = { 0 };
    atomic_store(&s.cfg_reload_owed, false); /* a reload owed by the last run: this read below pays it */
    const uint64_t read_stamp = espos_config_write_stamp();
    (void)espos_config_revision(rev, sizeof(rev));
    uint8_t bad_pins = 0, unread_pins = 0;
    lock();
    const uint8_t unpin = pin_unread_expired_locked(s.drv->sm_port->now_ms(NULL));
    unlock();
    const bool complete = load_cfg(&cfg, slot, unpin, &bad_pins, &unread_pins);
    if (s.drv->set_ps) {
        char ps[8] = "none";
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_PS_MODE, ps, sizeof(ps), NULL);
        const char *effective = espos_wifi_ps_effective(ps, ESPOS_WIFI_I154_COEX);
        if (strcmp(effective, ps) != 0) {
            ESP_LOGI(TAG, "power save '%s' runs as '%s': 802.15.4 shares the radio", ps, effective);
        }
        s.drv->set_ps(effective);
    }
    espos_wifi_txp_init(&s.txp, load_tx_power_dbm());
    if (s.drv->set_tx_power) {
        /* A refusal is retried on the stall tick. */
        espos_wifi_txp_done(&s.txp, s.txp.dbm, s.drv->set_tx_power(s.txp.dbm) == ESP_OK);
    }

    /* The SM sees deferred wrappers: driver calls run after the lock is
     * released (see drain()); timer/clock/random stay direct. */
    static espos_wifi_port_t port;
    port = *s.drv->sm_port;
    port.connect = q_connect;
    port.disconnect = q_disconnect;
    port.portal_start = q_portal_start;
    port.portal_stop = q_portal_stop;
    port.status_changed = on_status_changed;
    /* One restart per outage. A boot that follows a wifiStalled restart does
     * not restart for it again until it has connected once: if the restart did
     * not bring the AP back, the AP is gone, and a loop would only cost the
     * device its state every stall_s for as long as it stays gone. The latch
     * is kept current from then on, so this reads the same after a stop and
     * start as it did at boot. */
    bool held_off = s.drv->stall_latch && *s.drv->stall_latch == ESPOS_WIFI_STALL_LATCHED;
    if (held_off) {
        ESP_LOGW(TAG, "restarted for " ESPOS_WIFI_STALL_KEY " before; not again until WiFi connects");
    }
    uint32_t stall_ms = load_stall_ms();
    lock();
    espos_wifi_sm_init(&s.sm, &port, NULL, &cfg);
    memcpy(s.net_slot, slot, sizeof(s.net_slot));
    s.bad_pin_slots = bad_pins;
    s.unread_pin_slots = unread_pins;
    pin_unread_track_locked(unread_pins, s.drv->sm_port->now_ms(NULL));
    memcpy(s.cfg_rev, rev, sizeof(s.cfg_rev));
    s.cfg_read_stamp = read_stamp;
    if (!complete) {
        atomic_store(&s.cfg_reload_owed, true);
    }
    s.sm.verifying = s.verifying;
    espos_wifi_stall_reset(&s.stall.tracker);
    s.stall.ms = stall_ms;
    s.stall.suppressed = held_off;
    s.sm_ready = true;
    unlock();

    if (!s.api_registered) {
        /* URI handlers and the SSE hook survive stop(); register once. */
        ESP_ERROR_CHECK(espos_wifi_register_api());
        espos_httpd_sse_on_connect(sse_hello, NULL);
        s.api_registered = true;
    }
    if (espos_config_subscribe(on_config_change, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "no config subscription: WiFi settings apply on the stall tick, up to 10 s late");
    }
    s.started = true;
    /* A write between the read above and here notified nobody listening:
     * read again, or the machine runs on it with an older revision than
     * its credentials, and a repair bound to that refusal could never hold. */
    if (espos_config_write_stamp() != read_stamp) {
        request_cfg_reload();
    }
    /* Subscribed before the first reading is taken, not after: a link coming
     * up in between would otherwise be delivered to nobody and the seeded
     * value would stand unchallenged. */
    (void)espos_event_subscribe(ESPOS_EVENT_NETWORK_UP, on_network_event, NULL);
    (void)espos_event_subscribe(ESPOS_EVENT_NETWORK_DOWN, on_network_event, NULL);

    /* Read before the narration below, which is otherwise a lie: on an
     * Ethernet-only device the portal is suppressed, and telling an operator
     * to join an access point that will never appear is worse than saying
     * nothing. This reading is for the message only; the machine gets its own
     * through push_other_net() below. */
    bool other = other_net_up();
    bool portal_expected = cfg.portal_enabled && (!other || cfg.portal_online);

    ESP_LOGI(TAG, "hostname %s, %u network(s), portal %s", s.hostname, (unsigned)cfg.net_count,
             !cfg.portal_enabled ? "off" : portal_expected ? s.portal_ssid
                                                           : "suppressed (another transport is up)");
    if (cfg.net_count == 0 && portal_expected) {
        /* The machine brings the portal up at once when nothing is
         * configured; say what to do next before the driver lines start. */
        ESP_LOGI(TAG, "no network configured: join \"%s\" and open http://%s", s.portal_ssid,
                 s.drv->portal_ip ? s.drv->portal_ip : "192.168.4.1");
    } else if (cfg.net_count == 0 && cfg.portal_enabled) {
        ESP_LOGI(TAG, "no WiFi network configured; reachable over the transport that is up "
                      "(set wifi.portal_online to raise the access point anyway)");
    }
    /* Seeded before EV_START, because Ethernet is usually up by now -- espOS
     * starts espos_net, and a consumer its own espos_eth, before the station.
     * Without it the machine would raise the portal on its first policy run
     * and take it down only at the next bus event, which on a link that never
     * changes again would be never. */
    push_other_net();
    espos_wifi_dispatch(ESPOS_WIFI_EV_START, NULL);
    return ESP_OK;
}

esp_err_t espos_wifi_portal_open(bool up)
{
    if (!s.lock || !s.sm_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    espos_wifi_portal_force_t want = up ? ESPOS_WIFI_PORTAL_UP : ESPOS_WIFI_PORTAL_DOWN;
    espos_wifi_dispatch(ESPOS_WIFI_EV_PORTAL_FORCE, &want);
    return ESP_OK;
}

esp_err_t espos_wifi_portal_auto(void)
{
    if (!s.lock || !s.sm_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    espos_wifi_portal_force_t want = ESPOS_WIFI_PORTAL_AUTO;
    espos_wifi_dispatch(ESPOS_WIFI_EV_PORTAL_FORCE, &want);
    return ESP_OK;
}

esp_err_t espos_wifi_stop(void)
{
    /* On the drainer (an espos_net subscriber or a health sink) a stop would
     * have to run the queue nested inside the report it was called from. */
    if (s.drainer && xTaskGetCurrentTaskHandle() == s.drainer) {
        ESP_LOGE(TAG, "espos_wifi_stop: not from an espos_net callback or health sink");
        return ESP_ERR_INVALID_STATE;
    }
    if (!s.lock) {
        return ESP_OK; /* never started */
    }
    lock();
    bool busy = s.stopping, running = s.started;
    if (running && !busy) {
        s.started = false; /* this caller owns the stop */
        s.stopping = true; /* and start() waits for its deinit */
        s.stop_seq++;
        s.stop_waiters++;
    }
    uint32_t seq = s.stop_seq;
    unlock();
    if (busy) {
        return ESP_ERR_INVALID_STATE; /* another stop is still shutting the driver down */
    }
    if (!running) {
        return ESP_OK;
    }
    espos_config_unsubscribe(on_config_change, NULL);
    (void)espos_event_unsubscribe(ESPOS_EVENT_NETWORK_UP, on_network_event);
    (void)espos_event_unsubscribe(ESPOS_EVENT_NETWORK_DOWN, on_network_event);
    xTimerStop(s.cfg_debounce, 0);
    xTimerStop(s.stall.timer, 0);
    /* The machine stops and the driver's deinit goes in behind whatever the
     * stop queued, all under one lock: no event dispatches after it (deinit
     * raises some), and nothing reaches a driver that is already down. */
    lock();
    espos_wifi_sm_event(&s.sm, ESPOS_WIFI_EV_STOP, NULL);
    s.sm_ready = false;
    queue_action(ACT_DEINIT, NULL);
    unlock();
    xTaskNotifyGive(s.drainer);
    TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(10000);
    esp_err_t err = ESP_ERR_TIMEOUT;
    for (;;) {
        lock();
        bool done = (int32_t)(s.stop_done - seq) >= 0;
        if (done) {
            err = s.stop_err;
        }
        unlock();
        if (done) {
            break;
        }
        TickType_t now = xTaskGetTickCount();
        if ((int32_t)(deadline - now) <= 0 || xSemaphoreTake(s.stopped, deadline - now) != pdTRUE) {
            ESP_LOGW(TAG, "radio still busy after 10 s; the driver stops when it answers");
            break;
        }
        lock();
        bool hand_back = (int32_t)(s.stop_done - seq) < 0 && s.stop_waiters > 1;
        unlock();
        if (hand_back) {
            /* An earlier stop's, whose waiter has not woken yet. Without one,
             * the give is stale (its stop timed out) and is dropped. */
            xSemaphoreGive(s.stopped);
            vTaskDelay(1);
        }
    }
    lock();
    s.stop_waiters--;
    unlock();
    return err;
}
