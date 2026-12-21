// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * A saved BSSID pin. One the firmware reads differently from the page hides
 * the page's repair form; one it drops silently lets WiFi join another AP.
 */
#include <string.h>

#include "unity.h"
#include "wifi_bssid.h"

TEST_CASE("no pin when empty or blank", "[bssid]")
{
    uint8_t b[6] = { 0 };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BSSID_NONE, espos_wifi_parse_bssid(NULL, b));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BSSID_NONE, espos_wifi_parse_bssid("", b));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BSSID_NONE, espos_wifi_parse_bssid("  ", b));
}

TEST_CASE("one or two digits an octet, either case", "[bssid]")
{
    uint8_t b[6] = { 0 };
    const uint8_t want[6] = { 0xaa, 0x0b, 0x0c, 0x1d, 0xee, 0x0f };
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BSSID_OK, espos_wifi_parse_bssid("aa:b:0c:1D:EE:f", b));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(want, b, 6);
    memset(b, 0, sizeof(b));
    TEST_ASSERT_EQUAL(ESPOS_WIFI_BSSID_OK, espos_wifi_parse_bssid(" AA:0B:0C:1D:EE:0F \n", b));
    TEST_ASSERT_EQUAL_UINT8_ARRAY(want, b, 6);
}

TEST_CASE("pins read as sscanf's %2x read them in earlier releases", "[bssid]")
{
    static const struct {
        const char *in;
        uint8_t want[6];
    } legacy[] = {
        { "aa:bb:cc:dd:ee:ff:00", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } },  /* text after the sixth */
        { "aa:bb:cc:dd:ee:ffjunk", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } },
        { "aa:bb:cc:dd:ee:fff", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } },
        { "aa: bb:cc:dd:ee:ff", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } },    /* blank before an octet */
        { "aa:bb:cc:dd:ee:f x", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x0f } },
        { "+a:b:c:d:e:f", { 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f } },          /* a sign takes a digit's place */
        { "aa:bb:cc:dd:ee:-1", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff } },     /* and a minus wraps */
        { "aa:bb:cc:dd:ee:0x", { 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0x00 } },     /* "0x" alone is 0 */
    };
    for (size_t i = 0; i < sizeof(legacy) / sizeof(legacy[0]); i++) {
        uint8_t b[6] = { 0 };
        TEST_ASSERT_EQUAL_MESSAGE(ESPOS_WIFI_BSSID_OK, espos_wifi_parse_bssid(legacy[i].in, b), legacy[i].in);
        TEST_ASSERT_EQUAL_UINT8_ARRAY_MESSAGE(legacy[i].want, b, 6, legacy[i].in);
    }
}

TEST_CASE("anything else is a bad pin, and leaves out alone", "[bssid]")
{
    static const char *const bad[] = {
        "aa:bb:cc:dd:ee",        /* truncated */
        "aa:bb:cc:dd:ee:",       /* empty last octet */
        "aa:bbb:cc:dd:ee:ff",    /* three digits before the end */
        "aa :bb:cc:dd:ee:ff",    /* blank before a colon */
        "aa-bb-cc-dd-ee-ff",     /* other separator */
        "0xa:bb:cc:dd:ee:ff",    /* prefix */
        "gg:bb:cc:dd:ee:ff",
    };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
        uint8_t b[6] = { 1, 2, 3, 4, 5, 6 };
        const uint8_t keep[6] = { 1, 2, 3, 4, 5, 6 };
        TEST_ASSERT_EQUAL_MESSAGE(ESPOS_WIFI_BSSID_BAD, espos_wifi_parse_bssid(bad[i], b), bad[i]);
        TEST_ASSERT_EQUAL_UINT8_ARRAY(keep, b, 6);
    }
}
