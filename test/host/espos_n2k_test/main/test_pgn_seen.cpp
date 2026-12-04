/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * What a bridge reports a bus carries, which is what a settings page offers to
 * filter. A miscount here shows PGNs the bus does not carry, or hides ones it
 * does.
 */
#include "espos_n2k/pgn_seen.h"
#include "unity.h"

using espos_n2k::PgnSeenTable;
using espos_n2k::SeenPgn;

TEST_CASE("each PGN is one entry, counted with its filtered share", "[pgn_seen]")
{
    static PgnSeenTable t;
    t.clear();
    t.record(129025, 10, false, 100);
    t.record(127245, 20, true, 200);
    t.record(129025, 11, true, 300);
    TEST_ASSERT_EQUAL_UINT(2, t.size());

    const SeenPgn pos = t.at(0);
    TEST_ASSERT_EQUAL_UINT32(129025, pos.pgn);
    TEST_ASSERT_EQUAL_UINT32(2, pos.frames);
    TEST_ASSERT_EQUAL_UINT32(1, pos.filtered);
    TEST_ASSERT_EQUAL_UINT8(11, pos.last_source);
    TEST_ASSERT_EQUAL_INT64(300, pos.last_us);

    const SeenPgn rudder = t.at(1);
    TEST_ASSERT_EQUAL_UINT32(127245, rudder.pgn);
    TEST_ASSERT_EQUAL_UINT32(1, rudder.frames);
    TEST_ASSERT_EQUAL_UINT32(1, rudder.filtered);
}

TEST_CASE("a full table keeps its entries and counts the rest", "[pgn_seen]")
{
    static PgnSeenTable t;
    t.clear();
    for (uint32_t i = 0; i < PgnSeenTable::kMaxPgns; ++i) t.record(0x1F000 + i, 1, false, i);
    TEST_ASSERT_EQUAL_UINT(PgnSeenTable::kMaxPgns, t.size());
    TEST_ASSERT_EQUAL_UINT32(0, t.overflow());

    t.record(0x1FF00, 1, false, 1000);
    t.record(0x1FF01, 1, false, 1001);
    t.record(0x1F000, 1, false, 1002);  // already listed: still counted
    TEST_ASSERT_EQUAL_UINT(PgnSeenTable::kMaxPgns, t.size());
    TEST_ASSERT_EQUAL_UINT32(2, t.overflow());
    TEST_ASSERT_EQUAL_UINT32(2, t.at(0).frames);
}

TEST_CASE("an index past the end and clear() give empty entries", "[pgn_seen]")
{
    static PgnSeenTable t;
    t.clear();
    t.record(130306, 5, false, 1);
    TEST_ASSERT_EQUAL_UINT32(0, t.at(1).pgn);
    t.clear();
    TEST_ASSERT_EQUAL_UINT(0, t.size());
    TEST_ASSERT_EQUAL_UINT32(0, t.overflow());
}
