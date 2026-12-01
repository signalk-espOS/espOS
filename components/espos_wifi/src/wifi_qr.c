/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The WIFI: text a phone camera reads as "join this network". The format is
 * the one the ZXing project defined and both phone platforms follow:
 * WIFI:T:<auth>;S:<ssid>;P:<password>;; with \ ; , : and " escaped by a
 * backslash. Pure string work, so the host test runs it as it is.
 */
#include <ctype.h>
#include <stdio.h>
#include <string.h>

#include "espos_wifi.h"

typedef struct {
    char *out;
    size_t len;
    size_t pos;
    bool overflow;
} sink_t;

static void put(sink_t *k, char c)
{
    if (k->pos + 1 >= k->len) {
        k->overflow = true;
        return;
    }
    k->out[k->pos++] = c;
}

static void put_str(sink_t *k, const char *str)
{
    while (*str) {
        put(k, *str++);
    }
}

static void put_escaped(sink_t *k, const char *str)
{
    while (*str) {
        if (strchr("\\;,:\"", *str)) {
            put(k, '\\');
        }
        put(k, *str++);
    }
}

static bool all_hex(const char *str)
{
    for (; *str; str++) {
        if (!isxdigit((unsigned char)*str)) {
            return false;
        }
    }
    return true;
}

esp_err_t espos_wifi_qr_payload(const char *ssid, const char *psk, char *out, size_t out_len)
{
    if (!ssid || !ssid[0] || strlen(ssid) > 32 || !out || out_len == 0) {
        return ESP_ERR_INVALID_ARG;
    }
    const bool open = !psk || !psk[0];
    if (!open && (strlen(psk) < 8 || strlen(psk) > 64 || (strlen(psk) == 64 && !all_hex(psk)))) {
        /* The radio refuses such a password (64 characters is the raw key in
         * hex, not a passphrase), so a code carrying one would only fail on
         * the phone. */
        return ESP_ERR_INVALID_ARG;
    }
    sink_t k = { .out = out, .len = out_len };
    put_str(&k, open ? "WIFI:T:nopass;S:" : "WIFI:T:WPA;S:");
    /* The format reads an all-hex name as the SSID's bytes ("4142" is "AB"),
     * so such a name goes in quotes, which the format strips again. */
    const bool quote = all_hex(ssid);
    if (quote) {
        put(&k, '"');
    }
    put_escaped(&k, ssid);
    if (quote) {
        put(&k, '"');
    }
    if (!open) {
        put_str(&k, ";P:");
        put_escaped(&k, psk);
    }
    put_str(&k, ";;");
    out[k.pos] = '\0';
    if (k.overflow) {
        out[0] = '\0';
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}
