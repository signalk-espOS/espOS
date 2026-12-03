/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 */
#include "sntp_slots.h"

/* Whether an NTP request can reach it: not 0.0.0.0/8 (0.0.0.0 shows up in
 * option-42 lists), not loopback, not multicast, reserved or broadcast. Each
 * of those would cost lwIP a full retry timeout in front of the names. */
static bool usable(uint32_t addr)
{
    uint8_t first = ((const uint8_t *)&addr)[0]; /* network byte order */
    return first != 0 && first != 127 && first < 224;
}

static bool placed_already(const espos_time_slot_t *out, size_t k, uint32_t addr)
{
    for (size_t i = 0; i < k; i++) {
        if (out[i].addr == addr) {
            return true;
        }
    }
    return false;
}

bool espos_time_slot_differs(const espos_time_slot_t *have, const espos_time_slot_t *want)
{
    if (have->other || want->other) {
        return true;
    }
    if (have->name || want->name) {
        return have->name != want->name;
    }
    return have->addr != want->addr;
}

size_t espos_time_slots_layout(const espos_time_slot_t *cur, size_t n_slots, const uint32_t *ack, size_t n_ack,
                               bool from_dhcp, const char *const *names, size_t n_names, espos_time_slot_t *out)
{
    size_t k = 0;
    if (from_dhcp && ack) {
        for (size_t i = 0; i < n_ack && k < n_slots; i++) {
            if (usable(ack[i]) && !placed_already(out, k, ack[i])) {
                out[k++] = (espos_time_slot_t) { .addr = ack[i] };
            }
        }
    }
    /* No usable server in hand: the address-only slots in front of the first
     * name are the last lease's servers. Empty or unusable ones among them
     * are lwIP's own layout of an earlier ACK, from before the client was
     * armed. A named slot only ever holds its own lookup's address, which the
     * model does not carry, so the scan stops there. */
    if (from_dhcp && k == 0) {
        for (size_t i = 0; i < n_slots && !cur[i].other && !cur[i].name; i++) {
            if (usable(cur[i].addr) && !placed_already(out, k, cur[i].addr)) {
                out[k++] = (espos_time_slot_t) { .addr = cur[i].addr };
            }
        }
    }
    size_t placed = 0;
    for (size_t i = k; i < n_slots; i++) {
        if (placed < n_names) {
            out[i] = (espos_time_slot_t) { .name = names[placed++] };
        } else {
            out[i] = (espos_time_slot_t) { 0 };
        }
    }
    return placed;
}
