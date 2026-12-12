// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define ESPOS_WIFI_LAST_AP_MAGIC    0x57494642u /* "WIFB" */
#define ESPOS_WIFI_LAST_AP_SSID_MAX 33

/* The AP a device last associated with. Lives in RTC memory in the IDF port, so
 * every field has to be treated as untrusted until the checksum says otherwise. */
typedef struct {
    uint32_t magic;
    char ssid[ESPOS_WIFI_LAST_AP_SSID_MAX];
    uint8_t bssid[6];
    uint8_t channel;
    /* The 5 GHz preference the AP was chosen under; a record from another
     * preference would keep the old band past the change, OTA included. */
    uint8_t band_pref;
    uint32_t check;
} espos_wifi_last_ap_t;

uint32_t espos_wifi_last_ap_check(const char *ssid, const uint8_t *bssid, uint8_t channel,
                                  uint8_t band_pref);

/* May this record be used to skip the channel scan for `ssid`? */
bool espos_wifi_last_ap_usable(const espos_wifi_last_ap_t *rec, const char *ssid,
                               uint8_t attempts_left, bool operator_pinned, uint8_t band_pref);

void espos_wifi_last_ap_store(espos_wifi_last_ap_t *rec, const char *ssid,
                              const uint8_t *bssid, uint8_t channel, uint8_t band_pref);

/* An attempt that went straight to the remembered AP (`was_fast`) failed with
 * `reason`. True: it gives its attempt back to the budget. Only while the
 * station's address is kept through a drop (`holding`), and only when the
 * driver found the AP: it is there, the hold lasts only until its deadline,
 * and a full scan can take longer than that (espOS #413). An attempt that did
 * not find the AP stays spent, as at any other time: the AP may have gone,
 * and the budget running out is what leads to the full scan that finds
 * another one. */
bool espos_wifi_last_ap_refund(int reason, bool was_fast, bool holding);

#ifdef __cplusplus
}
#endif
