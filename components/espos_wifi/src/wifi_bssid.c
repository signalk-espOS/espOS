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

/* One octet as sscanf's "%2x" read it in earlier releases, so a pin saved
 * then still reads the same: blanks first, then at most two characters of an
 * optional sign and hex digits, where "0x" alone reads as 0 and a minus
 * wraps ("-1" is ff). */
static bool read_octet(const char **sp, uint8_t *out)
{
    const char *s = skip_blank(*sp);
    int width = 2;
    bool neg = false;
    if (*s == '+' || *s == '-') {
        neg = *s == '-';
        s++;
        width--;
    }
    unsigned v = 0;
    if (width == 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    } else {
        int n = 0;
        for (int d; n < width && (d = hex_digit(*s)) >= 0; n++, s++) {
            v = v * 16 + (unsigned)d;
        }
        if (!n) {
            return false;
        }
    }
    *out = (uint8_t)(neg ? 0u - v : v);
    *sp = s;
    return true;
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
        if (!read_octet(&str, &b[i])) {
            return ESPOS_WIFI_BSSID_BAD;
        }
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
