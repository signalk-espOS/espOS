/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The advertisement POST body. espos_ble_adv_body() replaced a cJSON tree to
 * save RAM, not to change the wire format, so every case here compares it
 * byte for byte with what cJSON_PrintUnformatted() makes of the same fields,
 * built the way the gateway built it before.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ble_proto.h"
#include "cJSON.h"
#include "unity.h"

#define GW_MAC  "24:0A:C4:12:34:56"
#define GW_HOST "engine-room"

static char *reference(const char *host, uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads,
                       const char *const *names, size_t n)
{
    cJSON *root = cJSON_CreateObject();
    cJSON_AddStringToObject(root, "gateway_id", GW_MAC);
    cJSON_AddStringToObject(root, "mac", GW_MAC);
    if (host && host[0]) cJSON_AddStringToObject(root, "hostname", host);
    cJSON_AddNumberToObject(root, "uptime", uptime_s);
    cJSON_AddNumberToObject(root, "free_heap", (double)free_heap);
    cJSON *devs = cJSON_AddArrayToObject(root, "devices");
    for (size_t i = 0; i < n; i++) {
        cJSON *d = cJSON_CreateObject();
        const uint8_t *addr = ads[i].address;
        char mac[ESPOS_BLE_ADDR_LEN];
        snprintf(mac, sizeof(mac), "%02X:%02X:%02X:%02X:%02X:%02X",
                 addr[0], addr[1], addr[2], addr[3], addr[4], addr[5]);
        cJSON_AddStringToObject(d, "mac", mac);
        cJSON_AddNumberToObject(d, "rssi", ads[i].rssi);
        if (names && names[i]) cJSON_AddStringToObject(d, "name", names[i]);
        if (ads[i].adv_data_len) {
            char hex[ESPOS_BLE_ADV_DATA_MAX * 2 + 1];
            espos_ble_hex_encode_upper(ads[i].adv_data, ads[i].adv_data_len, hex);
            cJSON_AddStringToObject(d, "adv_data", hex);
        }
        cJSON_AddItemToArray(devs, d);
    }
    char *out = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    return out;
}

static char *build_as(const char *host, uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads, size_t n)
{
    const espos_ble_adv_batch_t batch = {
        .gateway_mac = GW_MAC,
        .hostname = host,
        .uptime_s = uptime_s,
        .free_heap = free_heap,
        .ads = ads,
        .n = n,
    };
    size_t len = espos_ble_adv_body(NULL, 0, &batch);
    char *out = malloc(len + 1);
    TEST_ASSERT_NOT_NULL(out);
    memset(out, 0x5a, len + 1);
    TEST_ASSERT_EQUAL_UINT(len, espos_ble_adv_body(out, len + 1, &batch));
    TEST_ASSERT_EQUAL_CHAR('\0', out[len]);
    return out;
}

static char *build(uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads, size_t n)
{
    return build_as(GW_HOST, uptime_s, free_heap, ads, n);
}

typedef struct {
    const char *want;
    size_t remaining, calls, fail_on;
} stream_check_t;

static esp_err_t compare_chunk(const char *data, size_t len, void *arg)
{
    stream_check_t *check = arg;
    check->calls++;
    if (check->calls == check->fail_on) return ESP_FAIL;
    TEST_ASSERT_GREATER_THAN_UINT(0, len);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(256, len);
    TEST_ASSERT_LESS_OR_EQUAL_UINT(check->remaining, len);
    TEST_ASSERT_EQUAL_MEMORY(check->want, data, len);
    check->want += len;
    check->remaining -= len;
    return ESP_OK;
}

static void assert_same_as(const char *host, uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads,
                           const char *const *names, size_t n)
{
    char *want = reference(host, uptime_s, free_heap, ads, names, n);
    char *got = build_as(host, uptime_s, free_heap, ads, n);
    TEST_ASSERT_EQUAL_STRING(want, got);
    espos_ble_adv_batch_t batch = {
        .gateway_mac = GW_MAC,
        .hostname = host,
        .uptime_s = uptime_s,
        .free_heap = free_heap,
        .ads = ads,
        .n = n,
    };
    stream_check_t check = { .want = want, .remaining = strlen(want) };
    TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(compare_chunk, &check, &batch));
    TEST_ASSERT_EQUAL_UINT(0, check.remaining);
    free(want);
    free(got);
}

static void assert_same(uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads,
                        const char *const *names, size_t n)
{
    assert_same_as(GW_HOST, uptime_s, free_heap, ads, names, n);
}

/* Build actual AD structures. The expected name is supplied separately to
 * cJSON so the reference never calls the gateway's name decoder. */
