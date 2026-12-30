/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The start sequence. Nothing here owns state beyond the options it was
 * started with; every component keeps its own and enforces its own order
 * guard, so this file is the recommended order written down once, not the
 * only way to get a working device.
 */
#include <stdio.h>
#include <string.h>

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "espos.h"
#include "espos_cfg_keys.h"
#include "espos_console.h"
#include "espos_config.h"
#include "espos_event.h"
#include "espos_health.h"
#include "espos_httpd.h"
#include "espos_log.h"
#include "espos_net.h"
#include "espos_time.h"
/* espos_wifi is in the build on every target with a radio (or, ESP32-P4, a
 * co-processor) and excluded on the 802.15.4-only H-series; CONFIG_ESPOS_WIFI
 * lets a firmware that links it (an Ethernet gateway on a WiFi chip) leave
 * the station off without touching the component list. */
#if ESPOS_HAVE_WIFI && CONFIG_ESPOS_WIFI
#define START_WIFI 1
#include "espos_wifi.h"
#else
#define START_WIFI 0
#endif
/* Wired Ethernet: the component, a controller (the internal EMAC or a W5500),
 * and the switch. Started beside the WiFi station, not instead of it --
 * espos_net picks the route and prefers the cable. */
#if ESPOS_HAVE_ETH && CONFIG_ESPOS_ETH_HAVE_CONTROLLER && CONFIG_ESPOS_ETH
#define START_ETH 1
#include "espos_eth.h"
#else
#define START_ETH 0
#endif
#if ESPOS_HAVE_SK
#include "espos_sk.h"
#endif
#if ESPOS_HAVE_OTA
#include "espos_ota.h"
#endif
/* espos_ble compiles its gateway only with a selected backend. A
 * project that links the component without the stack has no
 * espos_ble_start() to call, so "built" means both. */
#if ESPOS_HAVE_BLE && (defined(CONFIG_BT_BLUEDROID_ENABLED) || defined(CONFIG_ESPOS_BLE_NIMBLE))
#define START_BLE 1
#include "espos_ble.h"
#else
#define START_BLE 0
#endif
/* BLE provisioning, for a device with no network yet. Like the gateway it
 * needs Bluedroid, and it needs its Kconfig switch: it costs flash and takes
 * the radio from the BLE scanner while it runs. */
#if ESPOS_HAVE_PROV && CONFIG_ESPOS_PROV && defined(CONFIG_BT_BLUEDROID_ENABLED)
#define START_PROV 1
#include "espos_prov.h"
#else
#define START_PROV 0
#endif
/* The deep-sleep duty cycle. Off until power.mode says cycle; linking it only
 * starts the task that watches for that. */
#if ESPOS_HAVE_POWER
#define START_POWER 1
#include "espos_power.h"
#else
#define START_POWER 0
#endif

static const char *TAG = "espos";

#if START_PROV
/* Read from config rather than asking espos_wifi: this must answer the same
 * on a build where the state machine has not started, and espos_core should
 * not reach into espos_wifi's internals for one boolean. Same four keys
 * espos_wifi itself loads. */
static bool any_wifi_network_configured(void)
{
    static const char *const ssid_keys[] = { ESPOS_CFG_WIFI_SSID0, ESPOS_CFG_WIFI_SSID1,
                                             ESPOS_CFG_WIFI_SSID2, ESPOS_CFG_WIFI_SSID3 };
    for (size_t i = 0; i < sizeof(ssid_keys) / sizeof(ssid_keys[0]); i++) {
        /* 33 = the 32-octet maximum SSID plus its terminator, so a full-length
         * SSID reads back whole rather than ESP_ERR_INVALID_SIZE. */
        char ssid[33] = { 0 };
        esp_err_t err = espos_config_get_str(ESPOS_CFG_NS_WIFI, ssid_keys[i], ssid, sizeof(ssid), NULL);
        /* A read cannot fail for a declared key (it yields the stored value or
         * the default), and these four are declared by espos_wifi. If one ever
         * does, treat it as "might be configured" and skip provisioning: a
         * device that quietly advertises for anyone to claim is the worse
         * outcome of the two. */
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "could not read %s (%s); not starting BLE provisioning", ssid_keys[i],
                     esp_err_to_name(err));
            return true;
        }
        if (ssid[0]) {
            return true;
        }
    }
    return false;
}
#endif

/* Filled in by CMakeLists.txt; the fallbacks only matter to a build that
 * compiles this file outside the component (a host unit test, say). */
