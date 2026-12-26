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

static char *reference(const char *host, uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads, size_t n)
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
        cJSON_AddStringToObject(d, "mac", ads[i].address);
        cJSON_AddNumberToObject(d, "rssi", ads[i].rssi);
        if (ads[i].name[0]) cJSON_AddStringToObject(d, "name", ads[i].name);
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

static esp_err_t compare_chunk(void *ctx, const char *data, size_t len)
{
    stream_check_t *check = ctx;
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
                           size_t n)
{
    char *want = reference(host, uptime_s, free_heap, ads, n);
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
    TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(&batch, compare_chunk, &check));
    TEST_ASSERT_EQUAL_UINT(0, check.remaining);
    free(want);
    free(got);
}

static void assert_same(uint32_t uptime_s, uint32_t free_heap, const espos_ble_adv_t *ads, size_t n)
{
    assert_same_as(GW_HOST, uptime_s, free_heap, ads, n);
}

static espos_ble_adv_t adv(const char *addr, int8_t rssi, const char *name, size_t payload)
{
    espos_ble_adv_t a;
    memset(&a, 0, sizeof(a));
    snprintf(a.address, sizeof(a.address), "%s", addr);
    a.rssi = rssi;
    if (name) snprintf(a.name, sizeof(a.name), "%s", name);
    a.adv_data_len = (uint8_t)payload;
    for (size_t i = 0; i < payload; i++) a.adv_data[i] = (uint8_t)(i * 37 + 11);
    return a;
}

TEST_CASE("an empty batch matches cJSON", "[adv_body]")
{
    assert_same(0, 0, NULL, 0);
    char *got = build(12, 34567, NULL, 0);
    TEST_ASSERT_EQUAL_STRING("{\"gateway_id\":\"" GW_MAC "\",\"mac\":\"" GW_MAC "\",\"hostname\":\"" GW_HOST "\","
                             "\"uptime\":12,"
                             "\"free_heap\":34567,\"devices\":[]}",
                             got);
    free(got);
}

TEST_CASE("a mixed batch matches cJSON", "[adv_body]")
{
    espos_ble_adv_t ads[] = {
        adv("C6:F3:B6:A4:35:22", -71, "620 ER Port Bat", 27),
        adv("AA:BB:CC:DD:EE:01", -40, NULL, ESPOS_BLE_ADV_DATA_MAX), /* no name, full payload */
        adv("AA:BB:CC:DD:EE:02", -100, "Ruuvi 1A2B", 0),            /* name, no payload */
        adv("AA:BB:CC:DD:EE:03", 0, NULL, 0),                         /* neither */
        adv("AA:BB:CC:DD:EE:04", -128, "x", 1),
    };
    assert_same(86399, 41234, ads, sizeof(ads) / sizeof(ads[0]));
}

TEST_CASE("names escape like cJSON, control bytes and quotes included", "[adv_body]")
{
    espos_ble_adv_t ads[10];
    size_t n = 0;
    /* every control byte, eight per name */
    for (int c = 1; c < 0x20; c += 8) {
        ads[n] = adv("AA:BB:CC:DD:EE:10", -60, NULL, 3);
        for (int k = 0; k < 8 && c + k < 0x20; k++) ads[n].name[k] = (char)(c + k);
        n++;
    }
    ads[n++] = adv("AA:BB:CC:DD:EE:11", -61, "say \"hi\" \\ / back", 2);
    ads[n++] = adv("AA:BB:CC:DD:EE:12", -62, "del\x7f", 2);
    ads[n++] = adv("AA:BB:CC:DD:EE:13", -63, "K\xc3\xbchlschrank", 2); /* UTF-8 passes through */
    ads[n++] = adv("AA:BB:CC:DD:EE:14", -64, "\x80\xfe\xff", 2);        /* and so does what is not */
    ads[n] = adv("AA:BB:CC:DD:EE:15", -65, NULL, 2);
    memset(ads[n].name, 'N', ESPOS_BLE_NAME_MAX - 1); /* longest name the backend keeps */
    n++;
    TEST_ASSERT_LESS_OR_EQUAL_UINT(sizeof(ads) / sizeof(ads[0]), n);
    assert_same(1, 2, ads, n);
}

