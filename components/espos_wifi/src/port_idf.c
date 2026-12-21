/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Device port: esp_wifi / esp_netif / esp_event glue for the state
 * machine. On ESP32-P4 the same calls reach the C6 co-processor through
 * esp_wifi_remote; nothing here knows the difference.
 */
#include <inttypes.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/timers.h"
#include "esp_event.h"
#include "wifi_last_ap.h"

#include "esp_attr.h"
#include "esp_coexist.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_netif_net_stack.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#if CONFIG_ESPOS_WIFI_BAND_NEIGHBOR_REPORT
#include "esp_rrm.h"
#endif
#include "lwip/netif.h"
#include "sdkconfig.h"

#include "espos_cfg_keys.h"
#include "espos_config.h"
#include "espos_net.h"
#include "espos_wifi_priv.h"
#include "wifi_band.h"
#include "wifi_scanq.h"
#include "wifi_fresh.h"
#include "wifi_hold.h"
#include "wifi_ps.h"

static const char *TAG = "espos_wifi";

#define PORTAL_IP "192.168.4.1"

static esp_netif_t *s_sta_netif;
static esp_netif_t *s_ap_netif;
static TimerHandle_t s_timer;
/* Set on the espos_wifi task, read on the event loop. */
static atomic_bool s_disconnect_requested; /* our own esp_wifi_disconnect() is in flight */
static bool s_portal_up;
/* Counted on the event loop, zeroed on the espos_wifi task. */
static atomic_int s_portal_clients;
static bool s_inited;

/* wifi.tx_power as the driver takes it (0.25 dBm steps), 0 = no limit of ours.
 * s_tx_limited says whether the running driver has our limit, so going back
 * to 0 knows to lift it; a driver restart starts from its default again.
 * s_tx_pending says the driver refused the last attempt, so the same value
 * asked for again still reaches it. */
static int s_tx_qdbm;
static bool s_tx_limited;
static bool s_tx_pending;

/* Has to run after esp_wifi_start(). Applied again after every mode change,
 * since nothing promises the limit outlives one. `announce` logs the result,
 * which is left out on the portal's mode changes. */
static esp_err_t apply_tx_power(bool announce)
{
    if (!s_inited) {
        s_tx_pending = false; /* d_init applies it */
        return ESP_OK;
    }
    int q = s_tx_qdbm;
    if (q == 0) {
        if (!s_tx_limited) {
            s_tx_pending = false;
            return ESP_OK; /* the driver default already stands */
        }
        q = 84; /* lift ours: the driver holds this to the chip's and the country's own limit */
    }
    esp_err_t err = esp_wifi_set_max_tx_power((int8_t)q);
    s_tx_pending = err != ESP_OK;
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "transmit power limit not set: %s", esp_err_to_name(err));
        return err;
    }
    s_tx_limited = s_tx_qdbm != 0;
    if (announce) {
        int8_t got = 0;
        (void)esp_wifi_get_max_tx_power(&got);
        ESP_LOGI(TAG, "transmit power limit %s%d.%02d dBm", s_tx_limited ? "" : "lifted, now ", got / 4,
                 (got % 4) * 25);
    }
    return ESP_OK;
}
static char s_ssid[33];     /* of the current association, for the GOT_IP line */
static espos_wifi_fresh_t s_fresh; /* wifi.fresh_assoc */
/* Cached rather than read in the event handler: the getter waits on the config
 * store lock, which an import holds across all its NVS writes, and the event
 * loop must not stall behind that. */
static atomic_bool s_fresh_enabled;
/* Bumped by every connect or disconnect the state machine issues. The drop's
 * echo reconnects only if this is unchanged since the drop: otherwise the state
 * machine has taken the radio back (or let it go) in between, from another task,
 * and a reconnect would act behind its back. */
static atomic_uint s_sm_radio_gen;
static atomic_uint s_fresh_gen;

/* Last AP we actually associated with, remembered across a disconnect so the
 * next attempts can go straight to it instead of scanning every channel first.
 *
 * WHY IT IS WORTH THE COMPLEXITY: a WIFI_ALL_CHANNEL_SCAN costs ~2.3 s before
 * `state: init -> auth` (measured on an ESP32-S3, espOS #136), and without a
 * remembered channel every attempt pays it -- including a reconnect to the AP the
 * device was just talking to. Against an AP that needs a few tries to complete
 * the handshake, that is 2.3 s added to each of them, which is what makes a
 * 30-60 s cold join out of a 2 s one.
 *
 * This is a CACHE, not a pin. espos_wifi_net_t.has_bssid is the pin -- an
 * operator saying "only ever this BSSID" -- and it must keep meaning that, so it
 * takes precedence and is never overwritten from here.
 *
 * The cache is allowed to be wrong, and a wrong channel costs time rather than an
 * attempt: wifi_sta_config_t.channel is documented as a HINT -- "scan starting
 * from the specified channel" -- so the driver orders its scan and still finds
 * the AP wherever it actually is. Measured downstream on hardware (espOS #136):
 * with the cache naming channel 1 and the AP moved to 6 and then to 11, both
 * connected on the FIRST attempt in 0.81-1.64 s, still under the ~2.41 s a full
 * scan costs. So the attempt budget below is not the mechanism that recovers a
 * moved AP -- the driver does that by itself -- it bounds how long a cache that
 * has gone stale for some OTHER reason (the AP replaced, the device carried to a
 * different one on the same SSID) keeps being preferred.
 *
 * Kept per SSID: reconnecting to a DIFFERENT network in the list must not reuse
 * another network's BSSID, which would pin the wrong AP entirely.
 *
 * RTC_NOINIT rather than plain static, because the reported case includes a
 * FRESH BOOT: a device that reboots -- an OTA, a watchdog, a power blip -- would
 * otherwise start with an empty cache and pay the full scan on exactly the
 * attempts this is meant to shorten. RTC memory survives a reset (and deep
 * sleep) but holds garbage after a cold power-on, so the magic and the checksum
 * are what tell "remembered" from "never written", the same pattern
 * espos_power/src/port_idf.c uses. A NVS write per association would be the
 * alternative and is worse: this changes on every roam and NVS has a finite
 * erase budget. */
static RTC_NOINIT_ATTR espos_wifi_last_ap_t s_last_ap;

#if CONFIG_SOC_WIFI_SUPPORT_5G
#define BAND_PREF     CONFIG_ESPOS_WIFI_RSSI_5G_ADJUSTMENT
#define BAND_STR2(x)  #x
#define BAND_STR(x)   BAND_STR2(x)
#define BAND_PREF_STR BAND_STR(CONFIG_ESPOS_WIFI_RSSI_5G_ADJUSTMENT)
#else
#define BAND_PREF 0
#endif

/* wifiStalled's "once per outage" (espos_wifi.c). RTC_NOINIT for the same
 * reason as s_last_ap, and because the health reset record is not enough: it
 * is gone after the next reset of any kind, so a co-processor watchdog restart
 * or an OTA during the held-off boot would re-arm the restart and start the
 * loop it exists to prevent. Garbage after a power-on reads as "not latched"
 * unless it happens to equal the magic, and a power-on is a fresh start anyway. */
static RTC_NOINIT_ATTR uint32_t s_stall_latch;

/* How many attempts may use the cached BSSID/channel before falling back to a
 * full scan. Small on purpose: the point is to remove the scan from the retries
 * that follow a handshake miss against an AP that is definitely there, not to
 * keep chasing an AP that has gone. Three covers the 1-3 misses reported in #136
 * while costing at most three fast failures when the AP really has moved. */
#define FAST_RECONNECT_ATTEMPTS 3

/* Fast attempts still available before falling back to a full scan. Refilled when
 * a connection actually WORKS (GOT_IP), so a device that keeps reconnecting to a
 * live AP keeps the shortcut, while one whose AP has gone -- or associates but
 * never leases an address -- spends the budget once and then scans properly.
 *
 * Initialised to the full budget, not 0: after a reboot the remembered AP is in
 * RTC memory but this counter is not, and starting empty would switch the cache
 * off for exactly the fresh-boot case it exists to help. A cold power-on gets the
 * budget too, but then espos_wifi_last_ap_usable() rejects the uninitialised record
 * and nothing is spent.
 *
 * Spent by p_connect() in the action task, refilled and given back on the event
 * loop, hence atomic. */
static atomic_uint s_fast_attempts_left = FAST_RECONNECT_ATTEMPTS;
/* The attempt in flight went straight to the remembered AP. Set by p_connect(),
 * taken by the attempt's association or failure: a failure while the address
 * is held may give the attempt back (espos_wifi_last_ap_refund()). */
static atomic_bool s_attempt_fast;

/* Owners of the scans still owed a SCAN_DONE (wifi_scanq.c): pushed by the
 * drainer as a scan starts, popped on the event loop. */
static espos_wifi_scanq_t s_scanq;
static portMUX_TYPE s_scanq_mux = portMUX_INITIALIZER_UNLOCKED;

static void scanq_push(espos_wifi_scan_owner_t owner, uint32_t tag, uint32_t lost_ms)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    taskENTER_CRITICAL(&s_scanq_mux);
    espos_wifi_scanq_push(&s_scanq, owner, tag, now, lost_ms);
    taskEXIT_CRITICAL(&s_scanq_mux);
}

static void scanq_unpush(void)
{
    taskENTER_CRITICAL(&s_scanq_mux);
    espos_wifi_scanq_unpush(&s_scanq);
    taskEXIT_CRITICAL(&s_scanq_mux);
}

/* *newer: another scan of the same owner is owed after this one. */
/* *late: nothing was owed, and this is the owner's own result after the one
 * it got was its predecessor's (espos_wifi_scanq_late). */
