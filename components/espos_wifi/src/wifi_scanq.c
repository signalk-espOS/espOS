// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * Whose scan a SCAN_DONE reports.
 *
 * The event says nothing about the scan it ends, but the driver reports
 * every scan esp_wifi_scan_start() started, in the order they started: a
 * scan another overrides reports too (IDF's Wi-Fi driver guide,
 * WIFI_EVENT_SCAN_DONE). So the port queues the owner of each scan as it
 * starts and gives each SCAN_DONE to the oldest. A flag per owner cannot do
 * that once a late result of one meets a scan of the other.
 *
 * Should a SCAN_DONE be lost after all, its entry would take the next scan's
 * result; so each entry counts as lost once owed longer than its lost_ms,
 * which the port sets just below the time after which espos_wifi stops
 * waiting for that scan and lets the other owner scan. The event cannot say
 * whether such a scan's result is lost or only late. If late, it takes the
 * next owner's place and each later result goes one scan early; the last one
 * then comes with nothing owed, and espos_wifi_scanq_late() gives it to the
 * owner whose own it is, so that owner ends with its own survey.
 */

#include "wifi_scanq.h"

#include <string.h>

void espos_wifi_scanq_reset(espos_wifi_scanq_t *q)
{
    memset(q, 0, sizeof(*q));
}

static void drop(espos_wifi_scanq_t *q, uint8_t i)
{
    memmove(&q->e[i], &q->e[i + 1], (size_t)(q->n - i - 1) * sizeof(q->e[0]));
    q->n--;
}

static void forget_credit(espos_wifi_scanq_t *q, uint8_t i)
{
    memmove(&q->credit_until[i], &q->credit_until[i + 1], (size_t)(q->dropped - i - 1) * sizeof(q->credit_until[0]));
    memmove(&q->credit_moved[i], &q->credit_moved[i + 1], (size_t)(q->dropped - i - 1) * sizeof(q->credit_moved[0]));
    q->dropped--;
}

static void note_dropped(espos_wifi_scanq_t *q, const espos_wifi_scanq_entry_t *e, uint32_t now_ms)
{
    if (q->dropped == ESPOS_WIFI_SCANQ_LEN) {
        forget_credit(q, 0);
    }
    q->credit_moved[q->dropped] = false;
    q->credit_until[q->dropped++] = now_ms + e->lost_ms;
}

static void expire(espos_wifi_scanq_t *q, uint32_t now_ms)
{
    for (uint8_t i = 0; i < q->n;) {
        if (now_ms - q->e[i].ms >= q->e[i].lost_ms) {
            note_dropped(q, &q->e[i], now_ms);
            drop(q, i);
        } else {
            i++;
        }
    }
}

void espos_wifi_scanq_push(espos_wifi_scanq_t *q, espos_wifi_scan_owner_t owner, uint32_t tag, uint32_t now_ms,
                           uint32_t lost_ms)
{
    expire(q, now_ms);
    if (q->n == ESPOS_WIFI_SCANQ_LEN) {
        note_dropped(q, &q->e[0], now_ms);
        drop(q, 0);
    }
    q->e[q->n++] = (espos_wifi_scanq_entry_t) { .owner = (uint8_t)owner, .tag = tag, .ms = now_ms, .lost_ms = lost_ms };
}

void espos_wifi_scanq_unpush(espos_wifi_scanq_t *q)
{
    if (q->n) {
        q->n--;
    }
}

espos_wifi_scan_owner_t espos_wifi_scanq_pop(espos_wifi_scanq_t *q, uint32_t *tag)
{
    if (!q->n) {
        return ESPOS_WIFI_SCAN_NONE;
    }
    espos_wifi_scan_owner_t owner = (espos_wifi_scan_owner_t)q->e[0].owner;
    if (tag) {
        *tag = q->e[0].tag;
    }
    q->last_owner = q->e[0].owner;
    q->last_tag = q->e[0].tag;
    q->last_ms = q->e[0].ms;
    q->last_lost_ms = q->e[0].lost_ms;
    uint32_t start = q->e[0].ms, own_end = start + q->e[0].lost_ms;
    for (uint8_t i = 0; i < q->dropped;) {
        if ((int32_t)(start - q->credit_until[i]) >= 0) {
            forget_credit(q, i); /* lost before this scan began: not what ends it */
            continue;
        }
        if (!q->credit_moved[i]) {
            q->credit_moved[i] = true;
            if ((int32_t)(own_end - q->credit_until[i]) > 0) {
                q->credit_until[i] = own_end;
            }
        }
        i++;
    }
    drop(q, 0);
    return owner;
}

espos_wifi_scan_owner_t espos_wifi_scanq_late(espos_wifi_scanq_t *q, uint32_t *tag, uint32_t now_ms)
{
    if (q->n || !q->dropped || q->last_owner == ESPOS_WIFI_SCAN_NONE) {
        return ESPOS_WIFI_SCAN_NONE;
    }
    /* The owner's own result comes within its own scan's time: past it, a
     * SCAN_DONE with nothing owed is nobody's. */
    if (now_ms - q->last_ms >= q->last_lost_ms) {
        q->dropped = 0;
        return ESPOS_WIFI_SCAN_NONE;
    }
    /* A dropped entry whose result has not come within its own time again
     * was lost after all, and gives nobody a credit. */
    for (uint8_t i = 0; i < q->dropped;) {
        if ((int32_t)(now_ms - q->credit_until[i]) >= 0) {
            forget_credit(q, i);
        } else {
            i++;
        }
    }
    if (!q->dropped) {
        return ESPOS_WIFI_SCAN_NONE;
    }
    forget_credit(q, 0);
    if (tag) {
        *tag = q->last_tag;
    }
    return (espos_wifi_scan_owner_t)q->last_owner;
}

bool espos_wifi_scanq_has(const espos_wifi_scanq_t *q, espos_wifi_scan_owner_t owner, uint32_t now_ms)
{
    for (uint8_t i = 0; i < q->n; i++) {
        if (q->e[i].owner == owner && now_ms - q->e[i].ms < q->e[i].lost_ms) {
            return true;
        }
    }
    return false;
}
