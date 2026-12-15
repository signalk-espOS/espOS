// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * Whose scan a SCAN_DONE reports (wifi_scanq.c). Wrong, the 5 GHz check
 * takes the web UI's list, or the web UI shows the check's one channel.
 */

#include "unity.h"
#include "wifi_scanq.h"

TEST_CASE("each SCAN_DONE goes to the scan that started first", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q));
    /* a band scan's result comes late, after a web UI scan started */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1000);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 7000);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q));
}

TEST_CASE("a scan that did not start owes nothing", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1000);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 1100);
    espos_wifi_scanq_unpush(&q);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q));
}

TEST_CASE("a lost SCAN_DONE stops taking later scans' results", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 1000);
    /* still within the window: it may only be late */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, 1000 + ESPOS_WIFI_SCANQ_LOST_MS - 1);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_BAND, espos_wifi_scanq_pop(&q));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q));
    /* past it, across a clock wrap too */
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, UINT32_MAX - 10);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, ESPOS_WIFI_SCANQ_LOST_MS);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q));
}

TEST_CASE("a full queue forgets its oldest scan", "[scanq]")
{
    espos_wifi_scanq_t q;
    espos_wifi_scanq_reset(&q);
    espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_BAND, 0);
    for (unsigned i = 1; i <= ESPOS_WIFI_SCANQ_LEN; i++) {
        espos_wifi_scanq_push(&q, ESPOS_WIFI_SCAN_WEB, i);
    }
    for (unsigned i = 0; i < ESPOS_WIFI_SCANQ_LEN; i++) {
        TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_WEB, espos_wifi_scanq_pop(&q));
    }
    TEST_ASSERT_EQUAL(ESPOS_WIFI_SCAN_NONE, espos_wifi_scanq_pop(&q));
}