static espos_ble_adv_t adv(uint8_t id, int8_t rssi, const char *name, size_t payload)
{
    espos_ble_adv_t a = { .address = { 0x00, 0x01, 0xab, 0xcd, 0xef, id }, .rssi = rssi };
    TEST_ASSERT_LESS_OR_EQUAL_UINT(ESPOS_BLE_ADV_DATA_MAX, payload);
    a.adv_data_len = (uint8_t)payload;
    for (size_t i = 0; i < payload; i++) a.adv_data[i] = (uint8_t)(i * 37 + 11);
    if (name) {
        size_t len = strlen(name);
        TEST_ASSERT_LESS_OR_EQUAL_UINT(payload, len + 2);
        a.adv_data[0] = (uint8_t)(len + 1);
        a.adv_data[1] = 0x09;
        memcpy(a.adv_data + 2, name, len);
    }
    return a;
}

TEST_CASE("an empty batch matches cJSON", "[adv_body]")
{
    assert_same(0, 0, NULL, NULL, 0);
    char *got = build(12, 34567, NULL, 0);
    TEST_ASSERT_EQUAL_STRING("{\"gateway_id\":\"" GW_MAC "\",\"mac\":\"" GW_MAC "\",\"hostname\":\"" GW_HOST "\","
                             "\"uptime\":12,"
                             "\"free_heap\":34567,\"devices\":[]}",
                             got);
    free(got);
}

