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
 * waiting for that scan and lets the other owner scan.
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

static void expire(espos_wifi_scanq_t *q, uint32_t now_ms)
{
    for (uint8_t i = 0; i < q->n;) {
        if (now_ms - q->e[i].ms >= q->e[i].lost_ms) {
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
    drop(q, 0);
    return owner;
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
