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

TEST_CASE("the 5 GHz scan bitmap follows IDF's channel bits", "[band]")
{
    TEST_ASSERT_EQUAL_HEX32(1u << 1, espos_wifi_band_5g_bit(36));
    TEST_ASSERT_EQUAL_HEX32(1u << 21, espos_wifi_band_5g_bit(149));
    TEST_ASSERT_EQUAL_HEX32(1u << 24, espos_wifi_band_5g_bit(161));
    TEST_ASSERT_EQUAL_HEX32(1u << 28, espos_wifi_band_5g_bit(177));
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_5g_bit(11));
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_5g_bit(38)); /* not on the 20 MHz raster */
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_5g_bit(0));
    TEST_ASSERT_EQUAL_HEX32(0, ESPOS_WIFI_BAND_5G_ALL & 1u); /* bit 0 would skip the band */
    TEST_ASSERT_EQUAL_UINT8(36, espos_wifi_band_5g_first(ESPOS_WIFI_BAND_5G_ALL));
    TEST_ASSERT_EQUAL_UINT8(161, espos_wifi_band_5g_first(espos_wifi_band_5g_bit(161) | espos_wifi_band_5g_bit(165)));
    TEST_ASSERT_EQUAL_UINT8(0, espos_wifi_band_5g_first(0));
}

/* A Neighbor Report element: BSSID, BSSID information, operating class,
 * channel, PHY type. */
#define NR(op, ch) 52, 13, 0x1c, 0x0b, 0x8b, 0x90, 0xda, (ch), 0x8f, 0x10, 0, 0, (op), (ch), 9

TEST_CASE("a neighbor report gives its 5 GHz channels", "[band]")
{
    /* a report lists the AP's own 2.4 GHz BSS beside the 5 GHz ones */
    const uint8_t rep[] = { 7, NR(81, 11), NR(125, 161), NR(115, 36) };
    TEST_ASSERT_EQUAL_HEX32(espos_wifi_band_5g_bit(161) | espos_wifi_band_5g_bit(36),
                            espos_wifi_band_neighbors_5g(rep, sizeof(rep)));
}

TEST_CASE("a neighbor report's 6 GHz and 2.4 GHz entries are left out", "[band]")
{
    /* 6 GHz channel 37 (class 131) would read as 5 GHz channel 36's neighbour */
    const uint8_t rep[] = { 1, NR(131, 37), NR(133, 149), NR(81, 6) };
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_neighbors_5g(rep, sizeof(rep)));
}

TEST_CASE("a neighbor report cut short or malformed is read safely", "[band]")
{
    const uint8_t rep[] = { 1, NR(125, 149), NR(125, 161) };
    /* the second element cut off: the first still counts */
    TEST_ASSERT_EQUAL_HEX32(espos_wifi_band_5g_bit(149), espos_wifi_band_neighbors_5g(rep, sizeof(rep) - 3));
    /* an element too short for a channel, then another element */
    const uint8_t short_el[] = { 1, 52, 2, 0xaa, 0xbb, 221, 3, 0, 0, 0, NR(125, 44) };
    TEST_ASSERT_EQUAL_HEX32(espos_wifi_band_5g_bit(44), espos_wifi_band_neighbors_5g(short_el, sizeof(short_el)));
    const uint8_t token_only[] = { 1 };
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_neighbors_5g(token_only, sizeof(token_only)));
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_neighbors_5g(NULL, 10));
    const uint8_t dangling[] = { 1, 52 };
    TEST_ASSERT_EQUAL_HEX32(0, espos_wifi_band_neighbors_5g(dangling, sizeof(dangling)));
}

TEST_CASE("the neighbor report wins, else the last channel", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    uint32_t nbr = espos_wifi_band_5g_bit(161);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NEIGHBORS, espos_wifi_band_scope(&b, true, nbr));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NEIGHBORS, espos_wifi_band_scope(&b, false, nbr));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 0));
    /* without a report and without a 5 GHz AP since power-on: nothing to look for */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NONE, espos_wifi_band_scope(&b, false, 0));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NONE, espos_wifi_band_scope(NULL, true, nbr));
    /* a bitmap with only the bypass bit names no channel */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 1));
}

TEST_CASE("two checks with nothing to move to, then all of 5 GHz", "[band]")
{
    /* an AP that changed channel and sends no report is found by the fallback */
    espos_wifi_band_t b = { .base_s = 300 };
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_LAST, false);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 0));
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_LAST, false);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_ALL, espos_wifi_band_scope(&b, true, 0));
    /* the fallback wins over a report too: the report may name only other APs */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_ALL, espos_wifi_band_scope(&b, true, espos_wifi_band_5g_bit(36)));
    /* also when this check has no report and nothing remembered: the misses
     * came from checks that had somewhere to look */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_ALL, espos_wifi_band_scope(&b, false, 0));
}

