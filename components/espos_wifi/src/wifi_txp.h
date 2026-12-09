// SPDX-FileCopyrightText: 2026 Marcel Verpaalen
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Attempts at one wifi.tx_power value before it is left to the port's own
 * retry at the next radio start or portal change. */
#define ESPOS_WIFI_TXP_ATTEMPTS 3u

/* Delivery of wifi.tx_power to the driver. Not thread-safe: the caller holds
 * its lock around every call. Zero-initialised is "0 dBm, delivered". */
typedef struct {
    int dbm;          /* the value as requested; every attempt applies it */
    bool owed;        /* the driver has not taken the current value yet */
    bool queued;      /* an attempt sits in the caller's action queue */
    uint8_t refusals; /* refusals of the current value */
} espos_wifi_txp_t;

/* Start over with `dbm`, about to be applied directly (not through the queue). */
void espos_wifi_txp_init(espos_wifi_txp_t *t, int dbm);

/* A new value from the config. True: the caller queues an attempt. False: the
 * value is unchanged, or an attempt already queued will pick it up. */
bool espos_wifi_txp_request(espos_wifi_txp_t *t, int dbm);

/* The caller's queue overflowed and dropped the queued attempt. */
void espos_wifi_txp_dropped(espos_wifi_txp_t *t);

/* A queued attempt is about to run: the value to hand to the driver. */
int espos_wifi_txp_begin(espos_wifi_txp_t *t);

/* The driver took (`ok`) or refused `dbm`. A result for a value that was
 * replaced meanwhile changes nothing: the newer value has its own attempt. */
void espos_wifi_txp_done(espos_wifi_txp_t *t, int dbm, bool ok);

/* The periodic tick. True: the caller queues an attempt, because the value was
 * refused (and has attempts left) or its queued attempt was dropped. */
bool espos_wifi_txp_tick(espos_wifi_txp_t *t);

#ifdef __cplusplus
}
#endif