#ifndef ESPOS_VERSION
#define ESPOS_VERSION "0.0.0-unknown"
#endif
#ifndef ESPOS_PROJECT_NAME
#define ESPOS_PROJECT_NAME "espos"
#endif
#ifndef ESPOS_PROJECT_VER
#define ESPOS_PROJECT_VER "?"
#endif

#define APP_NAME_MAX 32
/* Long enough for a real product name -- "Waveshare
 * ESP32-P4-WIFI6-Touch-LCD-7B" is 38 -- and bounded because it lands in a
 * fixed struct rather than being held by pointer: espos_start()'s opts may
 * be a compound literal that goes out of scope the moment it returns. */
#define BOARD_MAX 63

static struct {
    SemaphoreHandle_t lock; /* two tasks calling espos_start() at once run it once */
    bool inited;
    bool network_started;
    bool started;
    bool health_watchdog; /* arm espos_health's policy in espos_init() */
    char app_name[APP_NAME_MAX + 1];
    char board[BOARD_MAX + 1];
} s = { .health_watchdog = true }; /* the default when espos_init() is called without espos_start() */

/* netDown is a warning and never fatal, by construction. A router reboot, an
 * access-point roam or a trip out of range are normal, and the transport
 * reconnects by itself; a restart would throw away the UI, every socket and
 * any unsaved state to fix nothing, and while the network is marginal it
 * would repeat every strike window — a consumer once shipped exactly that
 * and got a panel rebooting every ~90 s. The link that only LOOKS connected
 * (a wedged co-processor transport) is caught by espos_sk's skLinkStalled,
 * which watches real traffic and is the case a restart does fix; a station
 * that never gets back in at all is espos_wifi's wifiStalled. */
static void on_network(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    (void)arg;
    (void)base;
    (void)data;
    if (id == ESPOS_EVENT_NETWORK_UP) {
        (void)espos_health_report_ex("netDown", ESPOS_HEALTH_NORMAL, "", 0);
    } else if (id == ESPOS_EVENT_NETWORK_DOWN) {
        (void)espos_health_report_ex("netDown", ESPOS_HEALTH_WARN, "network link lost", 0);
    }
}

/* One stage of the sequence: on failure say which one, so the boot log
 * reads "espos_wifi_start: ESP_ERR_NO_MEM" rather than a bare error code
 * from app_main's ESP_ERROR_CHECK. */
#define STAGE(call)                                                      \
    do {                                                                 \
        esp_err_t stage_err_ = (call);                                   \
        if (stage_err_ != ESP_OK) {                                      \
            ESP_LOGE(TAG, "%s: %s", #call, esp_err_to_name(stage_err_)); \
            return stage_err_;                                           \
        }                                                                \
    } while (0)

const char *espos_version(void)
{
    return ESPOS_VERSION;
}

int espos_abi_version(void)
{
    return ESPOS_ABI_VERSION;
}

const char *espos_app_name(void)
{
    return s.app_name[0] ? s.app_name : ESPOS_PROJECT_NAME;
}

const char *espos_board(void)
{
    /* NULL, not "", so a caller can tell "not declared" from "declared empty"
     * -- api_system.c omits the field entirely rather than showing a blank. */
    return s.board[0] ? s.board : NULL;
}

/* The strong half of the hook espos_httpd declares weak, so /system/info can
 * report the board without espos_httpd depending on espos_core -- espos_core
 * starts espos_httpd, so the dependency can only go this way.
 *
 * This file needs no WHOLE_ARCHIVE to be pulled in, unlike espos_time's
 * log_wallclock.c (#49): app_main calls espos_start(), which is here, so the
 * object is always in the link. Verified with nm rather than assumed -- that
 * is precisely the check #49 went without. */
const char *espos_httpd_board_hook(void)
{
    return espos_board();
}

esp_err_t espos_init(void)
{
    if (s.inited) {
        return ESP_OK;
    }
    /* Log ring first: the banner below is the first line a reader of
     * /api/v1/logs sees, and everything config says about itself follows. */
    STAGE(espos_log_init());
    ESP_LOGI(TAG, "espOS %s on %s — app %s %s", espos_version(), CONFIG_IDF_TARGET, espos_app_name(), ESPOS_PROJECT_VER);
    esp_err_t err = espos_config_init(NULL, NULL);
    if (err == ESP_ERR_INVALID_STATE && espos_config_is_ready()) {
        err = ESP_OK; /* the application brought the store up itself; fine */
    }
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "espos_config_init: %s", esp_err_to_name(err));
        return err;
    }
    s.inited = true;
    /* Before the network exists, so the first NETWORK_UP is heard: it is the
     * clear that retires a netDown a previous boot may have left on the server. */
    if (espos_event_subscribe(ESPOS_EVENT_NETWORK_UP, on_network, NULL) != ESP_OK ||
        espos_event_subscribe(ESPOS_EVENT_NETWORK_DOWN, on_network, NULL) != ESP_OK) {
        ESP_LOGW(TAG, "netDown health condition unavailable (event subscribe failed)");
    }
    /* First thing after the config, watchdog or not: a boot that never armed
     * the streak would leave the last boot's record settling, and a crash a
     * day later would extend it. */
    (void)espos_health_crash_streak();
