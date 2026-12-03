/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "unity.h"
#include "sntp_slots.h"

/* The layout of lwIP's SNTP slots (sntp_slots.c): what port_idf.c writes on
 * arming and on every DHCP acknowledgement. */

#define SLOTS 3

/* Distinct usable addresses: their first byte in memory is 0xc0 or 0x01,
 * whichever the host's byte order, and either is a unicast first octet. */
#define LEASE_A 0x0101a8c0u
#define LEASE_B 0x0201a8c0u
#define LEASE_C 0x0301a8c0u
#define ANY     0x00000000u
#define BCAST   0xffffffffu

/* The first octet decides, and it is the first byte in memory (network byte
 * order), so these spell out the bytes. */
static uint32_t ip(uint8_t a, uint8_t b, uint8_t c, uint8_t d)
{
    uint32_t v;
    const uint8_t bytes[4] = { a, b, c, d };
    memcpy(&v, bytes, sizeof(v));
    return v;
}
#define LOOPBACK ip(127, 0, 0, 1)
#define MCAST    ip(224, 0, 1, 1)
#define ZERO_NET ip(0, 1, 2, 3)

static const char NAME0[] = "pool.ntp.org";
static const char NAME1[] = "time.example";
static const char *const NAMES[] = { NAME0, NAME1 };

static const espos_time_slot_t EMPTY = { 0 };

static espos_time_slot_t addr(uint32_t a)
{
    return (espos_time_slot_t) { .addr = a };
}

static espos_time_slot_t named(const char *n)
{
    return (espos_time_slot_t) { .name = n };
}

static void assert_slot(espos_time_slot_t want, espos_time_slot_t got, int i)
{
    char msg[32];
    snprintf(msg, sizeof(msg), "slot %d", i);
    TEST_ASSERT_FALSE_MESSAGE(got.other, msg);
    TEST_ASSERT_EQUAL_PTR_MESSAGE(want.name, got.name, msg);
    TEST_ASSERT_EQUAL_HEX32_MESSAGE(want.addr, got.addr, msg);
}

static void assert_slots(const espos_time_slot_t *want, const espos_time_slot_t *got, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        assert_slot(want[i], got[i], (int)i);
    }
}

TEST_CASE("arming with empty slots puts the names first", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { EMPTY, EMPTY, EMPTY };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, NULL, 0, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("arming after a lease keeps its server in front, from_dhcp on", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { addr(LEASE_A), EMPTY, EMPTY };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, NULL, 0, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("arming with from_dhcp off drops an earlier lease server", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { addr(LEASE_A), EMPTY, EMPTY };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, NULL, 0, false, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("from_dhcp off ignores an acknowledgement's servers", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    const uint32_t ack[] = { LEASE_A };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, ack, 1, false, NAMES, 2, out));
    assert_slots(cur, out, SLOTS);
}

TEST_CASE("an acknowledgement's server goes in front of the names", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    const uint32_t ack[] = { LEASE_A };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, ack, 1, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("an acknowledgement with no server keeps the last lease's", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    espos_time_slot_t out[SLOTS];
    /* lwIP passes its own array with num 0; the pointer is not NULL. */
    const uint32_t none[1] = { 0 };
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, none, 0, true, NAMES, 2, out));
    assert_slots(cur, out, SLOTS);
}

TEST_CASE("a renewal that changes nothing rewrites no slot", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    const uint32_t ack[] = { LEASE_A };
    espos_time_slot_t out[SLOTS];
    espos_time_slots_layout(cur, SLOTS, ack, 1, true, NAMES, 2, out);
    for (size_t i = 0; i < SLOTS; i++) {
        TEST_ASSERT_FALSE(espos_time_slot_differs(&cur[i], &out[i]));
    }
}

TEST_CASE("0.0.0.0 in front of a usable lease server is skipped", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    const uint32_t ack[] = { ANY, LEASE_B };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, ack, 2, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_B), named(NAME0), named(NAME1) };
    assert_slots(want, out, SLOTS);

    /* And the next acknowledgement without servers still finds it. */
    espos_time_slot_t again[SLOTS];
    espos_time_slots_layout(out, SLOTS, ack, 0, true, NAMES, 2, again);
    assert_slots(want, again, SLOTS);
}

TEST_CASE("an acknowledgement with only unusable servers keeps the last lease's", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    const uint32_t ack[] = { ANY, BCAST };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, ack, 2, true, NAMES, 2, out));
    assert_slots(cur, out, SLOTS);
}

