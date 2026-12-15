// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * Back to 5 GHz after a join on 2.4 GHz.
 *
 * The driver applies the 5 GHz preference only when it scans every channel.
 * After that a station stays on the AP it joined until the next drop, so one
 * outage during which only 2.4 GHz answered keeps a device there for days
 * (espos-zigbee-coordinator #49). On a chip with 802.15.4, every 2.4 GHz
 * frame is noise on the Zigbee or Thread channel.
 *
 * The port checks now and then, with a scan of the one channel the 5 GHz AP
 * was last seen on, and moves when it is back. Split out of port_idf.c so the
 * timing and the rule can be host-tested.
 */

#include "wifi_band.h"

#define MAX_FACTOR 8u

uint32_t espos_wifi_band_next_check_s(espos_wifi_band_t *b, uint8_t channel, uint8_t band_pref, bool after_join)
{
    (void)band_pref; /* 0 still prefers the stronger signal, which may be 5 GHz */
    if (!b || b->base_s == 0 || channel == 0 || espos_wifi_band_is_5g(channel)) {
        return 0;
    }
    if (after_join) {
        uint32_t first = ESPOS_WIFI_BAND_FIRST_CHECK_S;
        /* A move that failed waits its full, doubled interval. */
        if (b->interval_s > b->base_s) {
            return b->interval_s;
        }
        return first < b->base_s ? first : b->base_s;
    }
    return b->interval_s ? b->interval_s : b->base_s;
}

bool espos_wifi_band_should_move(int8_t rssi_5g, int8_t rssi_now, uint8_t band_pref)
{
    if (rssi_5g == 0) {
        return false; /* 0 is "no reading", not a strong signal */
    }
    return (int)rssi_5g + (int)band_pref >= (int)rssi_now;
}

void espos_wifi_band_on_move(espos_wifi_band_t *b)
{
    if (b) {
        b->moving = true;
    }
}

void espos_wifi_band_on_join(espos_wifi_band_t *b, uint8_t channel)
{
    if (!b) {
        return;
    }
    uint32_t base = b->base_s;
    uint32_t cur = b->interval_s ? b->interval_s : base;
    if (espos_wifi_band_is_5g(channel)) {
        b->interval_s = base;
    } else if (b->moving) {
        uint64_t next = (uint64_t)cur * 2u;
        uint64_t cap = (uint64_t)base * MAX_FACTOR;
        b->interval_s = (uint32_t)(next < cap ? next : cap);
    }
    b->moving = false;
}
