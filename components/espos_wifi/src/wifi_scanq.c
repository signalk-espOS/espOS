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
 */

#include "wifi_scanq.h"

#include <string.h>

void espos_wifi_scanq_reset(espos_wifi_scanq_t *q)
{
    memset(q, 0, sizeof(*q));
}

static void drop_head(espos_wifi_scanq_t *q)
{
    q->head = (uint8_t)((q->head + 1) % ESPOS_WIFI_SCANQ_LEN);
    q->n--;
}

void espos_wifi_scanq_push(espos_wifi_scanq_t *q, espos_wifi_scan_owner_t owner, uint32_t now_ms)
{
    while (q->n && now_ms - q->ms[q->head] >= ESPOS_WIFI_SCANQ_LOST_MS) {
        drop_head(q);
    }
    if (q->n == ESPOS_WIFI_SCANQ_LEN) {
        drop_head(q);
    }
    uint8_t i = (uint8_t)((q->head + q->n) % ESPOS_WIFI_SCANQ_LEN);
    q->owner[i] = (uint8_t)owner;
    q->ms[i] = now_ms;
    q->n++;
}

void espos_wifi_scanq_unpush(espos_wifi_scanq_t *q)
{
    if (q->n) {
        q->n--;
    }
}

espos_wifi_scan_owner_t espos_wifi_scanq_pop(espos_wifi_scanq_t *q)
{
    if (!q->n) {
        return ESPOS_WIFI_SCAN_NONE;
    }
    espos_wifi_scan_owner_t owner = (espos_wifi_scan_owner_t)q->owner[q->head];
    drop_head(q);
    return owner;
}
