// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * Whose scan a SCAN_DONE reports (wifi_scanq.c). Wrong, the 5 GHz check
 * takes the web UI's list, or the web UI shows the check's one channel.
 */

#include "unity.h"
#include "wifi_scanq.h"

#define BAND_LOST ESPOS_WIFI_SCANQ_BAND_LOST_MS
#define WEB_LOST  ESPOS_WIFI_SCANQ_WEB_LOST_MS

TEST_CASE("each SCAN_DONE goes to the scan that started first", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    uint32_t tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, &tag));
    /* a band scan's result comes late, after a web UI scan started */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 7, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1500, WEB_LOST);
    TEST_ASSERT_TRUE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND, 1600));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL_UINT32(7, tag);
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND, 1600));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
}

TEST_CASE("a scan that did not start owes nothing", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1100, WEB_LOST);
    espos_wifi_scanq_unpush(&q);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
}

TEST_CASE("a lost SCAN_DONE stops taking later scans' results", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    /* within its window a band scan's entry is only late */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST - 1, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    /* past it, the next scan gets its own result */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 2, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    /* a lost entry is no newer scan of its owner; with no scan started
     * since, a late result is still its own */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 3, 1000, BAND_LOST);
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND, 1000 + BAND_LOST));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, NULL));
    /* a lost web UI scan, across a clock wrap */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, UINT32_MAX - 10, WEB_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 4, WEB_LOST, BAND_LOST);
    uint32_t tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL_UINT32(4, tag);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
}

TEST_CASE("a web UI scan behind another is the older one's to wait for", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000, WEB_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 2000, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_TRUE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_WEB, 3000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_WEB, 3000));
    /* the windows sit below espos_wifi's, which they must undercut */
    TEST_ASSERT_LESS_THAN_UINT32(ESPOS_WIFI_BAND_SCAN_STALE_MS, BAND_LOST);
    TEST_ASSERT_LESS_THAN_UINT32(ESPOS_WIFI_SCAN_STALE_MS, WEB_LOST);
}

TEST_CASE("a full queue forgets its oldest scan", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 0, BAND_LOST);
    for (unsigned i = 1; i <= ESPOS_WIFI_SCANQ_LEN; i++) {
        espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, i, WEB_LOST);
    }
    for (unsigned i = 0; i < ESPOS_WIFI_SCANQ_LEN; i++) {
        TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    }
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
}

TEST_CASE("a result written off as lost but only late is given back to its owner", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    uint32_t tag = 0;
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 3, 1000, BAND_LOST);
    /* the band scan is written off when the web UI's starts */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 9, 1000 + BAND_LOST, WEB_LOST);
    /* its late result takes the web UI's place ... */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, &tag));
    /* ... and the web UI's own then comes with nothing owed: it is the web UI's */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, &tag));
    tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_late(&q, &tag, 1000 + BAND_LOST + 50));
    TEST_ASSERT_EQUAL_UINT32(9, tag);
    /* once per entry written off */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, &tag, 1000 + BAND_LOST + 60));
}

TEST_CASE("a result that was lost after all gives no stray result an owner", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 3, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 9, 1000 + BAND_LOST, WEB_LOST);
    /* the band scan's result never comes; the web UI's comes in order */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    /* a SCAN_DONE no one started, past the web scan's own time, is nobody's */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, 1000 + BAND_LOST + WEB_LOST));
    /* and the credit is gone for good */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, 1000 + BAND_LOST + 1));
}

TEST_CASE("nothing is given back while scans are owed, or after a reset", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, 1000 + BAND_LOST));
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 2, 1000 + BAND_LOST, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, 1000 + BAND_LOST)); /* the web scan is owed */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    espos_wifi_scanq_reset(&q); /* the driver stopped: no late result can come */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, 1000 + BAND_LOST));
}

TEST_CASE("a dropped scan's credit runs out with that scan, not with later ones", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 2, 1000 + BAND_LOST, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL)); /* in order: BAND's was lost */
    /* a later web scan, after the first web scan's own time */
    uint32_t t = 1000 + BAND_LOST + WEB_LOST;
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 3, t, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    /* an event no scan owes, within that web scan's time, is still nobody's */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, NULL, t + 1000));
}

TEST_CASE("each dropped scan's credit ends with its own time", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    uint32_t tag = 0;
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 0, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 2, BAND_LOST, WEB_LOST);            /* writes the band scan off */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 3, BAND_LOST + WEB_LOST, WEB_LOST); /* and the first web scan */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL_UINT32(3, tag);
    /* the band scan's time is up, the first web scan's is not: one credit left */
    uint32_t t = BAND_LOST + WEB_LOST + 1000;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_late(&q, &tag, t));
    TEST_ASSERT_EQUAL_UINT32(3, tag);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_late(&q, &tag, t + 10));
}

TEST_CASE("a successor's own result still counts after its predecessor's time", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    uint32_t tag = 0;
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 0, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 7, BAND_LOST, WEB_LOST); /* writes the band scan off */
    /* the band scan's late result takes the web scan's place ... */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, &tag));
    /* ... and the web scan's own comes after the band scan's time, within its own */
    tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_late(&q, &tag, 2 * BAND_LOST + 1000));
    TEST_ASSERT_EQUAL_UINT32(7, tag);
}
