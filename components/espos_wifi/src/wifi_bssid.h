// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    ESPOS_WIFI_BSSID_NONE, /* empty or blank: no pin */
    ESPOS_WIFI_BSSID_OK,   /* out holds the pin */
    ESPOS_WIFI_BSSID_BAD,  /* text that is no pin: the slot must not be tried unpinned */
} espos_wifi_bssid_parse_t;

/* A pin as the config holds it: six colon-separated octets of one or two hex
 * digits, either case, each after optional blanks. Stored pins are read as
 * the sscanf("%2x:...") of earlier releases read them (a sign may take a
 * digit's place, text after the sixth octet is ignored), so a pin saved then
 * keeps working. The web UI reads a stored pin by the same rule
 * (ui/src/pin.ts) and saves a typed one only in the plain form. */
espos_wifi_bssid_parse_t espos_wifi_parse_bssid(const char *str, uint8_t out[6]);

#ifdef __cplusplus
}
#endif