TEST_CASE("large counters print as integers like cJSON", "[adv_body]")
{
    espos_ble_adv_t a = adv("AA:BB:CC:DD:EE:20", 127, "n", 1);
    assert_same(2147483647u, 33554432u, &a, 1);
}

TEST_CASE("a short buffer gets a terminated prefix and the full length", "[adv_body]")
{
    espos_ble_adv_t ads[] = {
        adv("AA:BB:CC:DD:EE:30", -50, "a\"b", 5),
        adv("AA:BB:CC:DD:EE:31", -51, NULL, 5),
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
    espos_ble_adv_t a = adv("AA:BB:CC:DD:EE:40", -70, "n", 2);
    assert_same_as(NULL, 5, 6, &a, 1);
    assert_same_as("", 5, 6, &a, 1);
    char *got = build_as(NULL, 5, 6, NULL, 0);
    TEST_ASSERT_NULL(strstr(got, "hostname"));
    free(got);
}

TEST_CASE("the default hostname and a 32-character one match cJSON", "[adv_body]")
{
    espos_ble_adv_t a = adv("AA:BB:CC:DD:EE:41", -70, NULL, 2);
    assert_same_as("espos-1a2b", 5, 6, &a, 1);
    assert_same_as("abcdefghijklmnopqrstuvwxyz-01234", 5, 6, &a, 1);
}

TEST_CASE("a full batch streams in pieces and stops at the first failed write", "[adv_body]")
{
    espos_ble_adv_t ads[40];
    for (size_t i = 0; i < 40; i++) {
        ads[i] = adv("AA:BB:CC:DD:EE:FF", -80, "a\\\"b", ESPOS_BLE_ADV_DATA_MAX);
    }
    espos_ble_adv_batch_t batch = { .gateway_mac = GW_MAC, .hostname = GW_HOST, .ads = ads, .n = 40 };
    char *want = build(0, 0, ads, 40);
    stream_check_t check = { .want = want, .remaining = strlen(want) };
    TEST_ASSERT_EQUAL_UINT(check.remaining, espos_ble_adv_body(NULL, 0, &batch));
    TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(&batch, compare_chunk, &check));
    TEST_ASSERT_EQUAL_UINT(0, check.remaining);
    TEST_ASSERT_GREATER_THAN_UINT(1, check.calls);
    check = (stream_check_t) { .want = want, .remaining = strlen(want), .fail_on = 2 };
    TEST_ASSERT_EQUAL(ESP_FAIL, espos_ble_adv_stream(&batch, compare_chunk, &check));
    TEST_ASSERT_EQUAL_UINT(2, check.calls);
    free(want);
}

TEST_CASE("a stream ending exactly on a chunk boundary emits no empty tail", "[adv_body]")
{
    /* The three bodies differ by one name byte on either side of 256. */
    const char *names[] = { "ab", "abc", "abcd" };
    for (size_t i = 0; i < 3; i++) {
        espos_ble_adv_t a = adv("AA:BB:CC:DD:EE:FF", -80, names[i], 34);
        espos_ble_adv_batch_t batch = { .gateway_mac = GW_MAC, .hostname = GW_HOST, .ads = &a, .n = 1 };
        char *want = reference(GW_HOST, 0, 0, &a, 1);
        stream_check_t check = { .want = want, .remaining = strlen(want) };
        TEST_ASSERT_EQUAL_UINT(255 + i, check.remaining);
        TEST_ASSERT_EQUAL_UINT(check.remaining, espos_ble_adv_body(NULL, 0, &batch));
        TEST_ASSERT_EQUAL(ESP_OK, espos_ble_adv_stream(&batch, compare_chunk, &check));
        TEST_ASSERT_EQUAL_UINT(0, check.remaining);
        TEST_ASSERT_EQUAL_UINT(i == 2 ? 2 : 1, check.calls);
        free(want);
    }
}
