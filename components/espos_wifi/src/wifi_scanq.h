// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Who started each scan still owed a SCAN_DONE (wifi_scanq.c). Pure, not
 * thread-safe: the port holds a lock around every call. */

typedef enum {
    ESPOS_WIFI_SCAN_NONE = 0, /* no scan owed: one nobody here started */
    ESPOS_WIFI_SCAN_WEB,      /* espos_wifi_scan_start(), for the web UI */
    ESPOS_WIFI_SCAN_BAND,     /* the 5 GHz check's one-channel scan */
} espos_wifi_scan_owner_t;

#define ESPOS_WIFI_SCANQ_LEN 4

/* A band scan still marked running this long after it started has lost its
 * result: espos_wifi lets the web UI's scan and the next check go ahead.
 * Well above the scan of all of 5 GHz the check falls back to: about 25
 * channels at 100-120 ms plus the returns to the home channel between them,
 * stretched by the radio time 802.15.4 or Bluetooth take meanwhile. One
 * window for every scope: a one-channel scan whose result is lost holds the
 * web UI's scan back this long too, which is rare enough not to need its own
 * bound. */
#define ESPOS_WIFI_BAND_SCAN_STALE_MS 16000u
/* The same for a scan of the web UI's: well above a full dual-band scan
 * (about 8 s with DFS channels scanned passively, longer while the station
 * connects). */
#define ESPOS_WIFI_SCAN_STALE_MS 30000u
/* The port's lost_ms for each: a second below, so that by the time
 * espos_wifi lets the other owner scan, that scan gets its own result. The
 * margin covers the two layers' clocks. */
#define ESPOS_WIFI_SCANQ_BAND_LOST_MS (ESPOS_WIFI_BAND_SCAN_STALE_MS - 1000u)
#define ESPOS_WIFI_SCANQ_WEB_LOST_MS  (ESPOS_WIFI_SCAN_STALE_MS - 1000u)

typedef struct {
    uint8_t owner;
    uint32_t tag;     /* the owner's, handed back by pop */
    uint32_t ms;      /* when it started */
    uint32_t lost_ms; /* owed this long, its SCAN_DONE counts as lost */
} espos_wifi_scanq_entry_t;

typedef struct {
    espos_wifi_scanq_entry_t e[ESPOS_WIFI_SCANQ_LEN]; /* oldest first */
    uint8_t n;
    /* Entries dropped while still owed whose SCAN_DONE may yet come: each one
     * that does takes the next owner's place, so every owner after it got its
     * predecessor's result (espos_wifi_scanq_late). */
    uint8_t dropped;
    /* Per dropped entry, oldest first: until when its result may still come,
     * its lost_ms again from when it was written off. The first pop after
     * the drop moves it out to the end of the popped scan's own time: if
     * that pop was the late result, the popped scan's own comes within it. */
    uint32_t credit_until[ESPOS_WIFI_SCANQ_LEN];
    bool credit_moved[ESPOS_WIFI_SCANQ_LEN];
    uint8_t last_owner; /* the owner pop handed the last SCAN_DONE to, its tag, */
    uint32_t last_tag;
    uint32_t last_ms;      /* when that entry was pushed, */
    uint32_t last_lost_ms; /* and how long its own result may take */
} espos_wifi_scanq_t;

/* All owed scans forgotten: the driver was stopped, which reports none. */
void espos_wifi_scanq_reset(espos_wifi_scanq_t *q);
/* A scan is about to start. Entries owed past their lost_ms go first, then
 * the oldest if the queue is still full. */
void espos_wifi_scanq_push(espos_wifi_scanq_t *q, espos_wifi_scan_owner_t owner, uint32_t tag, uint32_t now_ms,
                           uint32_t lost_ms);
/* The scan just pushed did not start: take it back. */
void espos_wifi_scanq_unpush(espos_wifi_scanq_t *q);
/* A SCAN_DONE came: whose scan it reports (and its tag), or
 * ESPOS_WIFI_SCAN_NONE. Only a push expires entries: a result that comes
 * while no other scan started is its scan's, however late. */
espos_wifi_scan_owner_t espos_wifi_scanq_pop(espos_wifi_scanq_t *q, uint32_t *tag);
/* A SCAN_DONE came with no scan owed (pop gave ESPOS_WIFI_SCAN_NONE). When
 * an entry was dropped as lost and its result came after all, the results
 * since have each gone to the scan before theirs: this one is the latest
 * owner's own. Gives that owner (and its tag) once per dropped entry, while
 * that owner's scan is younger than its lost_ms and the dropped entry's own
 * time is not up, else ESPOS_WIFI_SCAN_NONE. A dropped entry whose time is
 * up counts as lost and is forgotten. */
espos_wifi_scan_owner_t espos_wifi_scanq_late(espos_wifi_scanq_t *q, uint32_t *tag, uint32_t now_ms);
/* Is a scan of this owner still owed, and not yet lost? */
bool espos_wifi_scanq_has(const espos_wifi_scanq_t *q, espos_wifi_scan_owner_t owner, uint32_t now_ms);

#ifdef __cplusplus
}
#endif
