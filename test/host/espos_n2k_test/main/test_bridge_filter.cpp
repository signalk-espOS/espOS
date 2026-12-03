/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * The bridge's per-direction filter and the identifier fields it reads. A
 * wrong PGN here silently splits one network in two, or lets through the
 * traffic the filter exists to hold back.
 */
#include "espos_n2k/bridge_filter.h"
#include "espos_n2k/pgn.h"
#include "unity.h"

using espos_n2k::BridgeFilter;
using espos_n2k::CanFrame;
using espos_n2k::FilterMode;

namespace
{

/// A 29-bit identifier from its fields; for PDU1 PGNs `dest` goes into PS.
uint32_t make_id(uint8_t prio, uint32_t pgn, uint8_t src,
                 uint8_t dest = 0xFF)
{
    uint32_t id = (uint32_t)prio << 26 | (pgn & 0x3FFFF) << 8 | src;
    if (((pgn >> 8) & 0xFF) < 240) id |= (uint32_t)dest << 8;
    return id;
}

CanFrame frame(uint32_t pgn, uint8_t src, uint8_t dest = 0xFF)
{
    CanFrame f;
    f.id = make_id(2, pgn, src, dest);
    f.extended = true;
    f.dlc = 8;
    return f;
}

}  // namespace

TEST_CASE("PGN, source and destination come out of the identifier", "[bridge]")
{
    /* 129025 position rapid update from 35: PDU2, broadcast. */
    const uint32_t pos = make_id(2, 129025, 35);
    TEST_ASSERT_EQUAL_UINT32(129025, espos_n2k::pgn_of(pos));
    TEST_ASSERT_EQUAL_UINT8(35, espos_n2k::source_of(pos));
    TEST_ASSERT_EQUAL_UINT8(0xFF, espos_n2k::destination_of(pos));
    TEST_ASSERT_EQUAL_UINT8(2, espos_n2k::priority_of(pos));

    /* 59904 ISO request to 12: PDU1, the destination is not part of the PGN. */
    const uint32_t req = make_id(6, 59904, 35, 12);
    TEST_ASSERT_EQUAL_UINT32(59904, espos_n2k::pgn_of(req));
    TEST_ASSERT_EQUAL_UINT8(12, espos_n2k::destination_of(req));
    TEST_ASSERT_EQUAL_UINT32(espos_n2k::pgn_of(make_id(6, 59904, 35, 13)),
                             espos_n2k::pgn_of(req));

    /* 126208 group function lives on data page 1: still PDU1 (PF 237). */
    TEST_ASSERT_EQUAL_UINT32(126208,
                             espos_n2k::pgn_of(make_id(3, 126208, 1, 40)));
}

TEST_CASE("pass-all lets everything through", "[bridge]")
{
    BridgeFilter f;
    TEST_ASSERT_TRUE(f.pass(frame(129025, 35)));
    CanFrame std11;
    std11.id = 0x123;
    std11.extended = false;
    TEST_ASSERT_TRUE(f.pass(std11));
}

TEST_CASE("an allow list passes only listed PGNs", "[bridge]")
{
    BridgeFilter f;
    f.mode = FilterMode::kAllowList;
    TEST_ASSERT_TRUE(f.add_pgn(129025));
    TEST_ASSERT_TRUE(f.add_pgn(127250));
    TEST_ASSERT_TRUE(f.pass(frame(129025, 35)));
    TEST_ASSERT_TRUE(f.pass(frame(127250, 4)));
    TEST_ASSERT_FALSE(f.pass(frame(130306, 35)));
}

TEST_CASE("an empty allow list passes nothing, an empty block list blocks nothing",
          "[bridge]")
{
    BridgeFilter allow;
    allow.mode = FilterMode::kAllowList;
    TEST_ASSERT_FALSE(allow.pass(frame(129025, 35)));

    BridgeFilter block;
    block.mode = FilterMode::kBlockList;
    TEST_ASSERT_TRUE(block.pass(frame(129025, 35)));
}

TEST_CASE("a block list holds back listed PGNs only", "[bridge]")
{
    BridgeFilter f;
    f.mode = FilterMode::kBlockList;
    f.add_pgn(129038);  // AIS class A position
    TEST_ASSERT_FALSE(f.pass(frame(129038, 43)));
    TEST_ASSERT_TRUE(f.pass(frame(129025, 35)));
}

TEST_CASE("a source list narrows the PGN list", "[bridge]")
{
    BridgeFilter f;
    f.mode = FilterMode::kBlockList;
    f.add_pgn(129025);
    f.add_source(35);
    TEST_ASSERT_FALSE(f.pass(frame(129025, 35)));  // that GPS is held back
    TEST_ASSERT_TRUE(f.pass(frame(129025, 36)));   // another GPS is not
    TEST_ASSERT_TRUE(f.pass(frame(130306, 35)));   // nor its other PGNs

    BridgeFilter only_src;
    only_src.mode = FilterMode::kAllowList;
    only_src.add_source(35);
    TEST_ASSERT_TRUE(only_src.pass(frame(130306, 35)));
    TEST_ASSERT_FALSE(only_src.pass(frame(130306, 36)));
}