#if CONFIG_ESPOS_CORE_HEALTH_WATCHDOG
    if (s.health_watchdog) {
        /* Not a STAGE: a device that boots without its watchdog beats one that
         * does not boot, and the log says which it is. */
        esp_err_t herr = espos_health_policy_start();
        if (herr != ESP_OK) {
            ESP_LOGE(TAG, "espos_health_policy_start: %s — running without the health watchdog", esp_err_to_name(herr));
        }
    } else {
        ESP_LOGW(TAG, "health watchdog off (espos_start_opts_t.health_watchdog)");
    }
#endif
#if CONFIG_ESPOS_CONSOLE
    /* Here rather than with the network: the console is the way in for a
     * device whose network does not come up, so it must not depend on it.
     * Not fatal -- a device without its console is still a device. */
    esp_err_t cerr = espos_console_start();
    if (cerr != ESP_OK) {
        ESP_LOGW(TAG, "serial config console unavailable: %s", esp_err_to_name(cerr));
    }
#endif
    (void)espos_event_post(ESPOS_EVENT_CONFIG_READY, NULL, 0);
    return ESP_OK;
}

esp_err_t espos_start_network(void)
{
    if (!espos_config_is_ready()) {
        ESP_LOGE(TAG, "espos_start_network: call espos_init() first (or espos_start())");
        return ESP_ERR_INVALID_STATE;
    }
    if (s.network_started) {
        return ESP_OK;
    }
    /* httpd before net: /net/status and the portal's page live on it. net
     * before any transport: it owns the hostname the transport's DHCP request
     * carries, and the mDNS responder. time after net and before every
     * transport, so the first NETWORK_UP — whichever transport produces it —
     * is the one that starts SNTP. wifi (when built and enabled) before
     * sk: discovery is mDNS and needs a link. ota and ble need all of it. */
    STAGE(espos_httpd_start());
    STAGE(espos_net_start());
    /* Not a STAGE: a device that boots without knowing the time still does
     * everything else, and the log says which it is. The alternative — refusing
     * to come up because an NTP client could not be armed — would be a device
     * bricked by a configuration typo. */
    {
        esp_err_t terr = espos_time_start();
        if (terr != ESP_OK) {
            ESP_LOGE(TAG, "espos_time_start: %s — running without a wall clock", esp_err_to_name(terr));
        }
    }
#if START_WIFI
    STAGE(espos_wifi_start());
#else
    ESP_LOGW(TAG, "no WiFi in this build: the network comes up only if a transport reports into espos_net");
#endif
#if START_ETH
    /* After the seam (the netif takes its hostname from espos_net), and NOT
     * through STAGE(): a PHY that does not answer -- a board without one, a
     * wrong reset GPIO -- must not fail espos_start(), or every
     * ESP_ERROR_CHECK(espos_start()) becomes a reboot loop on a device that
     * could have come up on WiFi. A cable that is simply not plugged in is not
     * an error at all: the driver starts and waits for a link. */
    esp_err_t eth_err = espos_eth_start();
    if (eth_err != ESP_OK) {
        ESP_LOGW(TAG, "wired Ethernet unavailable: %s", esp_err_to_name(eth_err));
    }
#endif
#if ESPOS_HAVE_SK
    /* Shows up in the server's access-request list as "<app> <hostname>"
     * unless sk.description is set — the operator approving it sees which
     * device asks. */
    (void)espos_sk_set_app_name(espos_app_name());
    STAGE(espos_sk_start());
#endif
#if ESPOS_HAVE_OTA
    STAGE(espos_ota_start());
#endif
#if START_BLE
/* START_WIFI, not ESPOS_HAVE_WIFI: espos_wifi.h is only included when the
 * station is actually started, and a station that never starts raises no
 * portal to catch up on. Guarding on the component alone broke the build of
 * any firmware with BLE and CONFIG_ESPOS_WIFI off -- an Ethernet gateway. */
#if START_WIFI
    /* BEFORE espos_ble_start(), not after. The portal is raised inside
     * espos_wifi_start() above, so the gateway missed the PORTAL_UP event --
     * but suspending after it has started is too late: it has already armed a
     * scan, and arming is asynchronous, so the suspension finds s_scanning
     * still false, stops nothing, and the scan starts a millisecond later.
     * Observed exactly that: "scanning suspended" at 4516 ms, "scanning" at
     * 4517 ms, and the scanner then held half the airtime for the whole
     * portal session while the log claimed it was suspended.
     *
     * Taking the hold first means espos_ble_start() sees a non-zero count and
     * never arms the scan at all.
     *
     * This is not a nicety on a co-processor part: the ESP32-P4's C6 is ONE
     * radio serving WiFi and BLE, and the gateway's default scan takes half
     * the airtime (160 ms window, 320 ms interval). A device showing its
     * setup portal has nowhere to publish advertisements to anyway. */
    espos_wifi_status_t wst;
    if (espos_wifi_get_status(&wst) == ESP_OK && wst.sm.portal_active) {
        espos_ble_portal_hold(true);
    }
#endif
    /* Not fatal, for the same reason provisioning and the duty cycle below are
     * not: a device that cannot bring up its radio is still a device, and one
     * that serves its web UI is more useful than one that reboot-loops.
     *
     * Seen on an ESP32-C5 (2026-09-16): with the station up and the setup
     * portal running, Bluedroid could not be initialised -- 166 KiB of heap on
     * a single-core part, with WiFi holding most of it -- and espos_ble_start()
     * returned ESP_ERR_NO_MEM. Everything else had already started: config, the
     * health watchdog, httpd, mDNS, the portal. STAGE() returned that error up
     * to the application, whose ESP_ERROR_CHECK(espos_start(NULL)) aborted, and
     * the device boot-looped rather than letting anyone reach the page that
     * would have told them what was wrong.
     *
     * espos_ble_start() returns ESP_OK when the config disables it, so an error
     * here is a real failure and worth a warning rather than silence. */
    esp_err_t ble_err = espos_ble_start();
    if (ble_err != ESP_OK) {
        ESP_LOGW(TAG, "BLE unavailable: %s", esp_err_to_name(ble_err));
    }
#endif
#if START_PROV
    /* Only when nothing is configured to join. A device already on a network
     * must not sit advertising for anyone in range to reconfigure it, and the
     * scanner provisioning displaces is the gateway's whole job. Re-provisioning
     * a working device is deliberate: clear the networks, or call
     * espos_prov_start() from the application.
     *
     * Deliberately not fatal: a device that cannot advertise should still come
     * up on a network it already knows. */
    if (!any_wifi_network_configured()) {
        esp_err_t prov_err = espos_prov_start(NULL);
        if (prov_err != ESP_OK) {
            ESP_LOGW(TAG, "BLE provisioning unavailable: %s", esp_err_to_name(prov_err));
        }
    }
#endif
#if START_POWER
    /* Last: it waits for everything above. Not fatal either -- a device that
     * cannot run its duty cycle is still a device, and one that stays awake is
     * better than one that reboot-loops. */
    esp_err_t power_err = espos_power_start();
    if (power_err != ESP_OK) {
        ESP_LOGW(TAG, "duty cycle unavailable: %s", esp_err_to_name(power_err));
    }
#endif
    s.network_started = true;
    return ESP_OK;
}