static espos_wifi_scan_owner_t scanq_pop(uint32_t *tag, bool *newer, bool *late)
{
    uint32_t now = (uint32_t)(esp_timer_get_time() / 1000);
    taskENTER_CRITICAL(&s_scanq_mux);
    espos_wifi_scan_owner_t owner = espos_wifi_scanq_pop(&s_scanq, tag);
    *newer = owner != ESPOS_WIFI_SCAN_NONE && espos_wifi_scanq_has(&s_scanq, owner, now);
    *late = false;
    if (owner == ESPOS_WIFI_SCAN_NONE) {
        owner = espos_wifi_scanq_late(&s_scanq, tag, now);
        *late = owner != ESPOS_WIFI_SCAN_NONE;
    }
    taskEXIT_CRITICAL(&s_scanq_mux);
    return owner;
}

static void scanq_reset(void)
{
    taskENTER_CRITICAL(&s_scanq_mux);
    espos_wifi_scanq_reset(&s_scanq);
    taskEXIT_CRITICAL(&s_scanq_mux);
}

#if CONFIG_SOC_WIFI_SUPPORT_5G && CONFIG_ESPOS_WIFI_BAND_RETURN_S > 0
#define BAND_RETURN 1
/* The 5 GHz AP this station was last on, per SSID like s_last_ap, and kept
 * apart from it: s_last_ap follows every join, so after a join on 2.4 GHz it
 * no longer says where 5 GHz was. The band check scans that one channel
 * (wifi_band.c). RTC_NOINIT for the same reasons as s_last_ap. */
static RTC_NOINIT_ATTR espos_wifi_last_ap_t s_last_5g;
/* Owned by the default event loop, as the hold is. */
static espos_wifi_band_t s_band = { .base_s = CONFIG_ESPOS_WIFI_BAND_RETURN_S };
/* Misses belong to one saved connection, and a new password under the same
 * SSID is a new one. The credentials of the attempt in flight (written by
 * p_connect, read on its association, under s_band_net_mux) and of the
 * association the misses were counted on (event loop only). Compared in full,
 * so no two connections can share a count. */
static espos_wifi_net_t s_attempt_net;
static espos_wifi_net_t s_band_net;
static portMUX_TYPE s_band_net_mux = portMUX_INITIALIZER_UNLOCKED;
static esp_timer_handle_t s_band_timer;
static const char s_band_base[] = "ESPOS_WIFI_BAND";
/* Channel of the current association, and whether the operator pinned its
 * BSSID: a pin means that AP and no other. Written on the event loop and by
 * p_connect, read on the event loop. */
static atomic_uint s_assoc_channel;
static atomic_bool s_assoc_pinned;
static atomic_bool s_attempt_pinned;
/* Moves on with every association, drop and stop: a band result or move
 * from an earlier association is void. */
static atomic_uint s_assoc_gen;
static atomic_uint s_band_scan_gen;
/* band_move left the 2.4 GHz AP; taken by the next association. */
static atomic_bool s_band_moved;
/* The 5 GHz AP the last check found, for band_move. Written on the event
 * loop before the move is queued, read by the drainer after it. */
static espos_wifi_last_ap_t s_band_target;
#if CONFIG_ESPOS_WIFI_BAND_NEIGHBOR_REPORT
#define BAND_NEIGHBORS 1
/* A check asked the AP for its neighbor report and scans once the answer
 * (or the supplicant's timeout, which posts an empty one) is in. Event loop. */
static bool s_nbr_wait;
static uint32_t s_nbr_gen;
#else
#define BAND_NEIGHBORS 0
#endif
#else
#define BAND_RETURN    0
#define BAND_NEIGHBORS 0
#endif

/* How the attempt in flight chose its access point, for the association's
 * log line: whether the driver weighed both bands or went where it was told. */
enum { JOIN_SCAN,
       JOIN_LAST_AP,
       JOIN_PINNED };
static atomic_uint s_join_how;

esp_err_t espos_wifi_portal_dns_start(const char *ip);
void espos_wifi_portal_dns_stop(void);

/* ----------------------------------------------------------- events */

/* Straight back to the AP we just left, on its channel, without a scan. The
 * state machine is still in CONNECTING with its connect timeout running, so if
 * this fails the disconnect or the timeout reaches it as a failed attempt and
 * its next p_connect() writes the full configuration again. Run by the drainer
 * (espos_wifi.c), so no connect or disconnect of the state machine's can slip
 * in between the generation check and esp_wifi_connect(), and the blocking
 * driver calls stay where the state machine's own do. */
static esp_err_t d_fresh_reconnect(void)
{
    if (atomic_load(&s_sm_radio_gen) != atomic_load(&s_fresh_gen)) {
        return ESP_OK; /* the state machine has taken the radio since the drop */
    }
    wifi_config_t cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &cfg) == ESP_OK && s_last_ap.channel) {
        cfg.sta.bssid_set = true;
        memcpy(cfg.sta.bssid, s_last_ap.bssid, 6);
        cfg.sta.channel = s_last_ap.channel;
        cfg.sta.scan_method = WIFI_FAST_SCAN;
        esp_err_t cfg_err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
        if (cfg_err != ESP_OK) {
            /* the connect still runs, with a scan instead of the pinned AP */
            ESP_LOGW(TAG, "esp_wifi_set_config: %s", esp_err_to_name(cfg_err));
        } else if (atomic_load(&s_join_how) != JOIN_PINNED) {
            atomic_store(&s_join_how, JOIN_LAST_AP);
        }
    }
    esp_err_t err = esp_wifi_connect();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }
    return err;
}

/* ------------------------------------------- the address through a drop */

/* wifi_hold.c says why. Everything here runs on the default event loop: the
 * Wi-Fi events, IDF's default station handlers (which call the wrapper below)
 * and the expiry, which the timer only posts there. Nothing here depends on
 * whether IDF's handler for an event runs before ours or after it: the loop
 * promises no order between the two (a handler for any event, registered in
 * between, puts IDF's first). */
static espos_wifi_hold_t s_hold;
/* An esp_timer rather than a FreeRTOS one: starting and stopping it take
 * effect at once, with no command queue that can be full or lag behind. */
static esp_timer_handle_t s_hold_timer;
/* Set when we disconnect the station ourselves, taken by the wrapper at the
 * next disconnect, whatever its reason: an echo that never comes (a cancelled
 * attempt) must not leave it set for a later drop. Separate from
 * s_disconnect_requested, which on_wifi_event takes, maybe before IDF's
 * handler runs and maybe after. */
static atomic_bool s_leave_requested;
static const char s_hold_base[] = "ESPOS_WIFI_HOLD";
/* Whether a hold runs, readable outside the event loop. Published after
 * every change of s_hold. */
static atomic_bool s_holding;

static void hold_publish(void)
{
    atomic_store(&s_holding, s_hold.held);
}

static int64_t hold_now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

void __real_esp_netif_action_disconnected(void *esp_netif, esp_event_base_t base, int32_t event_id, void *data);

/* What IDF does at a disconnect: the address goes to 0.0.0.0, the TCP
 * connections bound to it end, and the lost-IP timer starts. */
static void take_down(void)
{
    __real_esp_netif_action_disconnected(s_sta_netif, WIFI_EVENT, WIFI_EVENT_STA_DISCONNECTED, NULL);
}

/* Taken down, and up again for the association that is already there, as
 * IDF's handler for it does. That handler may have run already, on the
 * netif now down; run twice, the second call finds the netif up and its DHCP
 * client started. */
static void restart_address(void)
{
    take_down();
    esp_netif_action_connected(s_sta_netif, WIFI_EVENT, WIFI_EVENT_STA_CONNECTED, NULL);
}

/* The expiry only hands over to the event loop, which owns the hold. Never
 * blocks the timer task: with the loop's queue full, it tries again in a
 * second (a one-shot timer is no longer running in its own callback, so the
 * start succeeds). A drop past the deadline ends the hold as well
 * (wifi_hold.c), should neither get through. */
static void hold_timer_cb(void *arg)
{
    (void)arg;
    if (esp_event_post(s_hold_base, 0, NULL, 0, 0) != ESP_OK &&
        esp_timer_start_once(s_hold_timer, 1000 * 1000) != ESP_OK) {
        ESP_LOGE(TAG, "address hold: expiry not re-armed");
    }
}

static void stop_hold_timer(void)
{
    if (s_hold_timer) {
        (void)esp_timer_stop(s_hold_timer); /* ESP_ERR_INVALID_STATE: not running */
    }
}

static bool arm_hold_timer(int64_t ms)
{
    if (!s_hold_timer) {
        return false;
    }
    stop_hold_timer();
    esp_err_t err = esp_timer_start_once(s_hold_timer, (uint64_t)ms * 1000);
    /* ESP_ERR_INVALID_STATE: the callback's own retry armed it in between,
     * from the timer task on the other core. That counts as armed: whenever
     * it fires, on_hold_timer re-arms for the time this hold has left. */
    return err == ESP_OK || err == ESP_ERR_INVALID_STATE;
}

static void on_hold_timer(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    /* The deadline decides, not which hold armed the timer: an expiry of an
     * earlier hold, still in flight when this one started, only re-arms. */
    int64_t left = espos_wifi_hold_on_timer(&s_hold, hold_now_ms());
    if (left == 0) {
        ESP_LOGW(TAG, "not reconnected within %d s, address released", CONFIG_ESPOS_WIFI_KEEP_IP_S);
        take_down();
    } else if (left > 0 && !arm_hold_timer(left)) {
        ESP_LOGE(TAG, "address hold: expiry not re-armed");
    }
    hold_publish();
}

/* True: keep the address through this disconnect. `e` is the event IDF's
 * handler passes on. */
