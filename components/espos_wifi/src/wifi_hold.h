// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The station's address kept through a short drop, so the TCP connections
 * bound to it outlive the drop (wifi_hold.c). Zero-initialised is "nothing
 * held". Used on the default event loop only. */
typedef struct {
    bool held;
    char ssid[33];       /* the network the address belongs to */
    int64_t deadline_ms; /* when a running hold ends without an association */
} espos_wifi_hold_t;

typedef enum {
    ESPOS_WIFI_HOLD_NO,        /* take the address down, as IDF does */
    ESPOS_WIFI_HOLD_STARTED,   /* keep it; arm the expiry for the deadline */
    ESPOS_WIFI_HOLD_CONTINUED, /* keep it; the expiry already runs */
    ESPOS_WIFI_HOLD_ENDED,     /* our own disconnect ended the hold: take the address down */
    ESPOS_WIFI_HOLD_EXPIRED,   /* the hold had run out: take the address down */
} espos_wifi_hold_drop_t;

typedef enum {
    ESPOS_WIFI_HOLD_NONE,    /* nothing was held */
    ESPOS_WIFI_HOLD_RESUME,  /* back on the same network: the address stays, check the lease */
    ESPOS_WIFI_HOLD_RELEASE, /* another network: take the held address down first */
} espos_wifi_hold_assoc_t;

/* A disconnect at `now_ms`. `unrequested` is false for the echo of a
 * disconnect of our own, `has_ip` says whether the station has an address to
 * keep, `ssid` is the network it was on and `hold_s` how long a hold may last
 * (0 = never hold). Once a hold runs, a further drop (a failed attempt)
 * continues it until its deadline, and a disconnect of our own ends it. */
espos_wifi_hold_drop_t espos_wifi_hold_on_drop(espos_wifi_hold_t *h, bool unrequested, bool has_ip,
                                               const char *ssid, uint32_t hold_s, int64_t now_ms);

/* An association to `ssid`. Ends a running hold. */
espos_wifi_hold_assoc_t espos_wifi_hold_on_connected(espos_wifi_hold_t *h, const char *ssid);

/* The expiry timer fired at `now_ms`. Returns 0 when the hold ended now (take
 * the address down), the milliseconds still left when it fired early (arm it
 * again for those), or -1 when nothing is held: a timer of a hold that has
 * already ended. Which hold armed the timer does not matter; the deadline of
 * the one running now decides. */
int64_t espos_wifi_hold_on_timer(espos_wifi_hold_t *h, int64_t now_ms);

/* The station stops. True: a hold was running, and has ended. */
bool espos_wifi_hold_on_stop(espos_wifi_hold_t *h);

#ifdef __cplusplus
}
#endif
