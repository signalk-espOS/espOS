/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * What a panel shows from the bus while its Signal K server is down. The
 * frames are canboatjs's own encoding of each message, and the expected
 * values what n2k-signalk 4.7 makes of the same frames, so a layout bound to
 * the server's paths reads the same numbers from either. The two places this
 * differs from n2k-signalk are marked: there n2k-signalk is wrong.
 */
#include <cmath>
#include <cstring>
#include <string>
#include <vector>

#include "espos_n2k/signalk_values.h"
#include "unity.h"

using espos_n2k::parse_switch_path;
using espos_n2k::to_signalk;

namespace
{

struct Got {
    std::string path;
    double value;
};

std::vector<Got> decode(unsigned long pgn, const std::vector<uint8_t> &bytes)
{
    tN2kMsg msg;
    msg.SetPGN(pgn);
    msg.Source = 20;
    memcpy(msg.Data, bytes.data(), bytes.size());
    msg.DataLen = static_cast<int>(bytes.size());
    std::vector<Got> got;
    const size_t n = to_signalk(msg, [&](const char *path, double value) { got.push_back({ path, value }); });
    TEST_ASSERT_EQUAL_UINT(got.size(), n);
    return got;
}

void expect(const std::vector<Got> &got, const char *path, double value)
{
    for (const Got &g : got) {
        if (g.path == path) {
            const double tolerance = std::fabs(value) * 1e-6 + 1e-9;
            // Written so that a NaN fails too.
            if (!(std::fabs(g.value - value) <= tolerance)) {
                TEST_FAIL_MESSAGE(("wrong value for " + g.path).c_str());
            }
            return;
        }
    }
    TEST_FAIL_MESSAGE((std::string("missing ") + path).c_str());
}

void absent(const std::vector<Got> &got, const char *path)
{
    for (const Got &g : got) {
        if (g.path == path) TEST_FAIL_MESSAGE((std::string("unexpected ") + path).c_str());
    }
}

}  // namespace

TEST_CASE("a fluid level gives the tank's level and capacity", "[signalk_values]")
{
    auto got = decode(127505, { 0x02, 0x09, 0x3d, 0xd8, 0x0e, 0x00, 0x00, 0xff });
    TEST_ASSERT_EQUAL_UINT(2, got.size());
    expect(got, "tanks.fuel.2.currentLevel", 0.625);
    expect(got, "tanks.fuel.2.capacity", 0.38);

    // Capacity not available: the level alone.
    got = decode(127505, { 0x51, 0xc4, 0x09, 0xff, 0xff, 0xff, 0xff, 0xff });
    TEST_ASSERT_EQUAL_UINT(1, got.size());
    expect(got, "tanks.blackWater.1.currentLevel", 0.1);
}

TEST_CASE("a tank type n2k-signalk does not name gives nothing", "[signalk_values]")
{
    // Type 6, gasoline: n2k-signalk would build "tanks.undefined.2...".
    TEST_ASSERT_EQUAL_UINT(0, decode(127505, { 0x62, 0x09, 0x3d, 0xd8, 0x0e, 0x00, 0x00, 0xff }).size());
}

TEST_CASE("engine rapid names engines 0 and 1 by side", "[signalk_values]")
{
    auto got = decode(127488, { 0x00, 0xe8, 0x1c, 0x78, 0x00, 0x05, 0xff, 0xff });
    TEST_ASSERT_EQUAL_UINT(3, got.size());
    expect(got, "propulsion.port.revolutions", 1850.0 / 60.0);
    expect(got, "propulsion.port.boostPressure", 12000);
    expect(got, "propulsion.port.drive.trimState", 0.05);

    got = decode(127488, { 0x01, 0x10, 0x0e, 0xff, 0xff, 0x7f, 0xff, 0xff });
    TEST_ASSERT_EQUAL_UINT(1, got.size());
    expect(got, "propulsion.starboard.revolutions", 15);

    got = decode(127488, { 0x02, 0x10, 0x0e, 0xff, 0xff, 0x7f, 0xff, 0xff });
    expect(got, "propulsion.2.revolutions", 15);
}

TEST_CASE("engine dynamic gives the gauges in SI units", "[signalk_values]")
{
    const std::vector<uint8_t> frame = { 0x01, 0x04, 0x10, 0x30, 0x0e, 0xbb, 0x8a, 0x8c, 0x05,
                                         0x7d, 0x00, 0x50, 0x13, 0x60, 0x00, 0xb0, 0x04, 0x2c,
                                         0x01, 0xff, 0x00, 0x00, 0x00, 0x00, 0x2d, 0x1e };
    auto got = decode(127489, frame);
    TEST_ASSERT_EQUAL_UINT(10, got.size());
    expect(got, "propulsion.starboard.temperature", 355.15);
    expect(got, "propulsion.starboard.oilTemperature", 363.2);
    expect(got, "propulsion.starboard.oilPressure", 410000);
    expect(got, "propulsion.starboard.alternatorVoltage", 14.2);
    expect(got, "propulsion.starboard.fuel.rate", 12.5 / 3600000.0);
    expect(got, "propulsion.starboard.runTime", 6296400);
    expect(got, "propulsion.starboard.engineLoad", 0.45);
    expect(got, "propulsion.starboard.engineTorque", 0.3);
    // n2k-signalk 4.7 multiplies these two by 1000 once more (120000 Pa
    // becomes 1.2e8); Signal K's unit is Pa.
    expect(got, "propulsion.starboard.coolantPressure", 120000);
    expect(got, "propulsion.starboard.fuel.pressure", 300000);

    // A message cut short after the engine hours' first bytes: nothing past
    // the last whole field, and nothing read from the wrong bytes.
    got = decode(127489, std::vector<uint8_t>(frame.begin(), frame.begin() + 13));
    TEST_ASSERT_EQUAL_UINT(5, got.size());
    absent(got, "propulsion.starboard.runTime");
    absent(got, "propulsion.starboard.coolantPressure");

    // An engine that ends the message before load and torque.
    got = decode(127489, std::vector<uint8_t>(frame.begin(), frame.begin() + 24));
    TEST_ASSERT_EQUAL_UINT(8, got.size());
    absent(got, "propulsion.starboard.engineLoad");
    absent(got, "propulsion.starboard.engineTorque");
}

