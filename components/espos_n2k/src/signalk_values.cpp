/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/signalk_values.h"

#include <cstdio>
#include <cstring>

namespace espos_n2k {
namespace {

// The fields are read by offset rather than with the library's parsers: its
// getters do not move on past a field a short message lacks, so the next
// field would be read from the wrong bytes, and they treat only the exact
// "not available" code as missing, where NMEA 2000 also reserves the two
// codes below it for "error" and "out of range".
class Fields {
 public:
  explicit Fields(const tN2kMsg& msg) : msg_(msg) {}

  bool has(int offset, int size) const {
    return offset >= 0 && offset + size <= msg_.DataLen;
  }

  bool u8(int offset, unsigned* out) const {
    if (!has(offset, 1)) return false;
    const unsigned v = msg_.Data[offset];
    if (v >= 0xFD) return false;
    *out = v;
    return true;
  }

  bool s8(int offset, int* out) const {
    if (!has(offset, 1)) return false;
    const int v = static_cast<int8_t>(msg_.Data[offset]);
    if (v >= 0x7D) return false;
    *out = v;
    return true;
  }

  bool u16(int offset, double scale, double* out) const {
    if (!has(offset, 2)) return false;
    const unsigned v = raw16(offset);
    if (v >= 0xFFFD) return false;
    *out = v * scale;
    return true;
  }

  bool s16(int offset, double scale, double* out) const {
    if (!has(offset, 2)) return false;
    const int v = static_cast<int16_t>(raw16(offset));
    if (v >= 0x7FFD) return false;
    *out = v * scale;
    return true;
  }

  bool u32(int offset, double scale, double* out) const {
    if (!has(offset, 4)) return false;
    const uint32_t v = static_cast<uint32_t>(raw16(offset)) |
                       static_cast<uint32_t>(raw16(offset + 2)) << 16;
    if (v >= 0xFFFFFFFDu) return false;
    *out = v * scale;
    return true;
  }

  uint8_t byte(int offset) const { return msg_.Data[offset]; }

 private:
  unsigned raw16(int offset) const {
    return static_cast<unsigned>(msg_.Data[offset]) |
           static_cast<unsigned>(msg_.Data[offset + 1]) << 8;
  }

  const tN2kMsg& msg_;
};

class Emitter {
 public:
  explicit Emitter(const SkValueFn& fn) : fn_(fn) {}

