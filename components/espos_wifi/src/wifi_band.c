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
 * The port checks now and then and moves when 5 GHz is back. It scans the
 * channels the AP's neighbor report (802.11k) names, or without one the
 * channel the 5 GHz AP was last seen on. An AP that chooses its own channel
 * may have moved since (espOS #424), so once two checks in a row heard
 * nothing to move to, a check scans all of 5 GHz. Split out of port_idf.c so the timing, the
 * rule and the report parsing can be host-tested.
 */

#include "wifi_band.h"

#define MAX_FACTOR 8u

/* Neighbor Report element (IEEE 802.11-2020 9.4.2.36): BSSID, BSSID
 * information, operating class, channel, PHY type, then subelements. */
#define EID_NEIGHBOR_REPORT 52u
#define NR_MIN_LEN          13u
#define NR_OP_CLASS         10u
#define NR_CHANNEL          11u

/* IDF's wifi_5g_channel_bit_t, bit 1 onwards. */
static const uint8_t s_5g_channels[] = { 36, 40, 44, 48, 52, 56, 60, 64, 100, 104, 108, 112, 116, 120,
                                         124, 128, 132, 136, 140, 144, 149, 153, 157, 161, 165, 169, 173, 177 };

uint32_t espos_wifi_band_5g_bit(uint8_t channel)
{
    for (size_t i = 0; i < sizeof(s_5g_channels); i++) {
        if (s_5g_channels[i] == channel) {
            return 1u << (i + 1);
        }
    }
    return 0;
}

uint8_t espos_wifi_band_5g_first(uint32_t bitmap)
{
    for (size_t i = 0; i < sizeof(s_5g_channels); i++) {
        if (bitmap & (1u << (i + 1))) {
            return s_5g_channels[i];
        }
    }
    return 0;
}

/* Global operating classes 131-137 are 6 GHz, where channel numbers start
 * again at 1 and overlap the 5 GHz ones. */
static bool op_class_6g(uint8_t op_class)
{
    return op_class >= 131 && op_class <= 137;
}

uint32_t espos_wifi_band_neighbors_5g(const uint8_t *rep, size_t len)
{
    uint32_t bits = 0;
    if (!rep || len < 1) {
        return 0;
    }
    size_t i = 1; /* the dialog token */
    while (i + 2 <= len) {
        uint8_t id = rep[i];
        size_t elen = rep[i + 1];
        const uint8_t *body = &rep[i + 2];
        if (i + 2 + elen > len) {
            break; /* cut short: what came before still counts */
        }
        if (id == EID_NEIGHBOR_REPORT && elen >= NR_MIN_LEN && !op_class_6g(body[NR_OP_CLASS]) &&
            espos_wifi_band_is_5g(body[NR_CHANNEL])) {
            bits |= espos_wifi_band_5g_bit(body[NR_CHANNEL]);
        }
        i += 2 + elen;
    }
    return bits;
}

espos_wifi_band_scope_t espos_wifi_band_scope(const espos_wifi_band_t *b, bool have_last, uint32_t neighbors)
{
    if (!b) {
        return ESPOS_WIFI_BAND_SCAN_NONE;
    }
    /* Misses come only from checks that had somewhere to look, so they
     * stand for a 5 GHz network once seen or named, even when this check
     * has neither. */
    if (b->misses >= ESPOS_WIFI_BAND_MISSES_BEFORE_ALL) {
        return ESPOS_WIFI_BAND_SCAN_ALL;
    }
    /* A report naming more channels than a real neighborhood has would buy
     * band-wide radio time without the misses that earn it. */
    uint32_t named = neighbors & ESPOS_WIFI_BAND_5G_ALL;
    if (named && (unsigned)__builtin_popcount(named) <= ESPOS_WIFI_BAND_NEIGHBORS_MAX) {
        return ESPOS_WIFI_BAND_SCAN_NEIGHBORS;
    }
    /* Without a 5 GHz AP seen since power-on or named by the AP, all of
     * 5 GHz is not worth its 3 s of radio: the network may have none. */
    return have_last ? ESPOS_WIFI_BAND_SCAN_LAST : ESPOS_WIFI_BAND_SCAN_NONE;
}

espos_wifi_band_scope_t espos_wifi_band_scope_open(espos_wifi_band_scope_t scope, bool have_last)
{
    if (scope == ESPOS_WIFI_BAND_SCAN_NEIGHBORS || scope == ESPOS_WIFI_BAND_SCAN_ALL) {
        return have_last ? ESPOS_WIFI_BAND_SCAN_LAST : ESPOS_WIFI_BAND_SCAN_NONE;
    }
    return scope;
}

void espos_wifi_band_on_scan_start(espos_wifi_band_t *b, espos_wifi_band_scope_t scope)
{
    if (b && scope == ESPOS_WIFI_BAND_SCAN_ALL) {
        /* Back to the cheap scan after this one, and all again only after
         * two more misses, so a network without 5 GHz in reach pays rarely. */
        b->misses = 0;
    }
}

void espos_wifi_band_on_scan(espos_wifi_band_t *b, espos_wifi_band_scope_t scope, bool movable)
{
    if (!b || scope == ESPOS_WIFI_BAND_SCAN_ALL || scope == ESPOS_WIFI_BAND_SCAN_NONE) {
        return;
    }
    /* Only an AP to move to counts as found: a far one that a report names,
     * or that took the old channel, says nothing about where the station's
     * own AP went. */
    if (movable) {
        b->misses = 0;
    } else if (b->misses < UINT8_MAX) {
        b->misses++;
    }
}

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

void espos_wifi_band_on_new_network(espos_wifi_band_t *b)
{
    if (b) {
        b->misses = 0;
    }
}

static uint32_t fnv1a(uint32_t h, const char *s)
{
    for (; s && *s; s++) {
        h = (h ^ (uint8_t)*s) * 16777619u;
    }
    return h;
}

uint32_t espos_wifi_band_net_key(const char *ssid, const char *psk)
{
    /* Hashing the NUL between the two keeps "ab"+"c" apart from "a"+"bc". */
    uint32_t h = fnv1a(2166136261u, ssid) * 16777619u;
    return fnv1a(h, psk);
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
        b->misses = 0; /* the remembered channel is this one now */
    } else if (b->moving) {
        uint64_t next = (uint64_t)cur * 2u;
        uint64_t cap = (uint64_t)base * MAX_FACTOR;
        b->interval_s = (uint32_t)(next < cap ? next : cap);
    }
    b->moving = false;
}
