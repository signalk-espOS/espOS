/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdbool.h>
#include "esp_err.h"
#include "espos_wifi.h"
#include "espos_wifi_sm.h"

#ifdef __cplusplus
extern "C" {
#endif

/* Implemented by the driver port (port_idf.c on device, port_sim.c on the
 * host). The port fills the SM callbacks and reports events back through
 * espos_wifi_dispatch(). The device id and the hostname are espos_net's:
 * the port hands its station netif to espos_net_register_if() and gets the
 * name set there. */
typedef struct {
    esp_err_t (*init)(void);                     /* netif/driver up, not connected */
    esp_err_t (*deinit)(void);
    const espos_wifi_port_t *sm_port;            /* connect/disconnect/portal/timer/now/random */
    int8_t (*rssi)(void);                        /* current STA RSSI, 0 if unknown */
    esp_err_t (*scan_start)(void);               /* results via espos_wifi_scan_done() */
    esp_err_t (*set_ps)(const char *mode);       /* "none" | "min" | "max" */
    /* wifi.tx_power in dBm, 0 = the driver default. The port keeps it and
     * applies it again whenever the radio restarts or changes mode. NULL =
     * not supported. */
    esp_err_t (*set_tx_power)(int dbm);
    const char *portal_ip;                       /* e.g. "192.168.4.1" */
    /* A word that survives every reset but a power-on (RTC_NOINIT on a
     * device): ESPOS_WIFI_STALL_LATCHED while wifiStalled is raised or held off,
     * anything else otherwise. NULL = none. */
    uint32_t *stall_latch;
    /* Join again after the wifi.fresh_assoc drop (port_idf.c). Run by the
     * drainer, in order with the state machine's own connects and
     * disconnects; an error counts as a failed attempt. NULL = none. */
    esp_err_t (*fresh_reconnect)(void);
    /* The way back to 5 GHz (wifi_band.c), run by the drainer while the
     * station is connected. band_scan starts the short scan for the 5 GHz
     * AP, whose end the port reports with espos_wifi_band_scan_end(); an
     * error means no scan started. band_move leaves the 2.4 GHz AP for it.
     * NULL = none. */
    esp_err_t (*band_scan)(void);
    esp_err_t (*band_move)(void);
} espos_wifi_driver_t;

const espos_wifi_driver_t *espos_wifi_driver(void);   /* the linked port */

/* Called by the port (any task); serialised internally. */
void espos_wifi_dispatch(espos_wifi_event_t ev, const void *arg);
/* Queue the driver's fresh_reconnect behind the radio actions already queued. */
void espos_wifi_request_fresh_reconnect(void);
/* Queue the driver's band_scan (move false) or band_move behind the radio
 * actions already queued. */
void espos_wifi_request_band(bool move);
/* A band scan still marked running this long after it started has ended
 * without a word: a scan the web UI asks for then goes ahead. The port keeps
 * the band scan's claim on the next SCAN_DONE regardless: scans report in
 * the order they started, so a late one is still the band scan's. */
#define ESPOS_WIFI_BAND_SCAN_STALE_MS 5000u
/* The same for a scan of the web UI's: well above a full dual-band scan
 * (about 8 s with DFS channels scanned passively). */
#define ESPOS_WIFI_SCAN_STALE_MS 20000u
/* The port's band scan has ended (or never started). */
void espos_wifi_band_scan_end(void);
void espos_wifi_scan_done(const espos_wifi_scan_entry_t *entries, size_t n);
/* A scan of the web UI's is out (and not yet ESPOS_WIFI_SCAN_STALE_MS old). */
bool espos_wifi_scan_pending(void);
/* Effective portal SSID/PSK for the port to bring the AP up with. */
void espos_wifi_portal_credentials(char ssid[33], char psk[65]);

/* HTTP endpoints (api_wifi.c). */
esp_err_t espos_wifi_register_api(void);
/* /api/v1/system/coprocessor/update (coproc_update.c); registers nothing on a
 * build without a hosted co-processor. */
esp_err_t espos_wifi_coproc_register_api(void);
/* Suspend the co-processor heartbeat watchdog while an update keeps the link
 * busy (hosted_watchdog.c); false re-arms it. A no-op without one. */
void espos_wifi_hosted_watchdog_hold(bool hold);

#ifdef __cplusplus
}
#endif
