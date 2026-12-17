// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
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
    uint8_t misses;      /* checks in a row that heard no 5 GHz AP to move to */
} espos_wifi_band_t;

/* Where a check looks for 5 GHz. */
typedef enum {
    ESPOS_WIFI_BAND_SCAN_NONE = 0,  /* nowhere: nothing to look for */
    ESPOS_WIFI_BAND_SCAN_LAST,      /* the channel the station was last on at 5 GHz */
    ESPOS_WIFI_BAND_SCAN_NEIGHBORS, /* the 5 GHz channels of the AP's neighbor report (802.11k) */
    ESPOS_WIFI_BAND_SCAN_ALL,       /* every 5 GHz channel, once the remembered one stayed empty */
} espos_wifi_band_scope_t;

/* This many checks in a row that heard no 5 GHz AP to move to, and the next
 * one scans all of 5 GHz: an AP that chooses its own channel moves without
 * saying so, and a neighbor report may name only the other APs. */
/* Most 5 GHz channels a neighbor report may name and still be scanned. */
#define ESPOS_WIFI_BAND_NEIGHBORS_MAX     4u
#define ESPOS_WIFI_BAND_MISSES_BEFORE_ALL 2u

/* IDF's 5 GHz scan bitmap (wifi_scan_channel_bitmap_t.ghz_5_channels): bit 1
 * is channel 36, bit 28 channel 177; bit 0 would skip the band. */
#define ESPOS_WIFI_BAND_5G_ALL 0x1ffffffeu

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
/* The station joined another network than before: misses counted against the
 * old network's 5 GHz APs say nothing about the new one's. */
void espos_wifi_band_on_new_network(espos_wifi_band_t *b);

/* What a network's misses are counted on: its SSID and password together.
 * A new password under the same SSID is a new saved connection, and must not
 * spend the full scan its predecessor earned. NULL reads as "". */
uint32_t espos_wifi_band_net_key(const char *ssid, const char *psk);

/* The bit of a 5 GHz channel in IDF's scan bitmap, 0 for a channel it has
 * none for (2.4 GHz, 6 GHz numbers outside the 5 GHz raster). */
uint32_t espos_wifi_band_5g_bit(uint8_t channel);

/* The channel of a bitmap's lowest set bit, 0 when none is set. */
uint8_t espos_wifi_band_5g_first(uint32_t bitmap);

/* The 5 GHz channels a neighbor report names, as a scan bitmap. `rep` is the
 * report as IDF hands it over (WIFI_EVENT_STA_NEIGHBOR_REP): a dialog token,
 * then Neighbor Report elements. BSSs whose operating class is 6 GHz, and
 * elements cut short, are skipped. */
uint32_t espos_wifi_band_neighbors_5g(const uint8_t *rep, size_t len);

/* Where the next check looks: all of 5 GHz once
 * ESPOS_WIFI_BAND_MISSES_BEFORE_ALL checks in a row heard nothing to move
 * to, else the neighbor report's channels when it names any (`neighbors`, a
 * bitmap), else the remembered channel (`have_last`). NONE without misses,
 * a report or a remembered channel. */
espos_wifi_band_scope_t espos_wifi_band_scope(const espos_wifi_band_t *b, bool have_last, uint32_t neighbors);

/* The scan of a check of `scope` started. A scan of all of 5 GHz clears the
 * misses here, not at its result: one whose result is lost is not run again
 * at the next check, and one that never started is. */
/* The scope for a network without a password: only the remembered channel.
 * Nothing tells one open network from another of the same name, so a check
 * must not look for one beyond where this network's AP was seen. */
espos_wifi_band_scope_t espos_wifi_band_scope_open(espos_wifi_band_scope_t scope, bool have_last);
void espos_wifi_band_on_scan_start(espos_wifi_band_t *b, espos_wifi_band_scope_t scope);

/* A check heard a 5 GHz AP of the network within the preference (`movable`)
 * or not: nothing, or only APs too weak to move to. */
void espos_wifi_band_on_scan(espos_wifi_band_t *b, espos_wifi_band_scope_t scope, bool movable);

#ifdef __cplusplus
}
#endif