static bool hold_on_drop(const wifi_event_sta_disconnected_t *e)
{
    /* Our own disconnect, or the fresh drop: it leaves on request (reason
     * ASSOC_LEAVE) after we asked. The marker is taken whatever the reason.
     * A drop with no event to tell is treated as one of ours. */
    bool asked = atomic_exchange(&s_leave_requested, false);
    bool unrequested = e && !(e->reason == WIFI_REASON_ASSOC_LEAVE && asked);
    char ssid[33] = { 0 };
    if (e) {
        memcpy(ssid, e->ssid, e->ssid_len < 32 ? e->ssid_len : 32);
    }
    esp_netif_ip_info_t ip = { 0 };
    bool has_ip = esp_netif_get_ip_info(s_sta_netif, &ip) == ESP_OK && ip.ip.addr != 0;
    switch (espos_wifi_hold_on_drop(&s_hold, unrequested, has_ip, ssid, CONFIG_ESPOS_WIFI_KEEP_IP_S,
                                    hold_now_ms())) {
    case ESPOS_WIFI_HOLD_STARTED:
        if (!arm_hold_timer((int64_t)CONFIG_ESPOS_WIFI_KEEP_IP_S * 1000)) {
            /* nothing would release it at the deadline: do not start it */
            (void)espos_wifi_hold_on_stop(&s_hold);
            return false;
        }
        ESP_LOGI(TAG, "keeping " IPSTR " for up to %d s, so connections survive a reconnect", IP2STR(&ip.ip),
                 CONFIG_ESPOS_WIFI_KEEP_IP_S);
        return true;
    case ESPOS_WIFI_HOLD_CONTINUED:
        return true;
    case ESPOS_WIFI_HOLD_ENDED:
        stop_hold_timer();
        ESP_LOGI(TAG, "disconnected on request, the address kept from the drop is released");
        return false;
    case ESPOS_WIFI_HOLD_EXPIRED:
        stop_hold_timer();
        ESP_LOGW(TAG, "not reconnected within %d s, address released", CONFIG_ESPOS_WIFI_KEEP_IP_S);
        return false;
    default:
        return false;
    }
}

/* IDF's default station handler calls esp_netif_action_disconnected() on every
 * disconnect; the linker routes that call here (CMakeLists.txt). Every other
 * caller, the Ethernet glue for one, goes through unchanged. */
void __wrap_esp_netif_action_disconnected(void *esp_netif, esp_event_base_t base, int32_t event_id, void *data)
{
    if (esp_netif && esp_netif == s_sta_netif) {
        bool keep = hold_on_drop(data);
        hold_publish();
        if (keep) {
            return;
        }
    }
    __real_esp_netif_action_disconnected(esp_netif, base, event_id, data);
}

/* Run by lwIP's task. A link that goes and comes back is lwIP's own cue for
 * its DHCP client to ask the server to confirm the lease it holds
 * (INIT-REBOOT), and the address stays while it asks. A server that refuses
 * it makes the client take the address down and lease a new one, which IDF
 * then reports like any other. Down and up in one call, so no send sees the
 * link down in between. */
static esp_err_t recheck_lease(void *ctx)
{
    struct netif *n = ctx;
    netif_set_link_down(n);
    netif_set_link_up(n);
    return ESP_OK;
}

/* Back on the network the address was held for. IDF's own handler for this
 * association finds the netif up and, with DHCP, reports nothing: the lease
 * is unchanged. */
static void hold_resume(void)
{
    esp_netif_dhcp_status_t st = ESP_NETIF_DHCP_INIT;
    esp_netif_ip_info_t ip = { 0 };
    if (esp_netif_dhcpc_get_status(s_sta_netif, &st) != ESP_OK || st != ESP_NETIF_DHCP_STARTED ||
        esp_netif_get_ip_info(s_sta_netif, &ip) != ESP_OK || ip.ip.addr == 0) {
        /* A fixed address is reported by IDF on association; a lease that
         * ended during the drop, when DHCP has the next one. */
        return;
    }
    /* What IDF posts for a lease, so everything waiting for an address (the
     * state machine, mDNS) carries on as it would after a new one. Posted
     * before the lease check starts: a new address the check ends in is
     * reported after this one, never before it. */
    ip_event_got_ip_t evt = { .esp_netif = s_sta_netif, .ip_info = ip, .ip_changed = false };
    if (esp_event_post(IP_EVENT, IP_EVENT_STA_GOT_IP, &evt, sizeof(evt), 0) != ESP_OK) {
        /* Nothing would report the address: start over, and DHCP will. */
        ESP_LOGW(TAG, "event queue full, address released");
        restart_address();
        return;
    }
    ESP_LOGI(TAG, "kept " IPSTR " through the drop", IP2STR(&ip.ip));
    struct netif *n = esp_netif_get_netif_impl(s_sta_netif);
    if (n) {
        (void)esp_netif_tcpip_exec(recheck_lease, n);
    }
}

static void hold_on_association(const char *ssid)
{
    switch (espos_wifi_hold_on_connected(&s_hold, ssid)) {
    case ESPOS_WIFI_HOLD_RESUME:
        stop_hold_timer();
        hold_resume();
        break;
    case ESPOS_WIFI_HOLD_RELEASE:
        stop_hold_timer();
        ESP_LOGI(TAG, "joined another network, the address kept from the drop is released");
        restart_address();
        break;
    default:
        break;
    }
    hold_publish();
}

/* ------------------------------------------------ the band it joined */

static const char *band_name(uint8_t channel)
{
    return espos_wifi_band_is_5g(channel) ? "5 GHz" : "2.4 GHz";
}

static const char *join_how(void)
{
    switch (atomic_load(&s_join_how)) {
    case JOIN_PINNED:
        return ", pinned by BSSID";
    case JOIN_LAST_AP:
        return ", the last known access point";
    default:
#if CONFIG_SOC_WIFI_SUPPORT_5G
        /* The driver's scan reports nothing of what it found, so say the rule. */
        return BAND_PREF ? ", the best after a scan of all channels (5 GHz wins unless more than " BAND_PREF_STR " dB weaker)"
                         : ", the strongest after a scan of all channels";
#else
        return ", the strongest after a scan of all channels";
#endif
    }
}

#if BAND_RETURN
/* The 5 GHz AP the next band scan looks for. Written on the event loop
 * before the scan is queued, read by the drainer after it. */
static espos_wifi_last_ap_t s_band_probe;
/* Its scope and, unless that is the remembered channel, its channels. */
static espos_wifi_band_scope_t s_band_scope;
static uint32_t s_band_bitmap;
/* s_assoc_gen when the check chose them: a scan that starts only after
 * another association is judged as that association's, and dropped. */
static uint32_t s_band_gen;
/* What the scan in flight looks for: copied by the drainer as the scan
 * starts, read on the event loop at its end. A later check may rewrite the
 * ones above meanwhile (its scan then does not start, band_running()). */
static espos_wifi_last_ap_t s_band_run_probe;
static espos_wifi_band_scope_t s_band_run_scope;
/* The check's fields above are written on the event loop and copied by the
 * drainer, so both hold this while they do. */
static portMUX_TYPE s_band_mux = portMUX_INITIALIZER_UNLOCKED;
/* A scan of all of 5 GHz started; the event loop counts it (band_count_all). */
static atomic_bool s_band_all_started;

/* Event loop: a scan of all of 5 GHz that started clears the misses, also
 * when its result never comes. */
static void band_count_all(void)
{
    if (atomic_exchange(&s_band_all_started, false)) {
        espos_wifi_band_on_scan_start(&s_band, ESPOS_WIFI_BAND_SCAN_ALL);
    }
}

static void band_stop(void)
{
    if (s_band_timer) {
        (void)esp_timer_stop(s_band_timer); /* ESP_ERR_INVALID_STATE: not running */
    }
}

static void band_start(uint32_t s)
{
    if (!s_band_timer || s == 0) {
        return;
    }
    band_stop();
    if (esp_timer_start_once(s_band_timer, (uint64_t)s * 1000 * 1000) != ESP_OK) {
        ESP_LOGW(TAG, "5 GHz check not armed");
    }
}

/* Has this network been joined on 5 GHz since power-on? */
static bool band_have_last(void)
{
    return espos_wifi_last_ap_usable(&s_last_5g, s_ssid, 1, false, BAND_PREF);
}

/* Can the AP say where its 5 GHz neighbors are? */
static bool band_ask_ap(void)
{
#if BAND_NEIGHBORS
    return esp_rrm_is_rrm_supported_connection();
#else
    return false;
#endif
}

/* Is there a 5 GHz AP of this network to look for, or to ask for? Misses
 * earned on this network count too: they stand for a 5 GHz AP once seen or
 * named, and the scan of all of 5 GHz they call for needs neither. */
static bool band_probe_ready(void)
{
    return !atomic_load(&s_assoc_pinned) &&
           (band_have_last() || band_ask_ap() || s_band.misses >= ESPOS_WIFI_BAND_MISSES_BEFORE_ALL);
}

/* After a lease on the current association: the first check soon, if the
 * station is on 2.4 GHz and 5 GHz is worth looking for. */
static void band_arm(void)
{
    uint8_t ch = (uint8_t)atomic_load(&s_assoc_channel);
    uint32_t next = espos_wifi_band_next_check_s(&s_band, ch, BAND_PREF, true);
    if (next == 0) {
        return;
    }
    if (atomic_load(&s_assoc_pinned) || !s_band_timer) {
        return; /* the operator chose this AP, or there is no check to arm */
    }
    if (!band_probe_ready()) {
        ESP_LOGI(TAG, "on 2.4 GHz, no 5 GHz access point of \"%s\" seen since power-on, and the access point gives "
                      "no neighbor report: staying until the next scan of all channels",
                 s_ssid);
        return;
    }
    if (band_ask_ap()) {
        ESP_LOGI(TAG, "on 2.4 GHz: asking the access point for its 5 GHz neighbors in %" PRIu32 " s", next);
    } else {
        ESP_LOGI(TAG, "on 2.4 GHz: looking for " MACSTR " on 5 GHz channel %u in %" PRIu32 " s",
                 MAC2STR(s_last_5g.bssid), (unsigned)s_last_5g.channel, next);
    }
    band_start(next);
}