TEST_CASE("battery status and DC detail give the battery", "[signalk_values]")
{
    auto got = decode(127508, { 0x00, 0x29, 0x05, 0xd3, 0xff, 0x83, 0x72, 0x01 });
    TEST_ASSERT_EQUAL_UINT(3, got.size());
    expect(got, "electrical.batteries.0.voltage", 13.21);
    expect(got, "electrical.batteries.0.current", -4.5);
    expect(got, "electrical.batteries.0.temperature", 293.15);

    got = decode(127506, { 0x01, 0x00, 0x00, 0x57, 0x5f, 0x78, 0x00, 0xff, 0xff, 0xff, 0xff });
    TEST_ASSERT_EQUAL_UINT(3, got.size());
    expect(got, "electrical.batteries.0.capacity.stateOfCharge", 0.87);
    expect(got, "electrical.batteries.0.capacity.stateOfHealth", 0.95);
    expect(got, "electrical.batteries.0.capacity.timeRemaining", 7200);
}

TEST_CASE("a switch bank gives the channels it reports", "[signalk_values]")
{
    auto got = decode(127501, { 0x03, 0x11, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff });
    TEST_ASSERT_EQUAL_UINT(4, got.size());
    expect(got, "electrical.switches.bank.3.1.state", 1);
    expect(got, "electrical.switches.bank.3.2.state", 0);
    expect(got, "electrical.switches.bank.3.3.state", 1);
    expect(got, "electrical.switches.bank.3.4.state", 0);

    // Channel 2 in error (2), 3 and 4 off, 5 to 27 unavailable, 28 on: an
    // error is no state.
    got = decode(127501, { 0x07, 0x09, 0xff, 0xff, 0xff, 0xff, 0xff, 0x7f });
    absent(got, "electrical.switches.bank.7.2.state");
    absent(got, "electrical.switches.bank.7.5.state");
    expect(got, "electrical.switches.bank.7.1.state", 1);
    expect(got, "electrical.switches.bank.7.3.state", 0);
    expect(got, "electrical.switches.bank.7.28.state", 1);
    TEST_ASSERT_EQUAL_UINT(4, got.size());

    // A short frame: the channels it carries, no more.
    TEST_ASSERT_EQUAL_UINT(4, decode(127501, { 0x01, 0x00 }).size());
}

TEST_CASE("error and out-of-range codes are no reading", "[signalk_values]")
{
    // Level 0x7ffe (error), capacity 0xfffffffd (out of range).
    TEST_ASSERT_EQUAL_UINT(0, decode(127505, { 0x02, 0xfe, 0x7f, 0xfd, 0xff, 0xff, 0xff, 0xff }).size());
    // State of charge 0xfe, health 0xfd, time remaining 0xfffe.
    TEST_ASSERT_EQUAL_UINT(0, decode(127506, { 0x01, 0x00, 0x00, 0xfe, 0xfd, 0xfe, 0xff, 0xff }).size());
    // Temperature 0xfffe; voltage and current good.
    auto got = decode(127508, { 0x00, 0x29, 0x05, 0xd3, 0xff, 0xfe, 0xff, 0x01 });
    TEST_ASSERT_EQUAL_UINT(2, got.size());
    absent(got, "electrical.batteries.0.temperature");
    // Trim 0x7e is error.
    got = decode(127488, { 0x00, 0xe8, 0x1c, 0x78, 0x00, 0x7e, 0xff, 0xff });
    absent(got, "propulsion.port.drive.trimState");
    TEST_ASSERT_EQUAL_UINT(2, got.size());
}

TEST_CASE("a PGN not in the list, or a broken one, gives nothing", "[signalk_values]")
{
    TEST_ASSERT_EQUAL_UINT(0, decode(130306, { 0x00, 0x10, 0x27, 0x00, 0x00, 0xfa, 0xff, 0xff }).size());
    TEST_ASSERT_EQUAL_UINT(0, decode(127508, { 0x00 }).size());
    TEST_ASSERT_EQUAL_UINT(0, decode(127501, { 0x03 }).size());
    // Bank 253..255 are not instances.
    TEST_ASSERT_EQUAL_UINT(0, decode(127501, { 0xff, 0x11, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff }).size());
}

TEST_CASE("a switch path names its bank and channel", "[signalk_values]")
{
    uint8_t bank = 0;
    uint8_t channel = 0;
    TEST_ASSERT_TRUE(parse_switch_path("electrical.switches.bank.3.12.state", &bank, &channel));
    TEST_ASSERT_EQUAL_UINT8(3, bank);
    TEST_ASSERT_EQUAL_UINT8(12, channel);
    TEST_ASSERT_TRUE(parse_switch_path("electrical.switches.bank.252.28.state", &bank, &channel));

    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.253.1.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.3.0.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.3.29.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.3.1", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.3.1.state.x", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank.03.1.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.bank..1.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path("electrical.switches.salon.state", &bank, &channel));
    TEST_ASSERT_FALSE(parse_switch_path(nullptr, &bank, &channel));
}
