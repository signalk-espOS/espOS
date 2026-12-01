// SPDX-FileCopyrightText: 2026 Dirk Wahrheit
// SPDX-License-Identifier: Apache-2.0
/*
 * The WIFI: text behind a "join this network" QR code. A wrong escape joins a
 * network of a different name, or none, and the phone does not say why.
 */
#include <string.h>

#include "espos_wifi.h"
#include "unity.h"

TEST_CASE("an open network has no password field", "[qr]")
{
    char out[ESPOS_WIFI_QR_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("espOS-2be9", NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("WIFI:T:nopass;S:espOS-2be9;;", out);
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("espOS-2be9", "", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("WIFI:T:nopass;S:espOS-2be9;;", out);
}

TEST_CASE("a network with a password is WPA", "[qr]")
{
    char out[ESPOS_WIFI_QR_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("Boat", "secret12", out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("WIFI:T:WPA;S:Boat;P:secret12;;", out);
}

TEST_CASE("reserved characters are escaped in name and password", "[qr]")
{
    char out[ESPOS_WIFI_QR_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("a;b,c:d\"e\\f", "p;w,d:\"x\\yz", out, sizeof(out)));
    /* A variable, not a literal in the assert: Unity stringifies its arguments. */
    static const char want[] = "WIFI:T:WPA;S:a\\;b\\,c\\:d\\\"e\\\\f;P:p\\;w\\,d\\:\\\"x\\\\yz;;";
    TEST_ASSERT_EQUAL_STRING(want, out);
}

TEST_CASE("the largest network and password fit ESPOS_WIFI_QR_MAX", "[qr]")
{
    char ssid[33], psk[65], out[ESPOS_WIFI_QR_MAX];
    memset(ssid, ';', 32);
    ssid[32] = '\0';
    memset(psk, '"', 63);
    psk[63] = '\0';
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload(ssid, psk, out, sizeof(out)));
    TEST_ASSERT_EQUAL(13 + 64 + 3 + 126 + 2, strlen(out));
    memset(psk, 'f', 64);
    psk[64] = '\0';
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload(ssid, psk, out, sizeof(out)));
    TEST_ASSERT_EQUAL(13 + 64 + 3 + 64 + 2, strlen(out));
}

TEST_CASE("a name of hex digits is quoted, not read as bytes", "[qr]")
{
    char out[ESPOS_WIFI_QR_MAX];
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("4142", "secret12", out, sizeof(out)));
    static const char want[] = "WIFI:T:WPA;S:\"4142\";P:secret12;;";
    TEST_ASSERT_EQUAL_STRING(want, out);
    TEST_ASSERT_EQUAL(ESP_OK, espos_wifi_qr_payload("Boat-4142", NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("WIFI:T:nopass;S:Boat-4142;;", out);
}

TEST_CASE("a buffer too small leaves it empty", "[qr]")
{
    char out[16];
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_SIZE, espos_wifi_qr_payload("espOS-2be9", NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL_STRING("", out);
}

TEST_CASE("what the radio would refuse is refused", "[qr]")
{
    char out[ESPOS_WIFI_QR_MAX];
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, espos_wifi_qr_payload("", NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, espos_wifi_qr_payload(NULL, NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG,
                      espos_wifi_qr_payload("123456789012345678901234567890123", NULL, out, sizeof(out)));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, espos_wifi_qr_payload("Boat", "short", out, sizeof(out)));
    char psk[65];
    memset(psk, 'x', 64);
    psk[64] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, espos_wifi_qr_payload("Boat", psk, out, sizeof(out)));
}