/* esp_timer task: hand over to the event loop, which owns the band state. */
static void band_timer_cb(void *arg)
{
    (void)arg;
    if (esp_event_post(s_band_base, 0, NULL, 0, 0) != ESP_OK &&
        esp_timer_start_once(s_band_timer, 1000 * 1000) != ESP_OK) {
        ESP_LOGW(TAG, "5 GHz check not re-armed");
    }
}

/* Where the scan of this check looks: the neighbor report's 5 GHz channels
 * (`neighbors`, a scan bitmap), the remembered channel, or all of 5 GHz.
 * Event loop. */
static void band_check(uint32_t neighbors)
{
    band_count_all();
    bool have_last = band_have_last();
    espos_wifi_band_scope_t scope = espos_wifi_band_scope(&s_band, have_last, neighbors);
    wifi_config_t sta_cfg;
    if (esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK && sta_cfg.sta.password[0] == 0) {
        scope = espos_wifi_band_scope_open(scope, have_last);
    }
    uint32_t bitmap = 0;
    switch (scope) {
    case ESPOS_WIFI_BAND_SCAN_NEIGHBORS: {
        uint32_t bits = neighbors & ESPOS_WIFI_BAND_5G_ALL;
        if (have_last) {
            bits |= espos_wifi_band_5g_bit(s_last_5g.channel); /* one more channel, 100 ms */
        }
        bitmap = bits;
        char list[28 * 4 + 1] = ""; /* "36 40 ... 177" */
        size_t used = 0;
        for (uint32_t rest = bits; rest && used + 5 <= sizeof(list);) {
            uint8_t c = espos_wifi_band_5g_first(rest);
            used += (size_t)snprintf(list + used, sizeof(list) - used, used ? " %u" : "%u", (unsigned)c);
            rest &= ~espos_wifi_band_5g_bit(c);
        }
        ESP_LOGI(TAG, "5 GHz check: the neighbor report names 5 GHz channel(s) %s; scanning %s", list,
                 have_last ? "those and the last one" : "those");
        break;
    }
    case ESPOS_WIFI_BAND_SCAN_LAST:
        break;
    case ESPOS_WIFI_BAND_SCAN_ALL:
        bitmap = ESPOS_WIFI_BAND_5G_ALL;
        ESP_LOGI(TAG, "5 GHz check: no access point of \"%s\" to move to in %u checks; scanning all of 5 GHz once",
                 s_ssid, (unsigned)s_band.misses);
        break;
    default:
        ESP_LOGI(TAG, "5 GHz check: the access point names no 5 GHz neighbor, and no 5 GHz access point of \"%s\" "
                      "seen since power-on; staying",
                 s_ssid);
        return;
    }
    espos_wifi_last_ap_t probe = { 0 };
    strncpy(probe.ssid, s_ssid, sizeof(probe.ssid) - 1);
    probe.channel = scope == ESPOS_WIFI_BAND_SCAN_LAST ? s_last_5g.channel : 0;
    taskENTER_CRITICAL(&s_band_mux);
    s_band_probe = probe;
    s_band_scope = scope;
    s_band_bitmap = bitmap;
    s_band_gen = atomic_load(&s_assoc_gen);
    taskEXIT_CRITICAL(&s_band_mux);
    espos_wifi_request_band(false);
}

static void on_band_timer(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)id;
    (void)data;
    uint8_t ch = (uint8_t)atomic_load(&s_assoc_channel);
    uint32_t next = espos_wifi_band_next_check_s(&s_band, ch, BAND_PREF, false);
    if (next == 0 || !band_probe_ready()) {
        return; /* left 2.4 GHz meanwhile, or nothing to look for */
    }
    /* The next check is armed now: one that cannot run this time (a scan of
     * the web UI's, a reconnect) is not lost. */
    band_start(next);
#if BAND_NEIGHBORS
    /* The answer comes as WIFI_EVENT_STA_NEIGHBOR_REP, an empty one when the
     * AP stays silent past the supplicant's timeout. A request still pending
     * makes this one fail, and the check goes ahead without. */
    if (band_ask_ap()) {
        int rc = esp_rrm_send_neighbor_report_request();
        if (rc == 0) {
            s_nbr_wait = true;
            s_nbr_gen = atomic_load(&s_assoc_gen);
            return;
        }
        ESP_LOGW(TAG, "5 GHz check: neighbor report request failed (%d)", rc);
    }
    s_nbr_wait = false;
#endif
    band_check(0);
}

#if BAND_NEIGHBORS
static void band_neighbor_report(const wifi_event_neighbor_report_t *r)
{
    if (!s_nbr_wait) {
        return; /* not asked for by a check, or already answered */
    }
    s_nbr_wait = false;
    if (s_nbr_gen != atomic_load(&s_assoc_gen) || atomic_load(&s_assoc_pinned)) {
        return; /* the association it was asked on has ended */
    }
    uint8_t ch = (uint8_t)atomic_load(&s_assoc_channel);
    if (espos_wifi_band_is_5g(ch) || ch == 0) {
        return;
    }
    uint32_t bits = r ? espos_wifi_band_neighbors_5g(r->n_report, r->report_len) : 0;
    if (!bits) {
        ESP_LOGI(TAG, "5 GHz check: %s", r ? "the neighbor report names no 5 GHz access point" : "no neighbor report from the access point");
    }
    band_check(bits);
}
#endif

/* Event loop: the result of the scan d_band_scan started. */
/* gen: s_assoc_gen when the scan started. newer: a later band scan is out,
 * whose result is the one to act on. */
static void band_scan_done(bool ok, uint32_t gen, bool newer)
{
    const char *ssid = s_band_run_probe.ssid;
    uint8_t ch = s_band_run_probe.channel;
    espos_wifi_band_scope_t scope = s_band_run_scope;
    band_count_all();
    wifi_ap_record_t best = { 0 };
    bool found = false;
    /* The floor p_connect() sets: with a password, no open or WEP AP. One
     * that p_connect() would refuse is no reason to leave a working link. */
    wifi_config_t sta_cfg;
    bool need_wpa = esp_wifi_get_config(WIFI_IF_STA, &sta_cfg) == ESP_OK && sta_cfg.sta.password[0] != 0;
    uint16_t n = 0;
    if (ok) {
        (void)esp_wifi_scan_get_ap_num(&n);
    }
    if (n > 16) {
        n = 16; /* the SSID filter leaves this network's APs, a few per channel */
    }
    wifi_ap_record_t *recs = n ? calloc(n, sizeof(*recs)) : NULL;
    if (recs) {
        uint16_t got = n;
        if (esp_wifi_scan_get_ap_records(&got, recs) != ESP_OK) { /* success frees the driver list */
            esp_wifi_clear_ap_list();                               /* a failure leaves it */
            got = 0;
        }
        for (uint16_t i = 0; i < got; i++) {
            bool secure = recs[i].authmode != WIFI_AUTH_OPEN && recs[i].authmode != WIFI_AUTH_WEP &&
                          recs[i].authmode != WIFI_AUTH_OWE;
            if (strncmp((const char *)recs[i].ssid, ssid, sizeof(recs[i].ssid)) == 0 && (secure || !need_wpa) &&
                espos_wifi_band_is_5g(recs[i].primary) && (!found || recs[i].rssi > best.rssi)) {
                best = recs[i];
                found = true;
            }
        }
        free(recs);
    } else {
        esp_wifi_clear_ap_list();
    }
    if (newer) {
        return; /* the probe and the busy mark are that scan's now */
    }
    espos_wifi_band_scan_end();
    if (!ok) {
        ESP_LOGW(TAG, "5 GHz check: scan failed");
        return;
    }
    if (atomic_load(&s_assoc_gen) != gen || atomic_load(&s_assoc_pinned)) {
        return; /* scanned for an association that has ended since */
    }
    wifi_ap_record_t cur;
    if (esp_wifi_sta_get_ap_info(&cur) != ESP_OK || espos_wifi_band_is_5g(cur.primary)) {
        return; /* the link went, or moved, while it scanned */
    }
    espos_wifi_band_on_scan(&s_band, scope, found && espos_wifi_band_should_move(best.rssi, cur.rssi, BAND_PREF));
    if (found) {
        /* Where 5 GHz is now, for the next check, whether or not this one
         * moves: an AP that changed channel is looked for on the new one. */
        espos_wifi_last_ap_store(&s_last_5g, ssid, best.bssid, best.primary, BAND_PREF);
    }
    if (!found) {
        if (scope == ESPOS_WIFI_BAND_SCAN_LAST) {
            ESP_LOGI(TAG, "5 GHz check: \"%s\" not heard on channel %u; staying on channel %u at %d dBm", ssid,
                     (unsigned)ch, (unsigned)cur.primary, cur.rssi);
        } else {
            ESP_LOGI(TAG, "5 GHz check: \"%s\" not heard on %s; staying on channel %u at %d dBm", ssid,
                     scope == ESPOS_WIFI_BAND_SCAN_ALL ? "any 5 GHz channel" : "the neighbor report's channels",
                     (unsigned)cur.primary, cur.rssi);
        }
        return;
    }
    if (!espos_wifi_band_should_move(best.rssi, cur.rssi, BAND_PREF)) {
        ESP_LOGI(TAG, "5 GHz check: " MACSTR " on channel %u at %d dBm, more than %d dB below channel %u at %d dBm; "
                      "staying",
                 MAC2STR(best.bssid), (unsigned)best.primary, best.rssi, BAND_PREF,
                 (unsigned)cur.primary, cur.rssi);
        return;
    }
    ESP_LOGI(TAG, "5 GHz check: " MACSTR " on channel %u is back at %d dBm (channel %u: %d dBm); moving to it",
             MAC2STR(best.bssid), (unsigned)best.primary, best.rssi, (unsigned)cur.primary, cur.rssi);
    espos_wifi_last_ap_store(&s_band_target, ssid, best.bssid, best.primary, BAND_PREF);
    atomic_store(&s_band_scan_gen, gen);
    espos_wifi_request_band(true);
}

