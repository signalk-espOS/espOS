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
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_TRUE(h.held);
    TEST_ASSERT_EQUAL_STRING("boat", h.ssid);
}

TEST_CASE("no hold without an address, for our own drop, or when turned off", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, true, false, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, false, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, true, true, "boat", 0, 1000));
    TEST_ASSERT_FALSE(h.held);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("further drops continue a running hold until its deadline", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL_INT64(21000, h.deadline_ms);
    /* failed attempts, with or without an address left */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_CONTINUED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 5000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_CONTINUED, espos_wifi_hold_on_drop(&h, true, false, "boat", 20, 20999));
    /* a further drop does not move the deadline */
    TEST_ASSERT_EQUAL_INT64(21000, h.deadline_ms);
    /* past it, a drop ends the hold even if the timer never got through */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_EXPIRED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 21000));
    TEST_ASSERT_FALSE(h.held);
    TEST_ASSERT_EQUAL(-1, espos_wifi_hold_on_timer(&h, 21001));
}

TEST_CASE("a disconnect of our own ends a running hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_ENDED, espos_wifi_hold_on_drop(&h, false, true, "boat", 20, 2000));
    TEST_ASSERT_FALSE(h.held);
    /* its timer finds nothing held, and the next association is an ordinary one */
    TEST_ASSERT_EQUAL(-1, espos_wifi_hold_on_timer(&h, 21000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
    /* a further disconnect of ours finds nothing held */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NO, espos_wifi_hold_on_drop(&h, false, true, "boat", 20, 3000));
}

TEST_CASE("back on the same network resumes, another network releases", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, "boat"));
    TEST_ASSERT_FALSE(h.held);
    /* the hold is over: the next association has nothing to resume */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));

    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "marina"));
    TEST_ASSERT_FALSE(h.held);
}

TEST_CASE("SSIDs compare exactly", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "Boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat"));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat2"));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat2", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("a 32-byte SSID is kept whole", "[hold]")
{
    const char *full = "0123456789abcdef0123456789abcdef";
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, full, 20, 1000));
    TEST_ASSERT_EQUAL_STRING(full, h.ssid);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, full));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, full, 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RELEASE, espos_wifi_hold_on_connected(&h, "0123456789abcdef0123456789abcdee"));
}

TEST_CASE("the timer releases at the deadline, once", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(0, espos_wifi_hold_on_timer(&h, 21000));
    TEST_ASSERT_FALSE(h.held);
    TEST_ASSERT_EQUAL(-1, espos_wifi_hold_on_timer(&h, 21001));
    /* released: the association after it is an ordinary one */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}

TEST_CASE("an early timer only re-arms for the time left", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(2500, espos_wifi_hold_on_timer(&h, 18500));
    TEST_ASSERT_TRUE(h.held);
    TEST_ASSERT_EQUAL(0, espos_wifi_hold_on_timer(&h, 21000));
}

TEST_CASE("an earlier hold's timer cannot end the next hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    /* hold A runs to just before its deadline, then the station is back */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_RESUME, espos_wifi_hold_on_connected(&h, "boat"));
    /* hold B starts at once, and A's timer, already in flight, fires */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 20990));
    TEST_ASSERT_EQUAL(19990, espos_wifi_hold_on_timer(&h, 21000));
    TEST_ASSERT_TRUE(h.held);
    /* B ends at its own deadline */
    TEST_ASSERT_EQUAL(0, espos_wifi_hold_on_timer(&h, 40990));
    TEST_ASSERT_FALSE(h.held);
}

TEST_CASE("a station stop ends a running hold", "[hold]")
{
    espos_wifi_hold_t h = { 0 };
    TEST_ASSERT_FALSE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_STARTED, espos_wifi_hold_on_drop(&h, true, true, "boat", 20, 1000));
    TEST_ASSERT_TRUE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_FALSE(espos_wifi_hold_on_stop(&h));
    TEST_ASSERT_EQUAL(-1, espos_wifi_hold_on_timer(&h, 30000));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_HOLD_NONE, espos_wifi_hold_on_connected(&h, "boat"));
}
