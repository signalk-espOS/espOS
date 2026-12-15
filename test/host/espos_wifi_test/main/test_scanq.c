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
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, 0, &tag));
    /* a band scan's result comes late, after a web UI scan started */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 7, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1500, WEB_LOST);
    TEST_ASSERT_TRUE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, 1600, &tag));
    TEST_ASSERT_EQUAL_UINT32(7, tag);
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 9000, &tag));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, 9000, NULL));
}

TEST_CASE("a scan that did not start owes nothing", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1100, WEB_LOST);
    espos_wifi_scanq_unpush(&q);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, 1200, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, 1200, NULL));
}

TEST_CASE("a lost SCAN_DONE stops taking later scans' results", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    /* within its window a band scan's entry is only late */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST - 1, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, 1000 + BAND_LOST - 1, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 1000 + BAND_LOST, NULL));
    /* past it, the next scan gets its own result */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 2, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 1000 + BAND_LOST, NULL));
    /* a lost entry is no newer scan of its owner, and a pop drops it too */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 3, 1000, BAND_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, 1000 + BAND_LOST, NULL));
    /* a web UI scan behind a younger one, across a clock wrap */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, UINT32_MAX - 10, WEB_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 4, WEB_LOST - 100, BAND_LOST);
    uint32_t tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, WEB_LOST, &tag));
    TEST_ASSERT_EQUAL_UINT32(4, tag);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, WEB_LOST, NULL));
}

TEST_CASE("a web UI scan behind another is the older one's to wait for", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000, WEB_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 2000, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 3000, NULL));
    TEST_ASSERT_TRUE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_WEB));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 3000, NULL));
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_WEB));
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
        TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, 10, NULL));
    }
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, 10, NULL));
}
