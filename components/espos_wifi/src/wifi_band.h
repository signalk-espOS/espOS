// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* The way back to 5 GHz after a join on 2.4 GHz (wifi_band.c). Zero-
 * initialised is "nothing pending, base interval". Used on the default event
 * loop only. */
typedef struct {
    uint32_t base_s;     /* CONFIG_ESPOS_WIFI_BAND_RETURN_S, 0 = off */
    uint32_t interval_s; /* the wait before the next check; 0 = base_s */
    bool moving;         /* the station left 2.4 GHz for the 5 GHz AP and has not joined since */
} espos_wifi_band_t;

/* The first check comes this soon after a join on 2.4 GHz: an access point
 * that restarted often brings 2.4 GHz up before 5 GHz, and the check is
 * also the log line that says what 5 GHz looked like right after the join. */
#define ESPOS_WIFI_BAND_FIRST_CHECK_S 30u

static inline bool espos_wifi_band_is_5g(uint8_t channel)
{
    return channel > 14;
}

/* Seconds until the next check, after a join on `channel` or after a check
 * that stayed (`after_join` false). 0: no check, because the station is not
 * on 2.4 GHz or the feature is off. A preference of 0 still checks: it takes
 * the stronger signal, which may be on 5 GHz. */
uint32_t espos_wifi_band_next_check_s(espos_wifi_band_t *b, uint8_t channel, uint8_t band_pref, bool after_join);

/* Move to the 5 GHz AP that a check found with `rssi_5g` while the station
 * hears its own AP at `rssi_now`? The rule the driver applies when it scans
 * every channel: 5 GHz wins while it is at most `band_pref` dB weaker. */
bool espos_wifi_band_should_move(int8_t rssi_5g, int8_t rssi_now, uint8_t band_pref);

/* The station leaves 2.4 GHz for the 5 GHz AP. */
void espos_wifi_band_on_move(espos_wifi_band_t *b);

/* An association on `channel`. A move that ends on 2.4 GHz again doubles the
 * wait, up to 8 times the base, so an AP that answers a scan but will not
 * take the station is not retried every few minutes; one that ends on 5 GHz
 * resets it. */
void espos_wifi_band_on_join(espos_wifi_band_t *b, uint8_t channel);

#ifdef __cplusplus
}
#endif