TEST_CASE("a report that names only a far AP still leads to all of 5 GHz", "[band]")
{
    /* the own AP moved to 161; the report names another one on 36, at -85 */
    espos_wifi_band_t b = { .base_s = 300 };
    uint32_t nbr = espos_wifi_band_5g_bit(36);
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_NEIGHBORS, false); /* heard, too weak */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NEIGHBORS, espos_wifi_band_scope(&b, true, nbr));
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_NEIGHBORS, false);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_ALL, espos_wifi_band_scope(&b, true, nbr));
}

TEST_CASE("all of 5 GHz runs once, then the cheap scan again", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300, .misses = ESPOS_WIFI_BAND_MISSES_BEFORE_ALL };
    /* counted at the start: a scan whose result is lost is not repeated */
    espos_wifi_band_on_scan_start(&b, ESPOS_WIFI_BAND_SCAN_ALL);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 0));
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_ALL, false); /* nothing anywhere */
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 0));
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_LAST, false);
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_LAST, false);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_ALL, espos_wifi_band_scope(&b, true, 0));
    /* other scopes do not clear at the start */
    espos_wifi_band_on_scan_start(&b, ESPOS_WIFI_BAND_SCAN_LAST);
    TEST_ASSERT_EQUAL_UINT8(2, b.misses);
    /* an AP to move to, or a join on 5 GHz, clears the misses */
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_LAST, true);
    TEST_ASSERT_EQUAL_UINT8(0, b.misses);
    espos_wifi_band_on_scan(&b, ESPOS_WIFI_BAND_SCAN_NEIGHBORS, false);
    espos_wifi_band_on_join(&b, 161);
    TEST_ASSERT_EQUAL_UINT8(0, b.misses);
    espos_wifi_band_on_scan(NULL, ESPOS_WIFI_BAND_SCAN_LAST, false); /* no crash */
    espos_wifi_band_on_scan_start(NULL, ESPOS_WIFI_BAND_SCAN_ALL);
}

TEST_CASE("another network starts without the old one's misses", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300, .misses = ESPOS_WIFI_BAND_MISSES_BEFORE_ALL };
    /* a 2.4 GHz join keeps them on the same network */
    espos_wifi_band_on_join(&b, 6);
    TEST_ASSERT_EQUAL_UINT8(2, b.misses);
    espos_wifi_band_on_new_network(&b);
    TEST_ASSERT_EQUAL_UINT8(0, b.misses);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, 0));
    espos_wifi_band_on_new_network(NULL); /* no crash */
}

TEST_CASE("a new password is a new network for the miss count", "[band]")
{
    uint32_t k = espos_wifi_band_net_key("boat", "secret");
    TEST_ASSERT_EQUAL_UINT32(k, espos_wifi_band_net_key("boat", "secret"));
    TEST_ASSERT_NOT_EQUAL(k, espos_wifi_band_net_key("boat", "secret2"));
    TEST_ASSERT_NOT_EQUAL(k, espos_wifi_band_net_key("boat2", "secret"));
    TEST_ASSERT_NOT_EQUAL(espos_wifi_band_net_key("ab", "c"), espos_wifi_band_net_key("a", "bc"));
    TEST_ASSERT_EQUAL_UINT32(espos_wifi_band_net_key("", ""), espos_wifi_band_net_key(NULL, NULL));
}

TEST_CASE("a report naming too many channels counts as no report", "[band]")
{
    espos_wifi_band_t b = { .base_s = 300 };
    uint32_t four = espos_wifi_band_5g_bit(36) | espos_wifi_band_5g_bit(40) | espos_wifi_band_5g_bit(149) |
                    espos_wifi_band_5g_bit(153);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NEIGHBORS, espos_wifi_band_scope(&b, true, four));
    uint32_t five = four | espos_wifi_band_5g_bit(157);
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope(&b, true, five));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NONE, espos_wifi_band_scope(&b, false, ESPOS_WIFI_BAND_5G_ALL));
}

TEST_CASE("an open network looks only on the remembered channel", "[band]")
{
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope_open(ESPOS_WIFI_BAND_SCAN_ALL, true));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope_open(ESPOS_WIFI_BAND_SCAN_NEIGHBORS, true));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NONE, espos_wifi_band_scope_open(ESPOS_WIFI_BAND_SCAN_ALL, false));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_LAST, espos_wifi_band_scope_open(ESPOS_WIFI_BAND_SCAN_LAST, true));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BAND_SCAN_NONE, espos_wifi_band_scope_open(ESPOS_WIFI_BAND_SCAN_NONE, false));
}