TEST_CASE("a mixed batch matches cJSON", "[adv_body]")
{
    const char *names[] = { "620 ER Port Bat", NULL, "Ruuvi 1A2B", NULL, "x" };
    espos_ble_adv_t ads[] = {
        adv(0x22, -71, names[0], 27),
        adv(0x01, -40, NULL, ESPOS_BLE_ADV_DATA_MAX),
        adv(0x02, -100, names[2], 12),
        adv(0x03, 0, NULL, 0),
        adv(0x04, -128, names[4], 3),
    };
    assert_same(86399, 41234, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("names escape like cJSON, control bytes and quotes included", "[adv_body]")
{
    const char *names[] = {
        "\x01\x02\x03\x04\x05\x06\x07\x08",
        "\x09\x0a\x0b\x0c\x0d\x0e\x0f\x10",
        "\x11\x12\x13\x14\x15\x16\x17\x18",
        "\x19\x1a\x1b\x1c\x1d\x1e\x1f",
        "say \"hi\" \\ / back",
        "del\x7f",
        "K\xc3\xbchlschrank",
        "\x80\xfe\xff",
        "1234567890123456789012345678901",
    };
    espos_ble_adv_t ads[sizeof(names) / sizeof(names[0])];
    for (size_t i = 0; i < sizeof(ads) / sizeof(ads[0]); i++) {
        ads[i] = adv((uint8_t)i, -60, names[i], strlen(names[i]) + 2);
    }
    assert_same(1, 2, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("complete name wins over a shortened name, with fallback for empty fields", "[adv_body]")
{
    const char *names[] = { "full", "ab", "ab", "full" };
    espos_ble_adv_t ads[] = {
        { .adv_data = { 2, 1, 6, 3, 8, 'a', 'b', 5, 9, 'f', 'u', 'l', 'l' }, .adv_data_len = 13 },
        { .adv_data = { 3, 8, 'a', 'b' }, .adv_data_len = 4 },
        { .adv_data = { 1, 9, 3, 8, 'a', 'b' }, .adv_data_len = 6 },
        { .adv_data = { 5, 9, 'f', 'u', 'l', 'l', 3, 8, 'a', 'b' }, .adv_data_len = 10 },
    };
    assert_same(1, 2, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("only the first field of each name type counts, as the IDF resolver did", "[adv_body]")
{
    /* An empty first shortened name hides a later one; an empty complete name
     * falls back to the first shortened name, not to a later complete one. */
    const char *names[] = { NULL, "S", "ab" };
    espos_ble_adv_t ads[] = {
        { .adv_data = { 2, 8, 0, 2, 8, 'X' }, .adv_data_len = 6 },
        { .adv_data = { 1, 9, 2, 9, 'X', 2, 8, 'S' }, .adv_data_len = 8 },
        { .adv_data = { 3, 8, 'a', 'b', 2, 8, 'X' }, .adv_data_len = 7 },
    };
    assert_same(1, 2, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("name decoding stops at padding and malformed fields without changing the payload", "[adv_body]")
{
    const char *names[] = { NULL, NULL, NULL, "ab", NULL };
    espos_ble_adv_t ads[] = {
        { .adv_data = { 0, 2, 9, 'x' }, .adv_data_len = 4 },
        { .adv_data = { 2, 9, 'x' }, .adv_data_len = 2 },
        { .adv_data = { 255, 9, 'x' }, .adv_data_len = 3 },
        { .adv_data = { 3, 8, 'a', 'b', 6, 9, 'x' }, .adv_data_len = 7 },
        { .adv_data = { 1 }, .adv_data_len = 1 },
    };
    assert_same(1, 2, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("a name stops at NUL or 31 bytes, but the whole advertisement is forwarded", "[adv_body]")
{
    const char *names[] = { "ab", "1234567890123456789012345678901" };
    espos_ble_adv_t ads[] = {
        { .adv_data = { 5, 9, 'a', 'b', 0, 'c' }, .adv_data_len = 6 },
        adv(0xff, -40, "123456789012345678901234567890123456", 38),
    };
    assert_same(1, 2, ads, names, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("large counters print as integers like cJSON", "[adv_body]")
{
    espos_ble_adv_t a = adv(0x20, 127, "n", 3);
    assert_same(2147483647u, 33554432u, &a, (const char *[]) { "n" }, 1);
}

TEST_CASE("a short buffer gets a terminated prefix and the full length", "[adv_body]")
{
    espos_ble_adv_t ads[] = {
        adv(0x30, -50, "a\"b", 5),
        adv(0x31, -51, NULL, 5),
    };
    const espos_ble_adv_batch_t batch = {
        .gateway_mac = GW_MAC,
        .hostname = GW_HOST,
        .uptime_s = 7,
        .free_heap = 8,
        .ads = ads,
        .n = 2,
    };
    char *full = build(7, 8, ads, 2);
    size_t len = strlen(full);
    char buf[64];
    for (size_t cap = 1; cap < sizeof(buf); cap++) {
        memset(buf, 0x5a, sizeof(buf));
        TEST_ASSERT_EQUAL_UINT(len, espos_ble_adv_body(buf, cap, &batch));
        TEST_ASSERT_EQUAL_UINT(cap - 1, strlen(buf));
        if (cap > 1) TEST_ASSERT_EQUAL_MEMORY(full, buf, cap - 1);
        TEST_ASSERT_EQUAL_CHAR(0x5a, buf[cap]); /* nothing written past cap */
    }
    /* cap 0 writes nothing, even with a buffer */
    buf[0] = 0x5a;
    TEST_ASSERT_EQUAL_UINT(len, espos_ble_adv_body(buf, 0, &batch));
    TEST_ASSERT_EQUAL_CHAR(0x5a, buf[0]);
    free(full);
}

TEST_CASE("hostname is left out when there is none", "[adv_body]")
{
    espos_ble_adv_t a = adv(0x40, -70, "n", 3);
    assert_same_as(NULL, 5, 6, &a, (const char *[]) { "n" }, 1);
    assert_same_as("", 5, 6, &a, (const char *[]) { "n" }, 1);
    char *got = build_as(NULL, 5, 6, NULL, 0);
    TEST_ASSERT_NULL(strstr(got, "hostname"));
    free(got);
}

TEST_CASE("the default hostname and a 32-character one match cJSON", "[adv_body]")
{
    espos_ble_adv_t a = adv(0x41, -70, NULL, 2);
    assert_same_as("espos-1a2b", 5, 6, &a, NULL, 1);
    assert_same_as("abcdefghijklmnopqrstuvwxyz-01234", 5, 6, &a, NULL, 1);
}

TEST_CASE("a full batch streams in pieces and stops at the first failed write", "[adv_body]")
{
    espos_ble_adv_t ads[40];
    for (size_t i = 0; i < 40; i++) {
        ads[i] = adv((uint8_t)i, -80, "a\\\"b", ESPOS_BLE_ADV_DATA_MAX);
    }
    espos_ble_adv_batch_t batch = { .gateway_mac = GW_MAC, .hostname = GW_HOST, .ads = ads, .n = 40 };
    char *want = build(0, 0, ads, 40);
    stream_check_t check = { .want = want, .remaining = strlen(want) };
    TEST_ASSERT_EQUAL_UINT(check.remaining, espos_ble_adv_body(NULL, 0, &batch));
    TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(compare_chunk, &check, &batch));
    TEST_ASSERT_EQUAL_UINT(0, check.remaining);
    TEST_ASSERT_GREATER_THAN_UINT(1, check.calls);
    check = (stream_check_t) { .want = want, .remaining = strlen(want), .fail_on = 2 };
    TEST_ASSERT_EQUAL(ESP_FAIL, espos_ble_adv_stream(compare_chunk, &check, &batch));
    TEST_ASSERT_EQUAL_UINT(2, check.calls);
    free(want);
}

TEST_CASE("a stream ending exactly on a chunk boundary emits no empty tail", "[adv_body]")
{
    /* The three bodies differ by one name byte on either side of 256. */
    const char *names[] = { "ab", "abc", "abcd" };
    for (size_t i = 0; i < 3; i++) {
        espos_ble_adv_t a = adv(0xff, -80, names[i], 34);
        espos_ble_adv_batch_t batch = { .gateway_mac = GW_MAC, .hostname = GW_HOST, .ads = &a, .n = 1 };
        char *want = reference(GW_HOST, 0, 0, &a, &names[i], 1);
        stream_check_t check = { .want = want, .remaining = strlen(want) };
        TEST_ASSERT_EQUAL_UINT(255 + i, check.remaining);
        TEST_ASSERT_EQUAL_UINT(check.remaining, espos_ble_adv_body(NULL, 0, &batch));
        TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(compare_chunk, &check, &batch));
        TEST_ASSERT_EQUAL_UINT(0, check.remaining);
        TEST_ASSERT_EQUAL_UINT(i == 2 ? 2 : 1, check.calls);
        free(want);
    }
}
