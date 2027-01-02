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

// What commands() hands over, in order.
std::vector<tN2kMsg> commands(const SwitchBanks &banks, uint8_t bank, uint8_t channel, bool on, uint32_t now_ms)
{
    std::vector<tN2kMsg> out;
    const size_t n = banks.commands(bank, channel, on, now_ms, [&](const tN2kMsg &m) { out.push_back(m); });
    TEST_ASSERT_EQUAL_UINT(out.size(), n);
    return out;
}

}  // namespace

TEST_CASE("an unknown bank is switched with 127502 alone", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 3, 4, true, 0)).size());
    TEST_ASSERT_EQUAL_UINT32(127502, out[0].PGN);
    TEST_ASSERT_EQUAL_UINT8(3, out[0].Priority);
    expect_bytes(out[0], { 0x03, 0x7f, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });

    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 3, 1, false, 0)).size());
    expect_bytes(out[0], { 0x03, 0xfc, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });

    TEST_ASSERT_EQUAL_UINT(0, (out = commands(banks, 3, 0, true, 0)).size());
    TEST_ASSERT_EQUAL_UINT(0, (out = commands(banks, 3, 29, true, 0)).size());
    TEST_ASSERT_EQUAL_UINT(0, (out = commands(banks, 253, 1, true, 0)).size());
}

TEST_CASE("a Maretron bank also gets the 126208 command", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(35, 3), 1000);
    // Not known yet to be Maretron.
    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 3, 4, true, 1000)).size());

    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 1100);
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(3, 1100, &b));
    TEST_ASSERT_EQUAL_UINT8(35, b.source);
    TEST_ASSERT_EQUAL_UINT16(137, b.manufacturer);

    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 3, 4, true, 1200)).size());
    TEST_ASSERT_EQUAL_UINT32(127502, out[0].PGN);
    TEST_ASSERT_EQUAL_UINT32(126208, out[1].PGN);
    TEST_ASSERT_EQUAL_UINT8(35, out[1].Destination);
    expect_bytes(out[1], { 0x01, 0x0d, 0xf2, 0x01, 0xf8, 0x02, 0x01, 0x03, 0x05, 0x01 });

    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 3, 4, false, 1200)).size());
    expect_bytes(out[1], { 0x01, 0x0d, 0xf2, 0x01, 0xf8, 0x02, 0x01, 0x03, 0x05, 0x00 });
}

TEST_CASE("another maker's bank stays on 127502", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(40, 0), 0);
    banks.observe(claim(40, 717), 0);  // Yacht Devices
    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 0, 1, true, 0)).size());
}

TEST_CASE("a bank two devices report keeps the Maretron one", "[switch_banks]")
{
    // A DCR100 and a keypad that shows the same bank take turns reporting.
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(35, 0), 0);
    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 0);
    for (uint32_t t = 100; t < 1000; t += 200) {
        banks.observe(bank_status(60, 0), t);
        banks.observe(bank_status(35, 0), t + 100);
        TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 0, 2, true, t + 150)).size());
        TEST_ASSERT_EQUAL_UINT8(35, out[1].Destination);
    }
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(0, 1000, &b));
    TEST_ASSERT_EQUAL_UINT8(35, b.source);

    // The keypad's maker is asked once; the DCR100 is not asked at all.
    tN2kMsg req;
    TEST_ASSERT_TRUE(banks.take_claim_request(1000, &req));
    TEST_ASSERT_EQUAL_UINT8(60, req.Destination);
    TEST_ASSERT_FALSE(banks.take_claim_request(1001, &req));
}

TEST_CASE("a device not heard for a minute is not switched", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(35, 3), 0);
    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 0);
    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 3, 1, true, SwitchBanks::kStaleMs - 1)).size());
    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 3, 1, true, SwitchBanks::kStaleMs)).size());
    TEST_ASSERT_FALSE(banks.find(3, SwitchBanks::kStaleMs, nullptr));

    // It moved to 36: a new entry, asked about.
    banks.observe(bank_status(36, 3), SwitchBanks::kStaleMs + 10);
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(3, SwitchBanks::kStaleMs + 10, &b));
    TEST_ASSERT_EQUAL_UINT8(36, b.source);
    TEST_ASSERT_EQUAL_UINT16(SwitchBanks::kUnknownManufacturer, b.manufacturer);
    tN2kMsg req;
    TEST_ASSERT_TRUE(banks.take_claim_request(SwitchBanks::kStaleMs + 20, &req));
    TEST_ASSERT_EQUAL_UINT32(59904, req.PGN);
    TEST_ASSERT_EQUAL_UINT8(36, req.Destination);
    expect_bytes(req, { 0x00, 0xee, 0x00 });
}