/* Drainer: the channels band_check chose, briefly. The radio is 802.15.4's
 * while it is not Wi-Fi's, so the scan stays on the channels that matter:
 * one, the few a neighbor report names, or all of 5 GHz (about 3 s) only
 * after the remembered channel stayed empty. */
static esp_err_t d_band_scan(void)
{
    taskENTER_CRITICAL(&s_band_mux);
    s_band_run_probe = s_band_probe;
    s_band_run_scope = s_band_scope;
    uint32_t bitmap = s_band_bitmap;
    uint32_t gen = s_band_gen;
    taskEXIT_CRITICAL(&s_band_mux);
    /* Connected is not enough: the check was chosen for one association, and
     * a later one owes it no radio time, least of all for all of 5 GHz. */
    if (gen != atomic_load(&s_assoc_gen)) {
        return ESP_ERR_INVALID_STATE;
    }
    wifi_scan_config_t sc = { 0 };
    sc.ssid = (uint8_t *)s_band_run_probe.ssid;
    sc.channel = s_band_run_probe.channel;
    if (sc.channel == 0) {
        /* channel 0 scans by bitmap; bit 0 of the 2.4 GHz map skips that band */
        sc.channel_bitmap.ghz_2_channels = 1;
        sc.channel_bitmap.ghz_5_channels = bitmap;
    }
    sc.scan_type = WIFI_SCAN_TYPE_ACTIVE;
    sc.scan_time.active.min = 0;
    sc.scan_time.active.max = 100;
    /* DFS channels (52-144) are scanned passively whatever scan_type says;
     * the driver's 360 ms would be long for 802.15.4, and one beacon
     * interval (102 ms) with a margin is enough to hear the AP. */
    sc.scan_time.passive = 120;
    scanq_push(ESPOS_WIFI_SCAN_BAND, gen, ESPOS_WIFI_SCANQ_BAND_LOST_MS);
    esp_err_t err = esp_wifi_scan_start(&sc, false);
    if (err != ESP_OK) {
        scanq_unpush();
        ESP_LOGW(TAG, "5 GHz check: esp_wifi_scan_start: %s", esp_err_to_name(err));
    } else if (s_band_run_scope == ESPOS_WIFI_BAND_SCAN_ALL) {
        atomic_store(&s_band_all_started, true);
    }
    return err;
}

/* Drainer: leave the 2.4 GHz AP so the state machine joins the 5 GHz one.
 * The drop is not one of ours to the address hold, so the address and the
 * TCP connections on it are kept through the switch, and the state machine
 * reconnects at once, through the remembered AP, which is now the 5 GHz one.
 * It gets that one attempt, never given back: should the AP refuse the
 * station, a scan of all channels decides as at any other drop, well within
 * the hold, instead of retrying the refusing AP until the hold runs out. */
static esp_err_t d_band_move(void)
{
    if (atomic_load(&s_assoc_gen) != atomic_load(&s_band_scan_gen)) {
        return ESP_OK; /* the association the check was for has ended */
    }
    espos_wifi_last_ap_store(&s_last_ap, s_band_target.ssid, s_band_target.bssid, s_band_target.channel,
                             BAND_PREF);
    atomic_store(&s_fast_attempts_left, 1);
    atomic_store(&s_band_moved, true);
    if (!s_hold_timer) {
        ESP_LOGI(TAG, "5 GHz move: no address hold (CONFIG_ESPOS_WIFI_KEEP_IP_S is 0), so connections end");
    }
    /* ACT_BAND_MOVE runs only while no disconnect of the state machine's is
     * queued, so a marker still set is from one whose echo never came, and
     * would swallow this drop's echo: the state machine would never hear of
     * the drop and never reconnect. */
    atomic_store(&s_disconnect_requested, false);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        atomic_store(&s_band_moved, false);
        ESP_LOGW(TAG, "5 GHz move: esp_wifi_disconnect: %s", esp_err_to_name(err));
    }
    return err;
}
#endif

static void on_wifi_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    switch (id) {
    case WIFI_EVENT_STA_CONNECTED: {
        const wifi_event_sta_connected_t *e = data;
        espos_wifi_link_t link = { 0 };
        size_t n = e->ssid_len < 32 ? e->ssid_len : 32;
        memcpy(link.ssid, e->ssid, n);
        memcpy(link.bssid, e->bssid, 6);
        link.channel = e->channel;
        memcpy(s_ssid, link.ssid, sizeof(s_ssid));

        /* Remember where we got in. Recorded on ASSOCIATION rather than on
         * GOT_IP deliberately: the scan this saves happens before auth, so an
         * association that succeeds and then fails DHCP still tells us which
         * channel this AP is on. */
        /* Store the AP here, because association is where the channel comes
         * from and an association that then fails DHCP still tells us which
         * channel this AP is on. The BUDGET is refilled in the GOT_IP handler
         * instead: refilling it here would mean an AP that associates but never
         * leases an address -- a broken DHCP server, a VLAN with no pool --
         * tops the budget up on every attempt, so the device retries the fast
         * path forever and never falls back to the full scan that might find a
         * usable AP. Associating is not the same as working. */
        espos_wifi_last_ap_store(&s_last_ap, link.ssid, e->bssid, e->channel, BAND_PREF);
#if BAND_RETURN
        if (espos_wifi_band_is_5g(e->channel)) {
            espos_wifi_last_ap_store(&s_last_5g, link.ssid, e->bssid, e->channel, BAND_PREF);
        }
        band_stop();
#if BAND_NEIGHBORS
        s_nbr_wait = false;
#endif
        atomic_store(&s_assoc_channel, e->channel);
        atomic_fetch_add(&s_assoc_gen, 1);
        atomic_store(&s_assoc_pinned, atomic_load(&s_attempt_pinned));
        if (atomic_exchange(&s_band_moved, false)) {
            espos_wifi_band_on_move(&s_band);
        }
        taskENTER_CRITICAL(&s_band_net_mux);
        bool same_net = strcmp(s_band_net.ssid, s_attempt_net.ssid) == 0 &&
                        strcmp(s_band_net.psk, s_attempt_net.psk) == 0;
        if (!same_net) {
            memcpy(s_band_net.ssid, s_attempt_net.ssid, sizeof(s_band_net.ssid));
            memcpy(s_band_net.psk, s_attempt_net.psk, sizeof(s_band_net.psk));
        }
        taskEXIT_CRITICAL(&s_band_net_mux);
        if (!same_net) {
            espos_wifi_band_on_new_network(&s_band);
        }
        espos_wifi_band_on_join(&s_band, e->channel);
#endif
        /* The attempt got in: nothing to give back, whatever ends it later. */
        atomic_store(&s_attempt_fast, false);
        /* The state machine is not told about this association (wifi_fresh.c). */
        if (espos_wifi_fresh_pending(&s_fresh)) {
            /* The replacement (or, if the echo was lost, the next) association:
             * this one is reported, and its address must not be swallowed as
             * the dropped one's. */
            (void)espos_wifi_fresh_on_connected(&s_fresh, false);
        } else if (espos_wifi_fresh_armed(&s_fresh)) {
            atomic_store(&s_fresh_gen, atomic_load(&s_sm_radio_gen));
            if (espos_wifi_fresh_on_connected(&s_fresh, atomic_load(&s_fresh_enabled))) {
                ESP_LOGI(TAG, "dropping the first association so the access point starts a fresh one");
                atomic_store(&s_leave_requested, true);
                if (esp_wifi_disconnect() == ESP_OK) {
                    break;
                }
                atomic_store(&s_leave_requested, false);
                espos_wifi_fresh_cancel(&s_fresh);
            }
        }
        wifi_ap_record_t ap;
        bool have_rssi = esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
        if (have_rssi) {
            link.rssi = ap.rssi; /* we are on the event task, not under the SM lock */
        }
        /* The signal at association, so a unit with a weak antenna can be told
         * apart from a working one in the same spot by its log alone. Left out
         * when the lookup failed (the link already gone, say): 0 would read as
         * a very strong signal. */
        if (have_rssi) {
            ESP_LOGI(TAG, "associated with " MACSTR " on channel %u (%s), RSSI %d dBm%s", MAC2STR(e->bssid),
                     (unsigned)e->channel, band_name(e->channel), link.rssi, join_how());
        } else {
            ESP_LOGI(TAG, "associated with " MACSTR " on channel %u (%s)%s", MAC2STR(e->bssid),
                     (unsigned)e->channel, band_name(e->channel), join_how());
        }
        /* After the fresh drop above: the association it drops is not the one
         * the address comes back on, and its echo continues a running hold. */
        hold_on_association(link.ssid);
        espos_wifi_dispatch(ESPOS_WIFI_EV_STA_CONNECTED, &link);
        break;
    }
    case WIFI_EVENT_STA_STOP:
#if BAND_RETURN
        band_stop();
        atomic_fetch_add(&s_assoc_gen, 1);
#endif
        /* IDF's handler stops the station's netif, which releases a held
         * lease and clears the address itself: only the hold ends here. */
        if (espos_wifi_hold_on_stop(&s_hold)) {
            stop_hold_timer();
        }
        hold_publish();
        break;
    case WIFI_EVENT_STA_DISCONNECTED: {
        const wifi_event_sta_disconnected_t *e = data;
        int reason = e->reason;
#if BAND_RETURN
        band_stop();
        atomic_store(&s_assoc_channel, 0);
        atomic_fetch_add(&s_assoc_gen, 1);
#endif
        if (espos_wifi_fresh_on_disconnected(&s_fresh, reason == WIFI_REASON_ASSOC_LEAVE)) {
            /* Checked before s_disconnect_requested, which a disconnect of the
             * state machine's that never echoed can leave set: the drop's echo
             * would be swallowed as that one's and nothing would reconnect. */
            atomic_store(&s_disconnect_requested, false);
            espos_wifi_request_fresh_reconnect();
            break;
        }
        if (reason == WIFI_REASON_ASSOC_LEAVE && atomic_exchange(&s_disconnect_requested, false)) {
            /* the echo of our own esp_wifi_disconnect(); the SM already moved on */
            ESP_LOGD(TAG, "swallowing our own disconnect echo");
            break;
        }
        /* The driver names the AP it last tried and the RSSI it saw for it. Both
         * are zero when no AP was tried at all (NO_AP_FOUND), so they are left
         * out then. With an all-channel scan the driver may have tried several
         * APs of the same SSID; only the last one is reported here. */
        static const uint8_t no_bssid[6] = { 0 };
        if (memcmp(e->bssid, no_bssid, sizeof(no_bssid)) != 0 && e->rssi != 0) {
            ESP_LOGW(TAG, "disconnected: %d (%s), AP " MACSTR " RSSI %d dBm", reason,
                     espos_wifi_reason_str(reason), MAC2STR(e->bssid), e->rssi);
        } else {
            ESP_LOGW(TAG, "disconnected: %d (%s)", reason, espos_wifi_reason_str(reason));
        }
        /* s_holding is current from the event after the drop on: IDF's
         * handler for the drop's own event may run after this one, but that
         * event is the drop, not a failed attempt, and the state machine
         * retries it at once whatever it is told. The refund comes before the
         * state machine hears of the failure, so its next attempt sees it. */
        bool held = atomic_load(&s_holding);
#if BAND_RETURN
        /* the move's one attempt is not given back (d_band_move) */
        bool refundable = !atomic_load(&s_band_moved);
#else
        bool refundable = true;
#endif
        if (espos_wifi_last_ap_refund(reason, atomic_exchange(&s_attempt_fast, false), held) && refundable &&
            atomic_load(&s_fast_attempts_left) < FAST_RECONNECT_ATTEMPTS) {
            atomic_fetch_add(&s_fast_attempts_left, 1);
        }
        espos_wifi_dispatch(held ? ESPOS_WIFI_EV_STA_DISCONNECTED_HELD : ESPOS_WIFI_EV_STA_DISCONNECTED, &reason);
        break;
    }
    case WIFI_EVENT_SCAN_DONE: {
        const wifi_event_sta_scan_done_t *e = data;
        uint32_t tag = 0;
        bool newer = false, late = false;
        espos_wifi_scan_owner_t owner = scanq_pop(&tag, &newer, &late);
        if (late && (owner != ESPOS_WIFI_SCAN_WEB || (e && e->status != 0))) {
            /* The band check has moved on by now, and a failure must not
             * replace the list the web UI already got: only a survey helps. */
            esp_wifi_clear_ap_list();
            break;
        }
#if BAND_RETURN
        if (owner == ESPOS_WIFI_SCAN_BAND) {
            band_scan_done(e && e->status == 0, tag, newer);
            break;
        }
#endif
        if (owner != ESPOS_WIFI_SCAN_WEB) {
            esp_wifi_clear_ap_list(); /* a scan nobody here started, or one written off as lost */
            break;
        }
        if (e && e->status != 0) {
            ESP_LOGW(TAG, "scan failed (status %" PRIu32 ")", (uint32_t)e->status);
            esp_wifi_clear_ap_list();
            espos_wifi_scan_failed(tag);
            break;
        }
        uint16_t n = 0;
        esp_wifi_scan_get_ap_num(&n);
        if (late && n == 0) {
            /* The event before this one may have read and freed the list
             * already: an empty one here cannot tell that from an empty
             * survey, so the web UI keeps the one it has. */
            esp_wifi_clear_ap_list();
            break;
        }
        if (n > 20) {
            n = 20;
        }
        /* heap, not stack: this runs on the (small) system event task */
        wifi_ap_record_t *recs = calloc(n ? n : 1, sizeof(wifi_ap_record_t));
        espos_wifi_scan_entry_t *out = calloc(n ? n : 1, sizeof(espos_wifi_scan_entry_t));
        size_t count = 0;
        bool read_failed = false;
        if (recs && out && n) {
            uint16_t got = n;
            esp_err_t rec_err = esp_wifi_scan_get_ap_records(&got, recs); /* frees the driver list */
            if (rec_err != ESP_OK) {
                esp_wifi_clear_ap_list(); /* which a failed read leaves */
                got = 0;
                read_failed = true;
            }
            for (uint16_t i = 0; i < got && count < n; i++) {
                espos_wifi_scan_entry_t *o = &out[count++];
                strncpy(o->ssid, (const char *)recs[i].ssid, 32);
                memcpy(o->bssid, recs[i].bssid, 6);
                o->rssi = recs[i].rssi;
                o->channel = recs[i].primary;
                o->authmode = (uint8_t)recs[i].authmode;
            }
        } else {
            esp_wifi_clear_ap_list();
            read_failed = n != 0; /* out of memory for what the scan found */
        }
        if (read_failed) {
            if (!late) {
                espos_wifi_scan_failed(tag); /* not an empty result: the last one stays */
            }
        } else {
            espos_wifi_scan_done(tag, out, count);
        }
        free(out);
        free(recs);
        break;
    }
#if BAND_NEIGHBORS
    case WIFI_EVENT_STA_NEIGHBOR_REP:
        band_neighbor_report(data);
        break;
#endif
    case WIFI_EVENT_AP_STACONNECTED: {
        int n = atomic_fetch_add(&s_portal_clients, 1) + 1;
        espos_wifi_dispatch(ESPOS_WIFI_EV_PORTAL_CLIENT, &n);
        break;
    }
    case WIFI_EVENT_AP_STADISCONNECTED: {
        int n = atomic_load(&s_portal_clients);
        while (n > 0 && !atomic_compare_exchange_weak(&s_portal_clients, &n, n - 1)) {
        }
        n = n > 0 ? n - 1 : 0;
        espos_wifi_dispatch(ESPOS_WIFI_EV_PORTAL_CLIENT, &n);
        break;
    }
    default:
        break;
    }
}

