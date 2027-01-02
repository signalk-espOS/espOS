/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/signalk_values.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "N2kMessages.h"

namespace espos_n2k {
namespace {

class Emitter {
 public:
  explicit Emitter(const SkValueFn& fn) : fn_(fn) {}

  template <typename... Args>
  void number(double value, const char* fmt, Args... args) {
    if (N2kIsNA(value)) return;
    char path[kSkPathMax];
    const int n = snprintf(path, sizeof path, fmt, args...);
    if (n <= 0 || static_cast<size_t>(n) >= sizeof path) return;
    fn_(path, value);
    ++count_;
  }

  size_t count() const { return count_; }

 private:
  const SkValueFn& fn_;
  size_t count_ = 0;
};

// n2k-signalk names engines 0 and 1 by side (canboat's ENGINE_INSTANCE
// lookup) and numbers the rest, so a second pair of engines reads "2", "3".
void engine_id(uint8_t instance, char (&out)[12]) {
  if (instance == 0) {
    snprintf(out, sizeof out, "port");
  } else if (instance == 1) {
    snprintf(out, sizeof out, "starboard");
  } else {
    snprintf(out, sizeof out, "%u", static_cast<unsigned>(instance));
  }
}

// n2k-signalk's tankMappings; the types it leaves out give no path at all.
const char* tank_name(tN2kFluidType type) {
  switch (type) {
    case N2kft_Fuel:
      return "fuel";
    case N2kft_Water:
      return "freshWater";
    case N2kft_GrayWater:
      return "wasteWater";
    case N2kft_LiveWell:
      return "liveWell";
    case N2kft_Oil:
      return "lubrication";
    case N2kft_BlackWater:
      return "blackWater";
    default:
      return nullptr;
  }
}

double percent_ratio(int8_t v) { return N2kIsNA(v) ? N2kDoubleNA : v / 100.0; }
double percent_ratio(uint8_t v) { return N2kIsNA(v) ? N2kDoubleNA : v / 100.0; }

// Read by hand rather than with ParseN2kPGN127501: a short frame from a
// small bank must give the channels it has, not 28 guessed from padding.
void switch_bank(const tN2kMsg& msg, Emitter& out) {
  if (msg.DataLen < 2) return;
  const unsigned bank = msg.Data[0];
  if (bank > 252) return;
  for (int ch = 1; ch <= 28; ++ch) {
    const int bit = (ch - 1) * 2;
    const int byte = 1 + bit / 8;
    if (byte >= msg.DataLen) break;
    const unsigned status = (msg.Data[byte] >> (bit % 8)) & 0x3;
    // 2 is error and 3 unavailable: n2k-signalk reports error as off, but a
    // panel that greys a switch it cannot read is the safer reading.
    if (status > 1) continue;
    out.number(status, "electrical.switches.bank.%u.%d.state", bank, ch);
  }
}

void fluid_level(const tN2kMsg& msg, Emitter& out) {
  unsigned char instance;
  tN2kFluidType type;
  double level;
  double capacity;
  if (msg.DataLen < 3 ||
      !ParseN2kPGN127505(msg, instance, type, level, capacity))
    return;
  const char* name = tank_name(type);
  if (!name) return;
  out.number(N2kIsNA(level) ? N2kDoubleNA : level / 100.0,
             "tanks.%s.%u.currentLevel", name, static_cast<unsigned>(instance));
  out.number(N2kIsNA(capacity) ? N2kDoubleNA : capacity / 1000.0,
             "tanks.%s.%u.capacity", name, static_cast<unsigned>(instance));
}

void engine_rapid(const tN2kMsg& msg, Emitter& out) {
  unsigned char instance;
  double speed;
  double boost;
  int8_t trim;
  if (msg.DataLen < 3 || !ParseN2kPGN127488(msg, instance, speed, boost, trim))
    return;
  char id[12];
  engine_id(instance, id);
  out.number(N2kIsNA(speed) ? N2kDoubleNA : speed / 60.0,
             "propulsion.%s.revolutions", id);
  out.number(boost, "propulsion.%s.boostPressure", id);
  // GetByte pads a short message with 0xff, which as int8 is -1, not the
  // not-available 0x7f: only a byte that was sent is a trim.
  if (msg.DataLen >= 6)
    out.number(percent_ratio(trim), "propulsion.%s.drive.trimState", id);
}

void engine_dynamic(const tN2kMsg& msg, Emitter& out) {
  unsigned char instance;
  double oil_press;
  double oil_temp;
  double coolant_temp;
  double alternator;
  double fuel_rate;
  double hours;
  double coolant_press;
  double fuel_press;
  int8_t load;
  int8_t torque;
  tN2kEngineDiscreteStatus1 status1;
  tN2kEngineDiscreteStatus2 status2;
  // Older engines end the message before load and torque (added later to
  // the PGN); the library gives the fields it cannot read as not available.
  if (msg.DataLen < 3 ||
      !ParseN2kPGN127489(msg, instance, oil_press, oil_temp, coolant_temp,
                         alternator, fuel_rate, hours, coolant_press,
                         fuel_press, load, torque, status1, status2)) {
    return;
  }
  char id[12];
  engine_id(instance, id);
  out.number(coolant_temp, "propulsion.%s.temperature", id);
  out.number(oil_temp, "propulsion.%s.oilTemperature", id);
  out.number(oil_press, "propulsion.%s.oilPressure", id);
  out.number(coolant_press, "propulsion.%s.coolantPressure", id);
  out.number(fuel_press, "propulsion.%s.fuel.pressure", id);
  out.number(N2kIsNA(fuel_rate) ? N2kDoubleNA : fuel_rate / 3600000.0,
             "propulsion.%s.fuel.rate", id);
  out.number(alternator, "propulsion.%s.alternatorVoltage", id);
  out.number(hours, "propulsion.%s.runTime", id);
  // As with the trim: a missing byte reads 0xff, which as int8 is a value.
  if (msg.DataLen >= 25)
    out.number(percent_ratio(load), "propulsion.%s.engineLoad", id);
  if (msg.DataLen >= 26)
    out.number(percent_ratio(torque), "propulsion.%s.engineTorque", id);
}

void dc_detailed(const tN2kMsg& msg, Emitter& out) {
  unsigned char sid;
  unsigned char instance;
  tN2kDCType type;
  uint8_t soc;
  uint8_t soh;
  double remaining;
  double ripple;
  double capacity;
  if (msg.DataLen < 2 || !ParseN2kPGN127506(msg, sid, instance, type, soc, soh,
                                            remaining, ripple, capacity)) {
    return;
  }
  const unsigned i = instance;
  out.number(percent_ratio(soc),
             "electrical.batteries.%u.capacity.stateOfCharge", i);
  out.number(percent_ratio(soh),
             "electrical.batteries.%u.capacity.stateOfHealth", i);
  out.number(remaining, "electrical.batteries.%u.capacity.timeRemaining", i);
}

void battery(const tN2kMsg& msg, Emitter& out) {
  unsigned char instance;
  double voltage;
  double current;
  double temperature;
  unsigned char sid;
  if (msg.DataLen < 3 ||
      !ParseN2kPGN127508(msg, instance, voltage, current, temperature, sid)) {
    return;
  }
  const unsigned i = instance;
  out.number(voltage, "electrical.batteries.%u.voltage", i);
  out.number(current, "electrical.batteries.%u.current", i);
  out.number(temperature, "electrical.batteries.%u.temperature", i);
}

bool read_uint(const char*& p, unsigned max, unsigned* out) {
  if (*p < '0' || *p > '9') return false;
  // No leading zeros: "bank.01" is not a path anything here builds.
  if (*p == '0' && p[1] >= '0' && p[1] <= '9') return false;
  unsigned v = 0;
  while (*p >= '0' && *p <= '9') {
    v = v * 10 + static_cast<unsigned>(*p - '0');
    if (v > max) return false;
    ++p;
  }
  *out = v;
  return true;
}

}  // namespace

size_t to_signalk(const tN2kMsg& msg, const SkValueFn& emit) {
  if (!emit) return 0;
  Emitter out(emit);
  switch (msg.PGN) {
    case 127501:
      switch_bank(msg, out);
      break;
    case 127505:
      fluid_level(msg, out);
      break;
    case 127488:
      engine_rapid(msg, out);
      break;
    case 127489:
      engine_dynamic(msg, out);
      break;
    case 127506:
      dc_detailed(msg, out);
      break;
    case 127508:
      battery(msg, out);
      break;
    default:
      break;
  }
  return out.count();
}

bool parse_switch_path(const char* path, uint8_t* bank, uint8_t* channel) {
  static constexpr char kPrefix[] = "electrical.switches.bank.";
  if (!path || strncmp(path, kPrefix, sizeof kPrefix - 1) != 0) return false;
  const char* p = path + sizeof kPrefix - 1;
  unsigned b;
  unsigned c;
  if (!read_uint(p, 252, &b) || *p++ != '.') return false;
  if (!read_uint(p, 28, &c) || c < 1) return false;
  if (strcmp(p, ".state") != 0) return false;
  if (bank) *bank = static_cast<uint8_t>(b);
  if (channel) *channel = static_cast<uint8_t>(c);
  return true;
}

}  // namespace espos_n2k
