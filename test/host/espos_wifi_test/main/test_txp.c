// SPDX-FileCopyrightText: 2026 Marcel Verpaalen
// SPDX-License-Identifier: Apache-2.0
/*
 * wifi.tx_power delivery. A wrong answer is a setting that reads 11 dBm while
 * the radio runs uncapped, with nothing left to correct it: the config only
 * notifies on changes.
 *
 * Each test plays espos_wifi's part: init + done at start, request from the
 * config subscriber, begin/done around the queued driver call, dropped when
 * the queue overflows, tick every 10 s.
 */

#include "unity.h"
#include "wifi_txp.h"

/* One queued attempt run by the drainer, with the driver answering `ok`. */
static int run_attempt(espos_wifi_txp_t *t, bool ok)
{
    int dbm = espos_wifi_txp_begin(t);
    espos_wifi_txp_done(t, dbm, ok);
    return dbm;
}

TEST_CASE("an accepted start needs nothing on the tick", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, true);
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
}

TEST_CASE("a refusal at start is retried on the tick until it is taken", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, false);
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
    /* not queued twice while the first retry waits in the queue */
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_INT(11, run_attempt(&t, true));
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_UINT8(0, t.refusals);
}

TEST_CASE("a refused value is kept, never turned into no cap", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, false);
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_INT(11, run_attempt(&t, false));
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_INT(11, espos_wifi_txp_begin(&t));
    TEST_ASSERT_EQUAL_INT(11, t.dbm);
}

TEST_CASE("retries stop after the attempts are used up", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, false); /* attempt 1, at start */
    for (unsigned i = 1; i < ESPOS_WIFI_TXP_ATTEMPTS; i++) {
        TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
        run_attempt(&t, false);
    }
    TEST_ASSERT_EQUAL_UINT8(ESPOS_WIFI_TXP_ATTEMPTS, t.refusals);
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_INT(11, t.dbm); /* the request itself stays */
}

TEST_CASE("a new value after giving up gets a full set of attempts", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, false);
    while (espos_wifi_txp_tick(&t)) {
        run_attempt(&t, false);
    }
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 14));
    TEST_ASSERT_EQUAL_UINT8(0, t.refusals);
    TEST_ASSERT_EQUAL_INT(14, run_attempt(&t, false));
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
}

TEST_CASE("an unchanged value queues nothing", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, true);
    TEST_ASSERT_FALSE(espos_wifi_txp_request(&t, 11));
}

TEST_CASE("changes while an attempt is queued share it and it applies the newest", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 0);
    espos_wifi_txp_done(&t, 0, true);
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 11));
    TEST_ASSERT_FALSE(espos_wifi_txp_request(&t, 14));
    TEST_ASSERT_EQUAL_INT(14, run_attempt(&t, true));
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
}

TEST_CASE("a result for a replaced value leaves the newer one owed", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 0);
    espos_wifi_txp_done(&t, 0, true);
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 11));
    int dbm = espos_wifi_txp_begin(&t);  /* 11 goes to the driver ... */
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 14)); /* ... 14 arrives meanwhile */
    espos_wifi_txp_done(&t, dbm, true);  /* 11 taken: says nothing about 14 */
    TEST_ASSERT_TRUE(t.owed);
    TEST_ASSERT_EQUAL_INT(14, run_attempt(&t, true));
    TEST_ASSERT_FALSE(t.owed);
}

TEST_CASE("an attempt the queue dropped is sent again on the tick", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 0);
    espos_wifi_txp_done(&t, 0, true);
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 11));
    espos_wifi_txp_dropped(&t);
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
    TEST_ASSERT_EQUAL_INT(11, run_attempt(&t, true));
    TEST_ASSERT_FALSE(espos_wifi_txp_tick(&t));
}

TEST_CASE("a dropped retry is sent again without using up an attempt", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 11);
    espos_wifi_txp_done(&t, 11, false);
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
    espos_wifi_txp_dropped(&t);
    TEST_ASSERT_EQUAL_UINT8(1, t.refusals);
    TEST_ASSERT_TRUE(espos_wifi_txp_tick(&t));
}

TEST_CASE("a new value while the previous one was dropped is queued", "[txp]")
{
    espos_wifi_txp_t t;
    espos_wifi_txp_init(&t, 0);
    espos_wifi_txp_done(&t, 0, true);
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 11));
    espos_wifi_txp_dropped(&t);
    TEST_ASSERT_TRUE(espos_wifi_txp_request(&t, 14));
    TEST_ASSERT_EQUAL_INT(14, run_attempt(&t, true));
}