  template <typename... Args>
  void number(double value, const char* fmt, Args... args) {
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
void engine_id(unsigned instance, char (&out)[12]) {
  if (instance == 0) {
    snprintf(out, sizeof out, "port");
  } else if (instance == 1) {
    snprintf(out, sizeof out, "starboard");
  } else {
    snprintf(out, sizeof out, "%u", instance);
  }
}

// n2k-signalk's tankMappings; the types it leaves out give no path at all.
const char* tank_name(unsigned type) {
  switch (type) {
    case 0:
      return "fuel";
    case 1:
      return "freshWater";
    case 2:
      return "wasteWater";
    case 3:
      return "liveWell";
    case 4:
      return "lubrication";
    case 5:
      return "blackWater";
    default:
      return nullptr;
  }
}

void switch_bank(const Fields& f, Emitter& out) {
  unsigned bank = 0;
  if (!f.has(1, 1) || !f.u8(0, &bank) || bank > 252) return;
  // A short frame from a small bank gives the channels it has, no more.
  for (int ch = 1; ch <= 28; ++ch) {
    const int bit = (ch - 1) * 2;
    const int offset = 1 + bit / 8;
    if (!f.has(offset, 1)) break;
    const unsigned status = (f.byte(offset) >> (bit % 8)) & 0x3;
    // 2 is error and 3 unavailable: n2k-signalk reports error as off, but a
    // panel that greys a switch it cannot read is the safer reading.
    if (status > 1) continue;
    out.number(status, "electrical.switches.bank.%u.%d.state", bank, ch);
  }
}

void fluid_level(const Fields& f, Emitter& out) {
  if (!f.has(0, 1)) return;
  const unsigned instance = f.byte(0) & 0x0F;
  const char* name = tank_name(f.byte(0) >> 4);
  if (!name) return;
  double v = 0;
  if (f.s16(1, 0.004 / 100.0, &v))
    out.number(v, "tanks.%s.%u.currentLevel", name, instance);
  if (f.u32(3, 0.1 / 1000.0, &v))
    out.number(v, "tanks.%s.%u.capacity", name, instance);
}

void engine_rapid(const Fields& f, Emitter& out) {
  unsigned instance = 0;
  if (!f.u8(0, &instance)) return;
  char id[12];
  engine_id(instance, id);
  double v = 0;
  int trim = 0;
  if (f.u16(1, 0.25 / 60.0, &v)) out.number(v, "propulsion.%s.revolutions", id);
  if (f.u16(3, 100, &v)) out.number(v, "propulsion.%s.boostPressure", id);
  if (f.s8(5, &trim))
    out.number(trim / 100.0, "propulsion.%s.drive.trimState", id);
}

void engine_dynamic(const Fields& f, Emitter& out) {
  unsigned instance = 0;
  if (!f.u8(0, &instance)) return;
  char id[12];
  engine_id(instance, id);
  double v = 0;
  int percent = 0;
  if (f.u16(1, 100, &v)) out.number(v, "propulsion.%s.oilPressure", id);
  if (f.u16(3, 0.1, &v)) out.number(v, "propulsion.%s.oilTemperature", id);
  if (f.u16(5, 0.01, &v)) out.number(v, "propulsion.%s.temperature", id);
  if (f.s16(7, 0.01, &v)) out.number(v, "propulsion.%s.alternatorVoltage", id);
  if (f.s16(9, 0.1 / 3600000.0, &v))
    out.number(v, "propulsion.%s.fuel.rate", id);
  if (f.u32(11, 1, &v)) out.number(v, "propulsion.%s.runTime", id);
  if (f.u16(15, 100, &v)) out.number(v, "propulsion.%s.coolantPressure", id);
  if (f.u16(17, 1000, &v)) out.number(v, "propulsion.%s.fuel.pressure", id);
  // Older engines end the message before load and torque, added later.
  if (f.s8(24, &percent))
    out.number(percent / 100.0, "propulsion.%s.engineLoad", id);
  if (f.s8(25, &percent))
    out.number(percent / 100.0, "propulsion.%s.engineTorque", id);
}

void dc_detailed(const Fields& f, Emitter& out) {
  unsigned instance = 0;
  if (!f.u8(1, &instance)) return;
  unsigned percent = 0;
  double v = 0;
  if (f.u8(3, &percent))
    out.number(percent / 100.0,
               "electrical.batteries.%u.capacity.stateOfCharge", instance);
  if (f.u8(4, &percent))
    out.number(percent / 100.0,
               "electrical.batteries.%u.capacity.stateOfHealth", instance);
  if (f.u16(5, 60, &v))
    out.number(v, "electrical.batteries.%u.capacity.timeRemaining", instance);
}

void battery(const Fields& f, Emitter& out) {
  unsigned instance = 0;
  if (!f.u8(0, &instance)) return;
  double v = 0;
  if (f.s16(1, 0.01, &v))
    out.number(v, "electrical.batteries.%u.voltage", instance);
  if (f.s16(3, 0.1, &v))
    out.number(v, "electrical.batteries.%u.current", instance);
  if (f.u16(5, 0.01, &v))
    out.number(v, "electrical.batteries.%u.temperature", instance);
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
  const Fields f(msg);
  Emitter out(emit);
  switch (msg.PGN) {
    case 127501:
      switch_bank(f, out);
      break;
    case 127505:
      fluid_level(f, out);
      break;
    case 127488:
      engine_rapid(f, out);
      break;
    case 127489:
      engine_dynamic(f, out);
      break;
    case 127506:
      dc_detailed(f, out);
      break;
    case 127508:
      battery(f, out);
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