static void on_ip_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    if (id == IP_EVENT_STA_GOT_IP) {
        if (espos_wifi_fresh_pending(&s_fresh)) {
            /* A static address is "leased" on association, the dropped one
             * included: neither a connection nor a reason to refill the budget. */
            return;
        }
        /* A usable connection, not merely an association: this is what earns
         * the fast-reconnect budget back. See the STA_CONNECTED handler for why
         * it is not refilled there. */
        atomic_store(&s_fast_attempts_left, FAST_RECONNECT_ATTEMPTS);
        const ip_event_got_ip_t *e = data;
        espos_wifi_ip_t ip;
        snprintf(ip.ip, sizeof(ip.ip), IPSTR, IP2STR(&e->ip_info.ip));
        snprintf(ip.netmask, sizeof(ip.netmask), IPSTR, IP2STR(&e->ip_info.netmask));
        snprintf(ip.gateway, sizeof(ip.gateway), IPSTR, IP2STR(&e->ip_info.gw));
        const char *hostname = NULL;
        if (!s_sta_netif || esp_netif_get_hostname(s_sta_netif, &hostname) != ESP_OK || !hostname) {
            hostname = "espos";
        }
        ESP_LOGI(TAG, "connected to \"%s\" as %s — web UI: http://%s.local", s_ssid, ip.ip, hostname);
#if BAND_RETURN
        band_arm();
#endif
        /* The machine takes the link up under its lock here; the report to
         * espos_net follows on the espos_wifi task, and espos_net posts
         * NETWORK_UP only after recording it, so a NETWORK_UP handler sees
         * both espos_wifi_get_status() and espos_net_get_status() up. */
        espos_wifi_dispatch(ESPOS_WIFI_EV_GOT_IP, &ip);
    } else if (id == IP_EVENT_STA_LOST_IP) {
        ESP_LOGW(TAG, "lost ip");
        espos_wifi_dispatch(ESPOS_WIFI_EV_LOST_IP, NULL);
    } else if (id == IP_EVENT_ASSIGNED_IP_TO_CLIENT) {
        /* The portal's DHCP server handing out a lease. Without this the log
         * shows a client associating and then nothing, which reads as "the
         * DHCP server is down" whatever the cause actually was -- the two
         * states that need opposite fixes (the radio associated but the lease
         * never happened, versus both worked and the browser never opened the
         * page) are indistinguishable. */
        const ip_event_assigned_ip_to_client_t *e = data;
        ESP_LOGI(TAG, "portal: lease " IPSTR " to %02x:%02x:%02x:%02x:%02x:%02x", IP2STR(&e->ip),
                 e->mac[0], e->mac[1], e->mac[2], e->mac[3], e->mac[4], e->mac[5]);
    }
}

/* ---------------------------------------------------------- SM port */

static bool parse_ip4(const char *str, esp_ip4_addr_t *out)
{
    return str && str[0] && esp_netif_str_to_ip4(str, out) == ESP_OK;
}

/* wifi.ip_mode and friends, applied to the station netif before every
 * connect so a change takes effect at the next (re)connection. Static
 * addressing still raises IP_EVENT_STA_GOT_IP on association (esp_netif
 * reports the configured address when its DHCP client is stopped), so the
 * state machine sees exactly what it sees with DHCP. */
