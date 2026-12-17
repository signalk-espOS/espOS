/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * espos_wifi_band_neighbors_5g() -- an 802.11k neighbor report.
 *
 * The access point the station is associated with answers a neighbor report
 * request with an action frame; IDF hands its body to the
 * WIFI_EVENT_STA_NEIGHBOR_REP handler in port_idf.c, which passes it here
 * unchanged. Every byte is the AP's: a rogue or broken one picks the element
 * lengths, so the walk over them is the part to get wrong.
 *
 * wifi_band.c includes only its own header and the C library, so it builds
 * with the host compiler like the other harnesses.
 */
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include "wifi_band.h"

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size)
{
    /* A report fits one action frame; more says nothing new. */
    if (size > 2048) {
        size = 2048;
    }
    /* A heap copy of exactly `size` bytes, so reading one past the end is a
     * report rather than a read of the fuzzer's own buffer slack. */
    uint8_t *rep = (uint8_t *)malloc(size ? size : 1);
    if (!rep) {
        return 0;
    }
    memcpy(rep, data, size);

    uint32_t bits = espos_wifi_band_neighbors_5g(size ? rep : NULL, size);

    /* Only 5 GHz scan bits, never bit 0, which would make the scan skip the
     * band (and the 2.4 GHz bits do not exist in this bitmap). */
    if (bits & ~ESPOS_WIFI_BAND_5G_ALL) {
        abort();
    }
    /* Each bit names a 5 GHz channel the bitmap can say. */
    for (uint32_t rest = bits; rest;) {
        uint8_t ch = espos_wifi_band_5g_first(rest);
        uint32_t bit = espos_wifi_band_5g_bit(ch);
        if (!espos_wifi_band_is_5g(ch) || !bit || !(rest & bit)) {
            abort();
        }
        rest &= ~bit;
    }
    /* A report cut short keeps what came before the cut: a prefix can name
     * only channels the whole report names. */
    for (size_t cut = 0; cut <= size; cut += (size > 64 ? size / 32 : 1)) {
        uint32_t part = espos_wifi_band_neighbors_5g(cut ? rep : NULL, cut);
        if (part & ~bits) {
            abort();
        }
    }
    /* The scope rule takes whatever the parser returned. */
    espos_wifi_band_t b = { .base_s = 300 };
    espos_wifi_band_scope_t s = espos_wifi_band_scope(&b, false, bits);
    if (s != ESPOS_WIFI_BAND_SCAN_NONE && s != ESPOS_WIFI_BAND_SCAN_NEIGHBORS) {
        abort();
    }

    free(rep);
    return 0;
}
