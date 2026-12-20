// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#include "wifi_bssid.h"

#include <ctype.h>
#include <stdbool.h>

static int hex_digit(char ch)
{
    if (ch >= '0' && ch <= '9') {
        return ch - '0';
    }
    if (ch >= 'a' && ch <= 'f') {
        return ch - 'a' + 10;
    }
    if (ch >= 'A' && ch <= 'F') {
        return ch - 'A' + 10;
    }
    return -1;
}

static const char *skip_blank(const char *s)
{
    while (*s && isspace((unsigned char)*s)) {
        s++;
    }
    return s;
}

espos_wifi_bssid_parse_t espos_wifi_parse_bssid(const char *str, uint8_t out[6])
{
    if (!str) {
        return ESPOS_WIFI_BSSID_NONE;
    }
    str = skip_blank(str);
    if (!*str) {
        return ESPOS_WIFI_BSSID_NONE;
    }
    uint8_t b[6];
    for (int i = 0; i < 6; i++) {
        if (i && *str++ != ':') {
            return ESPOS_WIFI_BSSID_BAD;
        }
        str = skip_blank(str); /* sscanf's %x did too: "aa: bb" was a pin */
        int v = hex_digit(*str);
        if (v < 0) {
            return ESPOS_WIFI_BSSID_BAD;
        }
        str++;
        int d = hex_digit(*str);
        if (d >= 0) {
            v = v * 16 + d;
            str++;
        }
        b[i] = (uint8_t)v;
    }
    /* Text after the sixth octet is ignored, as the sscanf() reading of
     * earlier releases did: a pin saved then ("aa:bb:cc:dd:ee:ff:00") keeps
     * the device on the AP it joined, rather than leaving it without WiFi
     * after an update, unable to confirm the new image. */
    for (int i = 0; i < 6; i++) {
        out[i] = b[i];
    }
    return ESPOS_WIFI_BSSID_OK;
}