static void apply_ip_mode(void)
{
    char mode[8] = "dhcp";
    espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_IP_MODE, mode, sizeof(mode), NULL);
    char ip[16] = { 0 }, mask[16] = { 0 }, gw[16] = { 0 }, dns0[16] = { 0 }, dns1[16] = { 0 };
    esp_netif_ip_info_t info = { 0 };
    bool static_ok = false;
    if (strcmp(mode, "static") == 0) {
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_IP, ip, sizeof(ip), NULL);
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_NETMASK, mask, sizeof(mask), NULL);
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_GATEWAY, gw, sizeof(gw), NULL);
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_DNS0, dns0, sizeof(dns0), NULL);
        espos_config_get_str(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_DNS1, dns1, sizeof(dns1), NULL);
        static_ok = parse_ip4(ip, &info.ip) && parse_ip4(mask, &info.netmask);
        if (!static_ok) {
            ESP_LOGW(TAG, "wifi.ip_mode is static but ip \"%s\" / netmask \"%s\" is not an address: using DHCP", ip, mask);
        }
        (void)parse_ip4(gw, &info.gw); /* optional; 0.0.0.0 = no gateway */
    }
    if (!static_ok) {
        /* DHCP, or back to it: a start on a running client is ALREADY_STARTED, harmless */
        esp_err_t err = esp_netif_dhcpc_start(s_sta_netif);
        if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
            ESP_LOGW(TAG, "dhcpc_start: %s", esp_err_to_name(err));
        }
        return;
    }
    esp_err_t err = esp_netif_dhcpc_stop(s_sta_netif);
    if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STOPPED) {
        ESP_LOGW(TAG, "dhcpc_stop: %s", esp_err_to_name(err));
    }
    err = esp_netif_set_ip_info(s_sta_netif, &info);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "set_ip_info: %s", esp_err_to_name(err));
    }
    /* Without a DHCP lease nobody hands out resolvers: dns0 falls back to the
     * gateway, which on a boat is the router that resolves anyway. */
    const char *dns[2] = { dns0[0] ? dns0 : gw, dns1 };
    const esp_netif_dns_type_t types[2] = { ESP_NETIF_DNS_MAIN, ESP_NETIF_DNS_BACKUP };
    for (int i = 0; i < 2; i++) {
        esp_netif_dns_info_t d = { 0 };
        if (parse_ip4(dns[i], &d.ip.u_addr.ip4)) {
            d.ip.type = ESP_IPADDR_TYPE_V4;
            (void)esp_netif_set_dns_info(s_sta_netif, types[i], &d);
        }
    }
    ESP_LOGI(TAG, "static address %s/%s gateway %s dns %s%s%s", ip, mask, gw[0] ? gw : "none", dns[0][0] ? dns[0] : "none",
             dns1[0] ? " " : "", dns1);
}

static esp_err_t p_connect(void *ctx, const espos_wifi_net_t *net)
{
    (void)ctx;
    /* NB: s_disconnect_requested is deliberately left as is: the echo of a
     * disconnect issued just before this connect (same queue) still has to
     * be swallowed when it arrives during the new attempt. */
    atomic_fetch_add(&s_sm_radio_gen, 1);
    apply_ip_mode();
    wifi_config_t cfg = { 0 };
    /* wifi_sta_config_t: ssid[32] / password[64] need not be NUL-terminated
     * when full; strncpy pads shorter values with NUL. */
    strncpy((char *)cfg.sta.ssid, net->ssid, sizeof(cfg.sta.ssid));
    strncpy((char *)cfg.sta.password, net->psk, sizeof(cfg.sta.password));
    bool fast = false;
    if (net->has_bssid) {
        /* The operator's pin wins, always. It means "only this BSSID", so the
         * cache must not widen or narrow it. */
        cfg.sta.bssid_set = true;
        memcpy(cfg.sta.bssid, net->bssid, 6);
    } else if (espos_wifi_last_ap_usable(&s_last_ap, net->ssid, (uint8_t)atomic_load(&s_fast_attempts_left),
                                         net->has_bssid, BAND_PREF)) {
        /* Go straight back to the AP we were last associated with on this SSID.
         * Channel AND bssid: the channel is what removes the scan, the bssid is
         * what stops WIFI_FAST_SCAN settling for a different AP in the same ESS
         * on the way past. */
        cfg.sta.bssid_set = true;
        memcpy(cfg.sta.bssid, s_last_ap.bssid, 6);
        cfg.sta.channel = s_last_ap.channel;
        fast = true;
        atomic_fetch_sub(&s_fast_attempts_left, 1);
    }
    /* FAST_SCAN stops at the first acceptable AP, which is the whole point when
     * we already know which one that is. Otherwise scan everything and take the
     * strongest -- the behaviour every other build has had. */
    cfg.sta.scan_method = fast ? WIFI_FAST_SCAN : WIFI_ALL_CHANNEL_SCAN;
    cfg.sta.sort_method = WIFI_CONNECT_AP_BY_SIGNAL;
#if CONFIG_SOC_WIFI_SUPPORT_5G
    /* IDF documents 10 as the default, but the zeroed config above would
     * hand the driver 0, which never prefers 5 GHz. */
    cfg.sta.threshold.rssi_5g_adjustment = BAND_PREF;
#endif
    /* With a password configured refuse open/WEP networks (WPA-PSK is the
     * floor; WPA2 and WPA3-SAE/H2E are negotiated when the AP offers them). */
    cfg.sta.threshold.authmode = net->psk[0] ? WIFI_AUTH_WPA_PSK : WIFI_AUTH_OPEN;
    cfg.sta.pmf_cfg.capable = true;
    cfg.sta.pmf_cfg.required = false;
    cfg.sta.sae_pwe_h2e = WPA3_SAE_PWE_BOTH;
#if BAND_NEIGHBORS
    /* Radio measurements, for the neighbor report the 5 GHz check asks for.
     * Unlike btm_enabled, it leaves the BSSID and channel set here alone. */
    cfg.sta.rm_enabled = 1;
#endif
    esp_err_t err = esp_wifi_set_config(WIFI_IF_STA, &cfg);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "set_config: %s", esp_err_to_name(err));
        return err;
    }
    if (net->has_bssid) {
        ESP_LOGI(TAG, "connecting to '%s' (pinned BSSID)", net->ssid);
    } else if (fast) {
        /* Say so: an operator comparing a slow cold boot with a fast reconnect
         * needs to know which of the two paths a given attempt took. */
        ESP_LOGI(TAG, "connecting to '%s' (channel %u, last known AP)", net->ssid,
                 (unsigned)s_last_ap.channel);
    } else {
        ESP_LOGI(TAG, "connecting to '%s' (all channels)", net->ssid);
    }
    /* Before the call: its failure may be reported before it returns. */
    atomic_store(&s_attempt_fast, fast);
    atomic_store(&s_join_how, net->has_bssid ? JOIN_PINNED : fast ? JOIN_LAST_AP
                                                                  : JOIN_SCAN);
#if BAND_RETURN
    atomic_store(&s_attempt_pinned, net->has_bssid);
    taskENTER_CRITICAL(&s_band_net_mux);
    memcpy(s_attempt_net.ssid, net->ssid, sizeof(s_attempt_net.ssid));
    memcpy(s_attempt_net.psk, net->psk, sizeof(s_attempt_net.psk));
    taskEXIT_CRITICAL(&s_band_net_mux);
#endif
    err = esp_wifi_connect();
    if (err != ESP_OK) {
        atomic_store(&s_attempt_fast, false); /* no attempt, no event */
        ESP_LOGE(TAG, "esp_wifi_connect: %s", esp_err_to_name(err));
    }
    return err;
}

static esp_err_t p_disconnect(void *ctx)
{
    (void)ctx;
    atomic_fetch_add(&s_sm_radio_gen, 1);
    atomic_store(&s_disconnect_requested, true);
    atomic_store(&s_leave_requested, true);
    esp_err_t err = esp_wifi_disconnect();
    if (err != ESP_OK) {
        atomic_store(&s_disconnect_requested, false);
        atomic_store(&s_leave_requested, false);
    }
    return ESP_OK;
}

static esp_err_t p_portal_start(void *ctx)
{
    (void)ctx;
    if (s_portal_up) {
        return ESP_OK;
    }
    /* Before the AP comes up: a phone may join the moment it does. */
    atomic_store(&s_portal_clients, 0);
    char ssid[33], psk[65];
    espos_wifi_portal_credentials(ssid, psk);
    wifi_config_t ap = { 0 };
    strncpy((char *)ap.ap.ssid, ssid, sizeof(ap.ap.ssid));
    ap.ap.ssid_len = (uint8_t)strlen(ssid);
    ap.ap.channel = 1;
    ap.ap.max_connection = 4;
    ap.ap.beacon_interval = 100; /* explicit: a hosted co-processor does not default 0 → 100 */
    if (psk[0]) {
        strncpy((char *)ap.ap.password, psk, sizeof(ap.ap.password));
        ap.ap.authmode = WIFI_AUTH_WPA2_PSK;
        ap.ap.pmf_cfg.capable = true;
    } else {
        ap.ap.authmode = WIFI_AUTH_OPEN;
    }
    ESP_LOGD(TAG, "portal: switching to APSTA");
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_APSTA);
    ESP_LOGD(TAG, "portal: set_mode → %s", esp_err_to_name(err));
    if (err == ESP_OK) {
        err = esp_wifi_set_config(WIFI_IF_AP, &ap);
        ESP_LOGD(TAG, "portal: set_config → %s", esp_err_to_name(err));
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "portal start failed: %s", esp_err_to_name(err));
        esp_wifi_set_mode(WIFI_MODE_STA);
        return err;
    }
    /* esp_wifi_set_mode(APSTA) brings the access point up carrying the
     * driver's default configuration, and the set_config above then applies
     * ours -- which restarts it. IDF starts the DHCP server off the netif's
     * up-event, so on a restart it can end up bound while the interface is
     * down, and a client then associates but never gets a lease. Observed on
     * the P4: "softap started / stopped", DHCP started, "softap started".
     *
     * Configuring before the mode is not an option -- esp_wifi_set_config()
     * answers ESP_ERR_WIFI_MODE while the current mode has no AP -- so make
     * sure the server is running once the interface has settled instead. */
    esp_netif_t *ap_netif = esp_netif_get_handle_from_ifkey("WIFI_AP_DEF");
    if (ap_netif) {
        /* This runs while the interface is still coming up, so the server is
         * normally not started yet and we start it here; IDF starting it again
         * on the netif's up-event is harmless. What this removes is the case
         * where the restart leaves nothing bound and a client gets no lease. */
        esp_netif_dhcp_status_t st = ESP_NETIF_DHCP_INIT;
        if (esp_netif_dhcps_get_status(ap_netif, &st) == ESP_OK && st != ESP_NETIF_DHCP_STARTED) {
            esp_err_t derr = esp_netif_dhcps_start(ap_netif);
            if (derr != ESP_OK && derr != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
                ESP_LOGE(TAG, "portal: dhcps_start: %s (clients will not get an address)",
                         esp_err_to_name(derr));
            }
        }
    }

    (void)apply_tx_power(false); /* a failure is logged and retried on the next change */
    s_portal_up = true;
    espos_wifi_portal_dns_start(PORTAL_IP);
    ESP_LOGI(TAG, "portal up: join \"%s\" (%s) and open http://%s/", ssid, psk[0] ? "WPA2" : "open", PORTAL_IP);
    return ESP_OK;
}