TEST_CASE("one claim request per device, again when none answers", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(35, 1), 0);
    banks.observe(bank_status(35, 2), 0);
    banks.observe(bank_status(41, 5), 0);
    tN2kMsg req;
    TEST_ASSERT_TRUE(banks.take_claim_request(0, &req));
    TEST_ASSERT_EQUAL_UINT8(35, req.Destination);
    TEST_ASSERT_TRUE(banks.take_claim_request(0, &req));
    TEST_ASSERT_EQUAL_UINT8(41, req.Destination);
    TEST_ASSERT_FALSE(banks.take_claim_request(1, &req));

    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 500);
    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 1, 1, true, 600)).size());
    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 2, 1, true, 600)).size());
    TEST_ASSERT_EQUAL_UINT(1, (out = commands(banks, 5, 1, true, 600)).size());

    // 41 never answered (or the request was never sent): asked again.
    banks.observe(bank_status(41, 5), SwitchBanks::kClaimRetryMs - 1);
    TEST_ASSERT_FALSE(banks.take_claim_request(SwitchBanks::kClaimRetryMs - 1, &req));
    TEST_ASSERT_TRUE(banks.take_claim_request(SwitchBanks::kClaimRetryMs, &req));
    TEST_ASSERT_EQUAL_UINT8(41, req.Destination);
}

TEST_CASE("a full table replaces the entry heard from longest ago", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    for (uint32_t i = 0; i < SwitchBanks::kMaxEntries; ++i) {
        banks.observe(bank_status(50, static_cast<uint8_t>(i)), i);
    }
    banks.observe(bank_status(50, 200), 100);
    TEST_ASSERT_TRUE(banks.find(200, 100, nullptr));
    TEST_ASSERT_FALSE(banks.find(0, 100, nullptr));
    TEST_ASSERT_TRUE(banks.find(1, 100, nullptr));
}

TEST_CASE("a null source and a claim without a NAME change nothing", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(254, 201), 0);
    TEST_ASSERT_FALSE(banks.find(201, 0, nullptr));

    banks.observe(bank_status(35, 3), 0);
    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 0);
    banks.observe(message(60928, 35, { 0x01 }), 0);
    SwitchBanks::Bank b;
    TEST_ASSERT_TRUE(banks.find(3, 0, &b));
    TEST_ASSERT_EQUAL_UINT16(137, b.manufacturer);
}

TEST_CASE("every Maretron device of a bank gets its command", "[switch_banks]")
{
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    for (uint8_t src = 30; src < 35; ++src) {
        banks.observe(bank_status(src, 9), 0);
        banks.observe(claim(src, espos_n2k::kMaretronManufacturer), 0);
    }
    TEST_ASSERT_EQUAL_UINT(6, (out = commands(banks, 9, 1, true, 0)).size());
    for (size_t i = 1; i < out.size(); ++i) TEST_ASSERT_EQUAL_UINT8(30 + i - 1, out[i].Destination);
}

TEST_CASE("a report newer than the caller's clock is fresh", "[switch_banks]")
{
    // The listener recorded it after the caller read its clock.
    static SwitchBanks banks;
    std::vector<tN2kMsg> out;
    banks.observe(bank_status(35, 3), 1001);
    banks.observe(claim(35, espos_n2k::kMaretronManufacturer), 1001);
    TEST_ASSERT_EQUAL_UINT(2, (out = commands(banks, 3, 1, true, 1000)).size());
    TEST_ASSERT_TRUE(banks.find(3, 1000, nullptr));
}

TEST_CASE("retries do not keep a device from its first request", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(40, 1), 0);
    tN2kMsg req;
    TEST_ASSERT_TRUE(banks.take_claim_request(0, &req));
    TEST_ASSERT_EQUAL_UINT8(40, req.Destination);
    // 40 is due again, but 41, never asked, goes first.
    banks.observe(bank_status(40, 1), SwitchBanks::kClaimRetryMs);
    banks.observe(bank_status(41, 2), SwitchBanks::kClaimRetryMs);
    TEST_ASSERT_TRUE(banks.take_claim_request(SwitchBanks::kClaimRetryMs, &req));
    TEST_ASSERT_EQUAL_UINT8(41, req.Destination);
    TEST_ASSERT_TRUE(banks.take_claim_request(SwitchBanks::kClaimRetryMs, &req));
    TEST_ASSERT_EQUAL_UINT8(40, req.Destination);
    TEST_ASSERT_FALSE(banks.take_claim_request(SwitchBanks::kClaimRetryMs, &req));
}

TEST_CASE("a device gone for good stays gone when the clock wraps", "[switch_banks]")
{
    static SwitchBanks banks;
    banks.observe(bank_status(35, 3), 0);
    // Any traffic after a minute drops it ...
    banks.observe(bank_status(40, 4), SwitchBanks::kStaleMs + 1);
    // ... so 49.7 days on, when the millisecond clock reads 0 again, it is
    // not back.
    TEST_ASSERT_FALSE(banks.find(3, 0, nullptr));
}
