/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The address types the GATT connect uses. A random-address peripheral has to
 * be connected as random, or it never answers; anything the scan has not seen
 * as non-public is public.
 */
#include <string.h>

#include "ble_proto.h"
#include "unity.h"

static const uint8_t kRandom[6] = { 0xC6, 0xF3, 0xB6, 0xA4, 0x35, 0x22 };
static const uint8_t kPublic[6] = { 0x40, 0xCB, 0xC0, 0xC0, 0x95, 0x40 };

static void addr_n(uint8_t out[6], int n)
{
    memset(out, 0, 6);
    out[0] = 0xC0;
    out[4] = (uint8_t)(n >> 8);
    out[5] = (uint8_t)n;
}

TEST_CASE("an address the scan never saw is public", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    TEST_ASSERT_EQUAL_UINT8(ESPOS_BLE_ADDR_TYPE_PUBLIC, espos_ble_addr_types_get(&t, kRandom));
}

TEST_CASE("a random advertiser is remembered as random", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    espos_ble_addr_types_note(&t, kRandom, 1);
    TEST_ASSERT_EQUAL_UINT8(1, espos_ble_addr_types_get(&t, kRandom));
    TEST_ASSERT_EQUAL_UINT8(ESPOS_BLE_ADDR_TYPE_PUBLIC, espos_ble_addr_types_get(&t, kPublic));
}

TEST_CASE("public advertisers take no slot", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    espos_ble_addr_types_note(&t, kRandom, 1);
    uint8_t a[6];
    for (int i = 0; i < 10 * ESPOS_BLE_ADDR_TYPES_MAX; i++) {
        addr_n(a, i);
        espos_ble_addr_types_note(&t, a, ESPOS_BLE_ADDR_TYPE_PUBLIC);
    }
    TEST_ASSERT_EQUAL_UINT8(1, espos_ble_addr_types_get(&t, kRandom));
}

TEST_CASE("a later public report for the same bytes wins", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    espos_ble_addr_types_note(&t, kRandom, 1);
    espos_ble_addr_types_note(&t, kRandom, ESPOS_BLE_ADDR_TYPE_PUBLIC);
    TEST_ASSERT_EQUAL_UINT8(ESPOS_BLE_ADDR_TYPE_PUBLIC, espos_ble_addr_types_get(&t, kRandom));
}

TEST_CASE("the type is updated in place", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    espos_ble_addr_types_note(&t, kRandom, 1);
    espos_ble_addr_types_note(&t, kRandom, 3);
    TEST_ASSERT_EQUAL_UINT8(3, espos_ble_addr_types_get(&t, kRandom));
    int used = 0;
    for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) used += t.slot[i].used;
    TEST_ASSERT_EQUAL_INT(1, used);
}

TEST_CASE("a full table drops the address seen least recently", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    uint8_t a[6];
    for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) {
        addr_n(a, i);
        espos_ble_addr_types_note(&t, a, 1);
    }
    /* The sensor keeps advertising; address 1 goes quiet. */
    addr_n(a, 0);
    espos_ble_addr_types_note(&t, a, 1);
    addr_n(a, 1000);
    espos_ble_addr_types_note(&t, a, 1);

    addr_n(a, 0);
    TEST_ASSERT_EQUAL_UINT8(1, espos_ble_addr_types_get(&t, a));
    addr_n(a, 1);
    TEST_ASSERT_EQUAL_UINT8(ESPOS_BLE_ADDR_TYPE_PUBLIC, espos_ble_addr_types_get(&t, a));
    addr_n(a, 1000);
    TEST_ASSERT_EQUAL_UINT8(1, espos_ble_addr_types_get(&t, a));
}

TEST_CASE("eviction stays right when the counter wraps", "[addr_types]")
{
    espos_ble_addr_types_t t = { 0 };
    t.tick = UINT32_MAX - 3;
    uint8_t a[6];
    for (int i = 0; i < ESPOS_BLE_ADDR_TYPES_MAX; i++) {
        addr_n(a, i);
        espos_ble_addr_types_note(&t, a, 1);
    }
    /* Address 0 was noted before the wrap and is the oldest. */
    addr_n(a, 2000);
    espos_ble_addr_types_note(&t, a, 1);
    addr_n(a, 0);
    TEST_ASSERT_EQUAL_UINT8(ESPOS_BLE_ADDR_TYPE_PUBLIC, espos_ble_addr_types_get(&t, a));
    addr_n(a, 1);
    TEST_ASSERT_EQUAL_UINT8(1, espos_ble_addr_types_get(&t, a));
}