static esp_err_t p_portal_stop(void *ctx)
{
    (void)ctx;
    if (!s_portal_up) {
        return ESP_OK;
    }
    espos_wifi_portal_dns_stop();
    s_portal_up = false;
    atomic_store(&s_portal_clients, 0);
    esp_err_t err = esp_wifi_set_mode(WIFI_MODE_STA);
    (void)apply_tx_power(false);
    ESP_LOGI(TAG, "portal down");
    return err;
}

static void timer_cb(TimerHandle_t t)
{
    (void)t;
    espos_wifi_dispatch(ESPOS_WIFI_EV_TIMER, NULL);
}

/* Timer commands go through the daemon's queue; from the daemon task itself
 * we must not block, elsewhere a short wait beats silently losing a state
 * timeout when the queue is momentarily full. */
static TickType_t timer_block(void)
{
    return xTaskGetCurrentTaskHandle() == xTimerGetTimerDaemonTaskHandle() ? 0 : pdMS_TO_TICKS(100);
}

static void p_arm_timer(void *ctx, uint32_t ms)
{
    (void)ctx;
    if (!s_timer) {
        return;
    }
    /* round UP: the SM ignores a fire that arrives before now_ms()+ms */
    TickType_t ticks = (ms + portTICK_PERIOD_MS - 1) / portTICK_PERIOD_MS + 1;
    if (xTimerChangePeriod(s_timer, ticks, timer_block()) != pdPASS) { /* also starts it */
        ESP_LOGE(TAG, "timer re-arm failed (queue full)");
    }
}

static void p_cancel_timer(void *ctx)
{
    (void)ctx;
    if (s_timer && xTimerStop(s_timer, timer_block()) != pdPASS) {
        ESP_LOGE(TAG, "timer stop failed (queue full)");
    }
}

static uint32_t p_now_ms(void *ctx)
{
    (void)ctx;
    return (uint32_t)(xTaskGetTickCount() * portTICK_PERIOD_MS);
}

static uint32_t p_random(void *ctx)
{
    (void)ctx;
    return esp_random();
}

static const espos_wifi_port_t k_sm_port = {
    .connect = p_connect,
    .disconnect = p_disconnect,
    .portal_start = p_portal_start,
    .portal_stop = p_portal_stop,
    .arm_timer = p_arm_timer,
    .cancel_timer = p_cancel_timer,
    .now_ms = p_now_ms,
    .random = p_random,
    .status_changed = NULL, /* filled by the core */
};

/* ---------------------------------------------------------- driver */

static void load_fresh(void)
{
    bool v = false;
    espos_config_get_bool(ESPOS_CFG_NS_WIFI, ESPOS_CFG_WIFI_FRESH_ASSOC, &v);
    atomic_store(&s_fresh_enabled, v);
}

/* On the writer's task, so a change made before the first association (from
 * the setup portal, say) still applies to it. */
static void on_fresh_change(const char *ns, const char *key, void *arg)
{
    (void)arg;
    if (strcmp(ns, ESPOS_CFG_NS_WIFI) == 0 && strcmp(key, ESPOS_CFG_WIFI_FRESH_ASSOC) == 0) {
        load_fresh();
    }
}

static esp_err_t d_init(void)
{
    if (s_inited) {
        return ESP_OK;
    }
    esp_err_t err = esp_netif_init();
    if (err != ESP_OK) {
        return err;
    }
    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        return err;
    }
    if (!s_sta_netif) {
        s_sta_netif = esp_netif_create_default_wifi_sta();
    }
    if (!s_ap_netif) {
        s_ap_netif = esp_netif_create_default_wifi_ap();
    }
    /* espos_net sets the hostname on it now (before the first DHCP request)
     * and reads its link-local address for /net/status. */
    (void)espos_net_register_if(ESPOS_NET_IF_WIFI_STA, s_sta_netif);
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    err = esp_wifi_init(&init);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_init: %s", esp_err_to_name(err));
        return err;
    }
    /* Credentials live in espos_config; do not let the driver persist its own copy. */
    esp_wifi_set_storage(WIFI_STORAGE_RAM);
    static bool handlers_registered;
    if (!handlers_registered) {
        ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_ip_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_LOST_IP, on_ip_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_ASSIGNED_IP_TO_CLIENT, on_ip_event, NULL));
        ESP_ERROR_CHECK(esp_event_handler_register(s_hold_base, ESP_EVENT_ANY_ID, on_hold_timer, NULL));
#if BAND_RETURN
        ESP_ERROR_CHECK(esp_event_handler_register(s_band_base, ESP_EVENT_ANY_ID, on_band_timer, NULL));
#endif
        (void)espos_config_subscribe(on_fresh_change, NULL);
        handlers_registered = true;
    }
    load_fresh();
    if (!s_timer) {
        s_timer = xTimerCreate("espos_wifi", pdMS_TO_TICKS(1000), pdFALSE, NULL, timer_cb);
        if (!s_timer) {
            return ESP_ERR_NO_MEM;
        }
    }
#if BAND_RETURN
    if (!s_band_timer) {
        /* Without it there is no check: the station stays where it joined. */
        const esp_timer_create_args_t args = { .callback = band_timer_cb, .name = "espos_wifi_band" };
        if (esp_timer_create(&args, &s_band_timer) != ESP_OK) {
            s_band_timer = NULL;
            ESP_LOGW(TAG, "5 GHz check timer not created: no return from 2.4 GHz");
        }
    }
#endif
    if (!s_hold_timer && CONFIG_ESPOS_WIFI_KEEP_IP_S > 0) {
        /* Without it no address is held (hold_on_drop): not worth failing for. */
        const esp_timer_create_args_t args = { .callback = hold_timer_cb, .name = "espos_wifi_hold" };
        if (esp_timer_create(&args, &s_hold_timer) != ESP_OK) {
            s_hold_timer = NULL;
        }
    }
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    err = esp_wifi_start();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_wifi_start: %s", esp_err_to_name(err));
        return err;
    }
#if ESPOS_WIFI_I154_COEX
    /* A Zigbee or Thread build shares the chip's one 2.4 GHz radio with
     * 802.15.4, and the software arbiter schedules the two only once it is
     * told to; Bluetooth gets that by itself, 802.15.4 does not. Without it a
     * coordinator, whose receiver is always on, starves the station: the AP
     * drops it for missing ACKs and every rejoin times out. */
    err = esp_coex_wifi_i154_enable();
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "802.15.4 coexistence not enabled: %s", esp_err_to_name(err));
    }
#endif
    s_inited = true;
    s_tx_limited = false; /* a fresh driver starts from its default */
    (void)apply_tx_power(true);
    return ESP_OK;
}

static esp_err_t d_deinit(void)
{
    if (!s_inited) {
        return ESP_OK;
    }
    p_portal_stop(NULL);
    esp_wifi_stop();
    esp_wifi_deinit(); /* d_init re-inits; netifs, handlers and the timer stay */
    /* A stopped driver reports none of its scans. Here rather than on
     * STA_STOP, which the event loop may handle after the next scan began. */
    scanq_reset();
    s_inited = false;
    return ESP_OK;
}

static int8_t d_rssi(void)
{
    wifi_ap_record_t ap;
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK) {
        return ap.rssi;
    }
    return 0;
}

static esp_err_t d_scan_start(uint32_t gen)
{
    scanq_push(ESPOS_WIFI_SCAN_WEB, gen, ESPOS_WIFI_SCANQ_WEB_LOST_MS);
    esp_err_t err = esp_wifi_scan_start(NULL, false);
    if (err != ESP_OK) {
        scanq_unpush();
    }
    if (err == ESP_ERR_WIFI_STATE) {
        return ESP_ERR_INVALID_STATE;
    }
    return err;
}

static esp_err_t d_set_ps(const char *mode)
{
    wifi_ps_type_t ps = WIFI_PS_NONE;
    if (strcmp(mode, "min") == 0) {
        ps = WIFI_PS_MIN_MODEM;
    } else if (strcmp(mode, "max") == 0) {
        ps = WIFI_PS_MAX_MODEM;
    }
    return esp_wifi_set_ps(ps);
}

static esp_err_t d_set_tx_power(int dbm)
{
    int q = espos_wifi_tx_power_qdbm(dbm);
    if (q == s_tx_qdbm && !s_tx_pending) {
        return ESP_OK;
    }
    /* Kept even when the driver refuses it: the next radio start or portal
     * change tries it again, and so does the same value asked for again. */
    s_tx_qdbm = q;
    return apply_tx_power(true);
}

static const espos_wifi_driver_t k_driver = {
    .init = d_init,
    .deinit = d_deinit,
    .sm_port = &k_sm_port,
    .rssi = d_rssi,
    .scan_start = d_scan_start,
    .set_ps = d_set_ps,
    .set_tx_power = d_set_tx_power,
    .portal_ip = PORTAL_IP,
    .stall_latch = &s_stall_latch,
    .fresh_reconnect = d_fresh_reconnect,
#if BAND_RETURN
    .band_scan = d_band_scan,
    .band_move = d_band_move,
#endif
};

const espos_wifi_driver_t *espos_wifi_driver(void)
{
    return &k_driver;
}