TEST_CASE("unusable servers between usable ones keep the order", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { EMPTY, EMPTY, EMPTY };
    const uint32_t ack[] = { LEASE_C, BCAST, ANY, LEASE_A };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(1, espos_time_slots_layout(cur, SLOTS, ack, 4, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_C), addr(LEASE_A), named(NAME0) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("loopback, multicast and repeated servers are skipped", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { EMPTY, EMPTY, EMPTY };
    const uint32_t ack[] = { LOOPBACK, MCAST, LEASE_A, LEASE_A, ZERO_NET };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, ack, 5, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_A), named(NAME0), named(NAME1) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("arming keeps a lease server lwIP placed behind 0.0.0.0", "[time][slots]")
{
    /* Before the client is armed, lwIP's own dhcp_set_ntp_servers() writes an
     * ACK's list as it came. */
    espos_time_slot_t cur[SLOTS] = { EMPTY, addr(LEASE_B), EMPTY };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, NULL, 0, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_B), named(NAME0), named(NAME1) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("a lease that shrinks gives its slots back to the names", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { EMPTY, EMPTY, EMPTY };
    const uint32_t two[] = { LEASE_A, LEASE_B };
    espos_time_slot_t first[SLOTS];
    TEST_ASSERT_EQUAL(1, espos_time_slots_layout(cur, SLOTS, two, 2, true, NAMES, 2, first));
    const espos_time_slot_t want1[SLOTS] = { addr(LEASE_A), addr(LEASE_B), named(NAME0) };
    assert_slots(want1, first, SLOTS);

    const uint32_t one[] = { LEASE_C };
    espos_time_slot_t second[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(first, SLOTS, one, 1, true, NAMES, 2, second));
    const espos_time_slot_t want2[SLOTS] = { addr(LEASE_C), named(NAME0), named(NAME1) };
    assert_slots(want2, second, SLOTS);
}

TEST_CASE("a lease that fills every slot leaves the names out", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { EMPTY, EMPTY, EMPTY };
    const uint32_t ack[] = { LEASE_A, LEASE_B, LEASE_C, LEASE_A };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(0, espos_time_slots_layout(cur, SLOTS, ack, 4, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { addr(LEASE_A), addr(LEASE_B), addr(LEASE_C) };
    assert_slots(want, out, SLOTS);
}

TEST_CASE("a firmware with one slot keeps the first name only", "[time][slots]")
{
    espos_time_slot_t cur[1] = { EMPTY };
    espos_time_slot_t out[1];
    TEST_ASSERT_EQUAL(1, espos_time_slots_layout(cur, 1, NULL, 0, false, NAMES, 2, out));
    assert_slot(named(NAME0), out[0], 0);
}

TEST_CASE("the last-lease scan stops at a name or a foreign slot", "[time][slots]")
{
    espos_time_slot_t cur[SLOTS] = { named(NAME0), addr(LEASE_A), EMPTY };
    espos_time_slot_t out[SLOTS];
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(cur, SLOTS, NULL, 0, true, NAMES, 2, out));
    const espos_time_slot_t want[SLOTS] = { named(NAME0), named(NAME1), EMPTY };
    assert_slots(want, out, SLOTS);

    espos_time_slot_t foreign[SLOTS] = { { .other = true }, EMPTY, EMPTY };
    TEST_ASSERT_EQUAL(2, espos_time_slots_layout(foreign, SLOTS, NULL, 0, true, NAMES, 2, out));
    assert_slots(want, out, SLOTS);
    TEST_ASSERT_TRUE(espos_time_slot_differs(&foreign[0], &out[0]));
}

TEST_CASE("slot comparison: names by pointer, addresses by value", "[time][slots]")
{
    espos_time_slot_t a = named(NAME0);
    espos_time_slot_t b = named(NAME0);
    espos_time_slot_t c = named(NAME1);
    TEST_ASSERT_FALSE(espos_time_slot_differs(&a, &b));
    TEST_ASSERT_TRUE(espos_time_slot_differs(&a, &c));

    espos_time_slot_t x = addr(LEASE_A);
    espos_time_slot_t y = addr(LEASE_A);
    espos_time_slot_t z = addr(LEASE_B);
    TEST_ASSERT_FALSE(espos_time_slot_differs(&x, &y));
    TEST_ASSERT_TRUE(espos_time_slot_differs(&x, &z));
    TEST_ASSERT_TRUE(espos_time_slot_differs(&x, &a));
    TEST_ASSERT_TRUE(espos_time_slot_differs(&x, &EMPTY));
    TEST_ASSERT_FALSE(espos_time_slot_differs(&EMPTY, &EMPTY));

    espos_time_slot_t o = { .other = true };
    TEST_ASSERT_TRUE(espos_time_slot_differs(&o, &o));
}
