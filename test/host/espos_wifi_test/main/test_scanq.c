// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * Whose scan a SCAN_DONE reports (wifi_scanq.c). Wrong, the 5 GHz check
 * takes the web UI's list, or the web UI shows the check's one channel.
 */

#include "unity.h"
#include "wifi_scanq.h"

#define BAND_LOST 5000u
#define WEB_LOST  30000u

TEST_CASE("each SCAN_DONE goes to the scan that started first", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    uint32_t tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, &tag));
    /* a band scan's result comes late, after a web UI scan started */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 7, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1500, WEB_LOST);
    TEST_ASSERT_TRUE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL_UINT32(7, tag);
    TEST_ASSERT_FALSE(espos_wifi_scanq_has(&q, ESPOS_WIFI_SCAN_BAND));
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
    /* the web UI may scan once the band scan is BAND_LOST old: from then on
     * the band scan's entry no longer takes its result */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST - 1, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 2, 1000, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, 1000 + BAND_LOST, WEB_LOST);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    /* a web UI scan behind a younger one is dropped as well, across a clock wrap */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, UINT32_MAX - 10, WEB_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 3, WEB_LOST - 100, BAND_LOST);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 0, WEB_LOST, WEB_LOST);
    uint32_t tag = 0;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q, &tag));
    TEST_ASSERT_EQUAL_UINT32(3, tag);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q, NULL));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q, NULL));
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
