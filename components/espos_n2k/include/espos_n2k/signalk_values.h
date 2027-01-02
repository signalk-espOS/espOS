/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SIGNALK_VALUES_H_
#define ESPOS_N2K_SIGNALK_VALUES_H_

#include <cstddef>
#include <cstdint>
#include <functional>

#include "N2kMsg.h"

/// Signal K values straight from the bus, for a device that has to carry on
/// when its Signal K server is gone: a panel that shows the tanks and the
/// engines and works the switches while the server is down (docs/n2k.md,
/// "Signal K values without a server").
///
/// This is not a Signal K gateway, and the server stays where decoding
/// happens: the set is a short list of PGNs a helm needs, named with the
/// paths signalk-server's n2k-signalk gives them, so a layout bound to the
/// server's paths keeps working. Build with CONFIG_ESPOS_N2K_NODE.
namespace espos_n2k {

/// Longest path this module builds, with its terminator.
inline constexpr size_t kSkPathMax = 64;

/// One value: a path and a number in SI units, as Signal K has it. Switch
/// states are 1 and 0, as n2k-signalk sends them. `path` lives only for the
/// call.
using SkValueFn = std::function<void(const char* path, double value)>;

/// Calls `emit` for every value `msg` carries, and returns how many. A PGN
/// not in the list gives none, and so does a field the message is too short
/// for or the sender marks not available, in error or out of range: no value
/// is better than a made-up one.
///
/// 127501 Binary Switch Bank Status: electrical.switches.bank.<i>.<n>.state
/// 127505 Fluid Level: tanks.<type>.<i>.currentLevel (ratio), .capacity (m3)
/// 127488 Engine Rapid: propulsion.<id>.revolutions (Hz), .boostPressure,
///        .drive.trimState
/// 127489 Engine Dynamic: propulsion.<id>.temperature, .oilTemperature,
///        .oilPressure, .coolantPressure, .fuel.pressure, .fuel.rate (m3/s),
///        .alternatorVoltage, .runTime (s), .engineLoad, .engineTorque
/// 127506 DC Detailed Status: electrical.batteries.<i>.capacity.stateOfCharge,
///        .stateOfHealth, .timeRemaining (s)
/// 127508 Battery Status: electrical.batteries.<i>.voltage, .current,
///        .temperature
///
/// <id> is "port" for engine instance 0, "starboard" for 1 and the number
/// after that, as in n2k-signalk. A tank type n2k-signalk has no name for
/// (gasoline, error, unavailable) gives no value.
size_t to_signalk(const tN2kMsg& msg, const SkValueFn& emit);

/// Reads "electrical.switches.bank.<bank>.<channel>.state", the path a
/// switch state has above. False for any other path, a bank past 252 or a
/// channel outside 1..28.
bool parse_switch_path(const char* path, uint8_t* bank, uint8_t* channel);

}  // namespace espos_n2k

#endif  // ESPOS_N2K_SIGNALK_VALUES_H_