esp_err_t espos_start(const espos_start_opts_t *opts)
{
    static const espos_start_opts_t defaults = ESPOS_START_OPTS_DEFAULT;
    if (!opts) {
        opts = &defaults;
    }
    if (!s.lock) {
        s.lock = xSemaphoreCreateMutex();
        if (!s.lock) {
            return ESP_ERR_NO_MEM;
        }
    }
    xSemaphoreTake(s.lock, portMAX_DELAY);
    esp_err_t err = ESP_OK;
    if (s.started) {
        goto out;
    }
    if (opts->app_name && opts->app_name[0]) {
        snprintf(s.app_name, sizeof(s.app_name), "%s", opts->app_name);
    }
    if (opts->board && opts->board[0]) {
        snprintf(s.board, sizeof(s.board), "%s", opts->board);
    }
#if CONFIG_ESPOS_CORE_HEALTH_WATCHDOG
    s.health_watchdog = opts->health_watchdog;
#else
    s.health_watchdog = false;
#endif
    err = espos_init();
    if (err != ESP_OK) {
        goto out;
    }
    if (opts->before_network) {
        err = opts->before_network(opts->arg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "before_network: %s", esp_err_to_name(err));
            goto out;
        }
    }
    err = espos_start_network();
    if (err == ESP_OK) {
        s.started = true;
    }
out:
    xSemaphoreGive(s.lock);
    return err;
}
