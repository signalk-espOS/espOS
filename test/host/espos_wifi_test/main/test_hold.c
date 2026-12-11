// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * The station's address kept through a short drop (wifi_hold.c). A wrong
 * answer either keeps an address on the wrong network or still ends every
 * TCP connection at each drop.
 */

#include "unity.h"
#include "wifi_hold.h"

TEST_CASE("an unrequested drop with an address starts a hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_TRUE(h.held);
    TEST_ASSERT_EQUAL_STRING("boat", h.ssid);
}

TEST_CASE("no hold without an address, for our own drop, or when turned off", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, true, false, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, false, true, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, true, true, "boat", 0));
    TEST_ASSERT_FALSE(h.held);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("further drops continue a running hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    uint32_t gen = h.gen;
    /* failed attempts, with or without an address left */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_CONTINUED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_CONTINUED, espos_wifi_hold_on_drop(&h, true, false, "boat", 20));
    /* the expiry armed at the start still counts */
    TEST_ASSERT_EQUAL_UINT32(gen, h.gen);
    TEST_ASSERT_TRUE(espos_wifi_hold_on_expired(&h, gen));
}

TEST_CASE("a disconnect of our own ends a running hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    uint32_t gen = h.gen;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_ENDED, espos_wifi_hold_on_drop(&h, false, true, "boat", 20));
    TEST_ASSERT_FALSE(h.held);
    /* its expiry is stale, and the next association an ordinary one */
    TEST_ASSERT_FALSE(espos_wifi_hold_on_expired(&h, gen));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
    /* a further disconnect of ours finds nothing held */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, false, true, "boat", 20));
}

TEST_CASE("back on the same network resumes, another network releases", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, "boat"));
    TEST_ASSERT_FALSE(h.held);
    /* the hold is over: the next association has nothing to resume */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));

    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "marina"));
    TEST_ASSERT_FALSE(h.held);
}

TEST_CASE("SSIDs compare exactly", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "Boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat"));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat2"));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat2", 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("a 32-byte SSID is kept whole", "[hold]")
{
    const char *full = "0123456789abcdef0123456789abcdef";
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, full, 20));
    TEST_ASSERT_EQUAL_STRING(full, h.ssid);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, full));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, full, 20));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "0123456789abcdef0123456789abcdee"));
}

TEST_CASE("the expiry releases once, and only the hold it was armed for", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    uint32_t first = h.gen;
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, "boat"));
    /* the first hold's expiry, queued before the resume stopped it */
    TEST_ASSERT_FALSE(espos_wifi_hold_on_expired(&h, first));

    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    TEST_ASSERT_FALSE(espos_wifi_hold_on_expired(&h, first));
    TEST_ASSERT_TRUE(h.held);
    uint32_t second = h.gen;
    TEST_ASSERT_TRUE(espos_wifi_hold_on_expired(&h, second));
    TEST_ASSERT_FALSE(h.held);
    TEST_ASSERT_FALSE(espos_wifi_hold_on_expired(&h, second));
    /* released: the association after it is an ordinary one */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("a station stop ends a running hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_FALSE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20));
    uint32_t gen = h.gen;
    TEST_ASSERT_TRUE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_FALSE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_FALSE(espos_wifi_hold_on_expired(&h, gen));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}
