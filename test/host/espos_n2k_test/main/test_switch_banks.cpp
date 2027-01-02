/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Switching a bank from a panel of our own. The expected bytes are
 * canboatjs's encoding of the same commands: 127502 as any MFD sends it, and
 * the 126208 command signalk-n2k-switching sends a Maretron DCR100.
 */
#include <cstring>
#include <vector>

#include "espos_n2k/switch_banks.h"
#include "unity.h"

using espos_n2k::SwitchBanks;

namespace
{

tN2kMsg message(unsigned long pgn, uint8_t source, const std::vector<uint8_t> &bytes)
{
    tN2kMsg msg;
    msg.SetPGN(pgn);
    msg.Source = source;
    memcpy(msg.Data, bytes.data(), bytes.size());
    msg.DataLen = static_cast<int>(bytes.size());
    return msg;
}

// An address claim whose NAME carries `maker` in bits 21..31.
tN2kMsg claim(uint8_t source, uint16_t maker)
{
    const uint32_t low = (static_cast<uint32_t>(maker) << 21) | 0x1234;
    return message(60928, source,
                   { static_cast<uint8_t>(low), static_cast<uint8_t>(low >> 8), static_cast<uint8_t>(low >> 16),
                     static_cast<uint8_t>(low >> 24), 0x00, 0x82, 0x1e, 0xc0 });
}

tN2kMsg bank_status(uint8_t source, uint8_t bank)
{
    return message(127501, source, { bank, 0x11, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });
}

void expect_bytes(const tN2kMsg &msg, const std::vector<uint8_t> &bytes)
{
    TEST_ASSERT_EQUAL_INT(static_cast<int>(bytes.size()), msg.DataLen);
    TEST_ASSERT_EQUAL_HEX8_ARRAY(bytes.data(), msg.Data, bytes.size());
}

}  // namespace

TEST_CASE("an unknown bank is switched with 127502 alone", "[switch_banks]")
{
    static SwitchBanks banks;
    tN2kMsg out[2];
    TEST_ASSERT_EQUAL_UINT(1, banks.commands(3, 4, true, out));
    TEST_ASSERT_EQUAL_UINT32(127502, out[0].PGN);
    TEST_ASSERT_EQUAL_UINT8(3, out[0].Priority);
    expect_bytes(out[0], { 0x03, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });

    TEST_ASSERT_EQUAL_UINT(1, banks.commands(3, 1, false, out));
    expect_bytes(out[0], { 0x03, 0xfc, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });

    TEST_ASSERT_EQUAL_UINT(0, banks.commands(3, 0, true, out));
    TEST_ASSERT_EQUAL_UINT(0, banks.commands(3, 29, true, out));
    TEST_ASSERT_EQUAL_UINT(0, banks.commands(253, 1, true, out));
}

TEST_CASE("a Maretron bank also gets the 126208 command", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(35, 3));
    tN2kMsg out[2];
    // Not known yet to be Maretron.
    TEST_ASSERT_EQUAL_UINT(1, banks.commands(3, 4, true, out));

    banks.observe(claim(35, espos_n2k::kMaretronManufacturer));
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(3, &b));
    TEST_ASSERT_EQUAL_UINT8(35, b.source);
    TEST_ASSERT_EQUAL_UINT16(137, b.manufacturer);

    TEST_ASSERT_EQUAL_UINT(2, banks.commands(3, 4, true, out));
    TEST_ASSERT_EQUAL_UINT32(127502, out[0].PGN);
    TEST_ASSERT_EQUAL_UINT32(126208, out[1].PGN);
    TEST_ASSERT_EQUAL_UINT8(35, out[1].Destination);
    expect_bytes(out[1], { 0x01, 0x0d, 0xf2, 0x01, 0xf8, 0x02, 0x01, 0x03, 0x05, 0x01 });

    TEST_ASSERT_EQUAL_UINT(2, banks.commands(3, 4, false, out));
    expect_bytes(out[1], { 0x01, 0x0d, 0xf2, 0x01, 0xf8, 0x02, 0x01, 0x03, 0x05, 0x00 });
}

TEST_CASE("another maker's bank stays on 127502", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(40, 0));
    banks.observe(claim(40, 717));  // Yacht Devices
    tN2kMsg out[2];
    TEST_ASSERT_EQUAL_UINT(1, banks.commands(0, 1, true, out));
}

TEST_CASE("a bank that moves address is asked about again", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(35, 3));
    banks.observe(claim(35, espos_n2k::kMaretronManufacturer));
    tN2kMsg req;
    TEST_ASSERT_FALSE(banks.take_claim_request(&req));

    banks.observe(bank_status(36, 3));
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(3, &b));
    TEST_ASSERT_EQUAL_UINT8(36, b.source);
    TEST_ASSERT_EQUAL_UINT16(SwitchBanks::kUnknownManufacturer, b.manufacturer);
    tN2kMsg out[2];
    TEST_ASSERT_EQUAL_UINT(1, banks.commands(3, 1, true, out));

    TEST_ASSERT_TRUE(banks.take_claim_request(&req));
    TEST_ASSERT_EQUAL_UINT32(59904, req.PGN);
    TEST_ASSERT_EQUAL_UINT8(36, req.Destination);
    expect_bytes(req, { 0x00, 0xee, 0x00 });
}

TEST_CASE("one claim request per device, until a claim answers", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(35, 1));
    banks.observe(bank_status(35, 2));
    banks.observe(bank_status(41, 5));
    tN2kMsg req;
    TEST_ASSERT_TRUE(banks.take_claim_request(&req));
    TEST_ASSERT_EQUAL_UINT8(35, req.Destination);
    TEST_ASSERT_TRUE(banks.take_claim_request(&req));
    TEST_ASSERT_EQUAL_UINT8(41, req.Destination);
    TEST_ASSERT_FALSE(banks.take_claim_request(&req));

    banks.observe(claim(35, espos_n2k::kMaretronManufacturer));
    tN2kMsg out[2];
    TEST_ASSERT_EQUAL_UINT(2, banks.commands(1, 1, true, out));
    TEST_ASSERT_EQUAL_UINT(2, banks.commands(2, 1, true, out));
    TEST_ASSERT_EQUAL_UINT(1, banks.commands(5, 1, true, out));
}

TEST_CASE("a full table keeps the banks it has", "[switch_banks]")
{
    static SwitchBanks banks;
    for (uint8_t i = 0; i < SwitchBanks::kMaxBanks; ++i) banks.observe(bank_status(50, i));
    banks.observe(bank_status(50, 200));
    TEST_ASSERT_FALSE(banks.find(200, nullptr));
    TEST_ASSERT_TRUE(banks.find(SwitchBanks::kMaxBanks - 1, nullptr));
    // Null source and a claim without a NAME change nothing.
    banks.observe(bank_status(254, 201));
    TEST_ASSERT_FALSE(banks.find(201, nullptr));
    banks.observe(message(60928, 50, { 0x01 }));
}
