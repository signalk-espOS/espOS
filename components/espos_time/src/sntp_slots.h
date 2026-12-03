/*
 * SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * How lwIP's SNTP server slots are laid out: the lease servers, then the
 * configured names, then nothing. Pure C over a model of the slots, so the
 * host test can drive it; port_idf.c reads lwIP's slots into the model and
 * writes back only the slots that differ.
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* One slot as the layout sees it. `name` set: a configured server, compared
 * by pointer (the names live in static buffers). `name` NULL and `addr` not 0:
 * a lease server (IPv4, network byte order). `other`: anything the model
 * cannot express, such as an IPv6 address, which every layout overwrites. */
typedef struct {
    const char *name;
    uint32_t addr;
    bool other;
} espos_time_slot_t;

/** Whether writing `want` over `have` would change the slot. */
bool espos_time_slot_differs(const espos_time_slot_t *have, const espos_time_slot_t *want);

/**
 * Lays out `n_slots` slots into `out` and returns how many of the `n_names`
 * configured names fit.
 *
 * `ack` is a DHCP acknowledgement's NTP servers, or NULL when the client is
 * being armed and no acknowledgement is at hand. Addresses an NTP request
 * cannot reach (0.0.0.0/8, loopback, multicast and above) and repeats are
 * dropped, the rest keep their order. An acknowledgement with no usable
 * server keeps the lease servers already in front of the first name in `cur`,
 * as lwIP does; so does arming. With `from_dhcp` off no lease server is
 * placed at all.
 */
size_t espos_time_slots_layout(const espos_time_slot_t *cur, size_t n_slots, const uint32_t *ack, size_t n_ack,
                               bool from_dhcp, const char *const *names, size_t n_names, espos_time_slot_t *out);