TEST_CASE("network management crosses whatever the filter says", "[bridge]")
{
    BridgeFilter f;
    f.mode = FilterMode::kAllowList;
    f.add_pgn(129025);
    TEST_ASSERT_TRUE(f.pass(frame(60928, 35)));        // address claim
    TEST_ASSERT_TRUE(f.pass(frame(59904, 35, 12)));    // ISO request
    TEST_ASSERT_TRUE(f.pass(frame(59392, 12, 35)));    // ISO acknowledgement
    TEST_ASSERT_TRUE(f.pass(frame(60416, 35, 12)));    // TP connection
    TEST_ASSERT_TRUE(f.pass(frame(60160, 35, 12)));    // TP data
    TEST_ASSERT_TRUE(f.pass(frame(126996, 35)));       // product information

    BridgeFilter block;
    block.mode = FilterMode::kBlockList;
    block.add_pgn(60928);
    TEST_ASSERT_TRUE(block.pass(frame(60928, 35)));
}

TEST_CASE("11-bit frames are never listed", "[bridge]")
{
    CanFrame std11;
    std11.id = 0x123;
    std11.extended = false;

    BridgeFilter allow;
    allow.mode = FilterMode::kAllowList;
    allow.add_source(0x23);
    TEST_ASSERT_FALSE(allow.pass(std11));

    BridgeFilter block;
    block.mode = FilterMode::kBlockList;
    block.add_source(0x23);
    TEST_ASSERT_TRUE(block.pass(std11));
}

TEST_CASE("lists refuse out-of-range values and stop when full", "[bridge]")
{
    BridgeFilter f;
    TEST_ASSERT_FALSE(f.add_pgn(0x40000));
    TEST_ASSERT_FALSE(f.add_pgn(59905));  // PDU1 with a destination byte
    TEST_ASSERT_TRUE(f.add_pgn(61184));   // PDU1 proprietary, low byte 0
    TEST_ASSERT_TRUE(f.add_pgn(129025));
    TEST_ASSERT_TRUE(f.add_pgn(129025));  // again: not an error, not a copy
    TEST_ASSERT_EQUAL(2, f.pgn_count());
    for (uint32_t p = 0x100; f.pgn_count() < BridgeFilter::kMaxPgns; p += 0x100) {
        TEST_ASSERT_TRUE(f.add_pgn(p));
    }
    TEST_ASSERT_FALSE(f.add_pgn(130306));
}

TEST_CASE("PGN and source lists parse from settings text", "[bridge]")
{
    BridgeFilter f;
    TEST_ASSERT_TRUE(f.parse_pgns("129025, 129026 129029,127250"));
    TEST_ASSERT_EQUAL(4, f.pgn_count());
    TEST_ASSERT_EQUAL_UINT32(129029, f.pgn(2));
    TEST_ASSERT_TRUE(f.parse_pgns(""));
    TEST_ASSERT_EQUAL(0, f.pgn_count());
    TEST_ASSERT_TRUE(f.parse_pgns(nullptr));

    TEST_ASSERT_TRUE(f.parse_sources(" 35,1 "));
    TEST_ASSERT_EQUAL(2, f.source_count());
    TEST_ASSERT_EQUAL_UINT8(1, f.source(1));
}

TEST_CASE("a bad token leaves the list empty instead of half-applied", "[bridge]")
{
    BridgeFilter f;
    f.add_pgn(129025);
    TEST_ASSERT_FALSE(f.parse_pgns("129025, 12x9026"));
    TEST_ASSERT_EQUAL(0, f.pgn_count());
    TEST_ASSERT_FALSE(f.parse_pgns("-5"));
    TEST_ASSERT_FALSE(f.parse_pgns("262144"));  // 0x40000
    TEST_ASSERT_FALSE(f.parse_sources("256"));
    TEST_ASSERT_EQUAL(0, f.source_count());
}

TEST_CASE("filter modes round-trip through their names", "[bridge]")
{
    FilterMode m = FilterMode::kPassAll;
    TEST_ASSERT_TRUE(espos_n2k::parse_filter_mode("allow", &m));
    TEST_ASSERT_TRUE(m == FilterMode::kAllowList);
    TEST_ASSERT_EQUAL_STRING("allow", espos_n2k::filter_mode_name(m));
    TEST_ASSERT_TRUE(espos_n2k::parse_filter_mode("block", &m));
    TEST_ASSERT_EQUAL_STRING("block", espos_n2k::filter_mode_name(m));
    TEST_ASSERT_FALSE(espos_n2k::parse_filter_mode("bogus", &m));
    TEST_ASSERT_TRUE(m == FilterMode::kBlockList);
}
