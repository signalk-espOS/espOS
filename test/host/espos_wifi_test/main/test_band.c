// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * The way back to 5 GHz (wifi_band.c). Wrong in one direction, a station
 * stays on 2.4 GHz for days after one outage; in the other, it scans and
 * hops while 802.15.4 needs the radio.
 */

#include "unity.h"
#include "wifi_band.h"

TEST_CASE("the first check comes soon after a join on 2.4 GHz", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    TEST_ASSERT_EQUAL_UINT32(ESPOS_WIFI_BAND_FIRST_CHECK_S, espos_wifi_band_next_check_s(&b, 11, 20, true));
    TEST_ASSERT_EQUAL_UINT32(300, espos_wifi_band_next_check_s(&b, 11, 20, false));
    /* a base shorter than the first check is not stretched */
    espos_wifi_band_t quick = { .base_s = 10 };
    TEST_ASSERT_EQUAL_UINT32(10, espos_wifi_band_next_check_s(&quick, 1, 20, true));
}

TEST_CASE("no check on 5 GHz or when turned off", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    TEST_ASSERT_EQUAL_UINT32(0, espos_wifi_band_next_check_s(&b, 149, 20, true));
    TEST_ASSERT_EQUAL_UINT32(0, espos_wifi_band_next_check_s(&b, 36, 20, false));
    /* a preference of 0 still checks: 5 GHz may simply be stronger */
    TEST_ASSERT_EQUAL_UINT32(ESPOS_WIFI_BAND_FIRST_CHECK_S, espos_wifi_band_next_check_s(&b, 11, 0, true));
    TEST_ASSERT_EQUAL_UINT32(0, espos_wifi_band_next_check_s(&b, 0, 20, true));
    espos_wifi_band_t off = { .base_s = 0 };
    TEST_ASSERT_EQUAL_UINT32(0, espos_wifi_band_next_check_s(&off, 11, 20, true));
    TEST_ASSERT_EQUAL_UINT32(0, espos_wifi_band_next_check_s(NULL, 11, 20, true));
}

TEST_CASE("5 GHz wins while it is within the preference", "[band]")
{
    /* the issue's numbers: 5 GHz at -46 against 2.4 GHz at -57 */
    TEST_ASSERT_TRUE(espos_wifi_band_should_move(-46, -57, 20));
    TEST_ASSERT_TRUE(espos_wifi_band_should_move(-77, -57, 20)); /* exactly 20 dB weaker */
    TEST_ASSERT_FALSE(espos_wifi_band_should_move(-78, -57, 20));
    TEST_ASSERT_TRUE(espos_wifi_band_should_move(-40, -60, 0));  /* 0: the stronger signal */
    TEST_ASSERT_FALSE(espos_wifi_band_should_move(-61, -60, 0));
    TEST_ASSERT_FALSE(espos_wifi_band_should_move(0, -57, 20));  /* no reading */
}

TEST_CASE("a move that lands on 2.4 GHz again doubles the wait, capped", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    espos_wifi_band_on_move(&b);
    espos_wifi_band_on_join(&b, 11);
    espos_wifi_band_on_move(&b);
    espos_wifi_band_on_join(&b, 11);
    TEST_ASSERT_EQUAL_UINT32(1200, b.interval_s); /* doubled twice */
    for (int i = 0; i < 3; i++) {
        espos_wifi_band_on_move(&b);
        espos_wifi_band_on_join(&b, 11);
    }
    TEST_ASSERT_FALSE(b.moving);
    TEST_ASSERT_EQUAL_UINT32(2400, b.interval_s); /* 300 * 8 */
    TEST_ASSERT_EQUAL_UINT32(2400, espos_wifi_band_next_check_s(&b, 11, 20, false));
    /* after a failed move the next join does not check early */
    TEST_ASSERT_EQUAL_UINT32(2400, espos_wifi_band_next_check_s(&b, 11, 20, true));
}

TEST_CASE("a join on 5 GHz resets the wait, a plain 2.4 GHz join keeps it", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    espos_wifi_band_on_move(&b);
    espos_wifi_band_on_join(&b, 6);
    TEST_ASSERT_EQUAL_UINT32(600, b.interval_s);
    espos_wifi_band_on_join(&b, 6); /* a drop and rejoin, not a move */
    TEST_ASSERT_EQUAL_UINT32(600, b.interval_s);
    espos_wifi_band_on_move(&b);
    espos_wifi_band_on_join(&b, 149);
    TEST_ASSERT_EQUAL_UINT32(300, b.interval_s);
    TEST_ASSERT_EQUAL_UINT32(ESPOS_WIFI_BAND_FIRST_CHECK_S, espos_wifi_band_next_check_s(&b, 11, 20, true));
}
