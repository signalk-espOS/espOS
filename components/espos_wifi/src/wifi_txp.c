// SPDX-FileCopyrightText: 2026 Marcel Verpaalen
// SPDX-License-Identifier: Apache-2.0
/*
 * wifi.tx_power delivery: getting the configured cap into the driver.
 *
 * A change reaches espos_wifi through the config subscriber, which fires on
 * changes only: writing the same value again never comes back. So nothing that
 * stops a value on its way may be final. Two things can:
 *  - the driver refuses it (the radio is mid-start, say): tried again on the
 *    periodic tick, a bounded number of times, after which the port's own
 *    retry at the next radio start or portal change remains;
 *  - the action queue overflows and drops the queued attempt: tried again on
 *    the tick, without a bound, since the driver never saw it.
 * A refusal never turns into "no cap": the request stays as configured, and
 * only a configured 0 lifts the cap.
 *
 * Split out of espos_wifi.c so the rules are host-tested; getting them wrong
 * is a setting that reads 11 dBm while the radio runs at 20.
 */

#include "wifi_txp.h"

#include <stddef.h>

void espos_wifi_txp_init(espos_wifi_txp_t *t, int dbm)
{
    if (!t) {
        return;
    }
    t->dbm = dbm;
    t->owed = true;
    t->queued = false;
    t->refusals = 0;
}

bool espos_wifi_txp_request(espos_wifi_txp_t *t, int dbm)
{
    if (!t || dbm == t->dbm) {
        return false; /* unchanged: delivered, on its way, or being retried */
    }
    t->dbm = dbm;
    t->owed = true;
    t->refusals = 0;
    if (t->queued) {
        return false; /* the queued attempt reads the newest value */
    }
    t->queued = true;
    return true;
}

void espos_wifi_txp_dropped(espos_wifi_txp_t *t)
{
    if (t) {
        t->queued = false; /* still owed: the tick queues it again */
    }
}

int espos_wifi_txp_begin(espos_wifi_txp_t *t)
{
    if (!t) {
        return 0;
    }
    t->queued = false;
    return t->dbm;
}

void espos_wifi_txp_done(espos_wifi_txp_t *t, int dbm, bool ok)
{
    if (!t || dbm != t->dbm) {
        return;
    }
    if (ok) {
        t->owed = false;
        t->refusals = 0;
    } else if (t->refusals < UINT8_MAX) {
        t->refusals++;
    }
}

bool espos_wifi_txp_tick(espos_wifi_txp_t *t)
{
    if (!t || !t->owed || t->queued || t->refusals >= ESPOS_WIFI_TXP_ATTEMPTS) {
        return false;
    }
    t->queued = true;
    return true;
}
