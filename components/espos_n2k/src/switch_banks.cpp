/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include "espos_n2k/switch_banks.h"

#include "N2kMessages.h"
#include "NMEA2000.h"

namespace espos_n2k {
namespace {

constexpr unsigned long kAddressClaim = 60928;
constexpr unsigned long kBankStatus = 127501;
constexpr unsigned long kGroupFunction = 126208;
constexpr uint8_t kNullAddress = 254;

// NAME bits 21..31: the manufacturer code, above the 21-bit unique number.
uint16_t manufacturer_of_claim(const tN2kMsg& msg) {
  if (msg.DataLen < 4) return SwitchBanks::kUnknownManufacturer;
  const uint32_t low = static_cast<uint32_t>(msg.Data[0]) |
                       static_cast<uint32_t>(msg.Data[1]) << 8 |
                       static_cast<uint32_t>(msg.Data[2]) << 16 |
                       static_cast<uint32_t>(msg.Data[3]) << 24;
  return static_cast<uint16_t>((low >> 21) & 0x7FF);
}

// The NMEA Command group function, function code 1, as Maretron documents
// it for the DCR100 and signalk-n2k-switching sends it: write field 1 (the
// bank instance) and field <channel + 1> (the channel's indicator) of PGN
// 127501. Each value takes its field's size rounded up to whole bytes, so a
// 2-bit indicator is one byte; priority 8 means "leave it as it is".
void command_127501(tN2kMsg& msg, uint8_t destination, uint8_t bank,
                    uint8_t channel, bool on) {
  msg.SetPGN(kGroupFunction);
  msg.Priority = 3;
  msg.Destination = destination;
  msg.AddByte(1);  // Command
  msg.Add3ByteInt(kBankStatus);
  msg.AddByte(0xF8);  // priority 8 in the low nibble, reserved bits set
  msg.AddByte(2);     // parameter pairs
  msg.AddByte(1);
  msg.AddByte(bank);
  msg.AddByte(static_cast<unsigned char>(channel + 1));
  msg.AddByte(on ? 1 : 0);
}

}  // namespace

SwitchBanks::Slot* SwitchBanks::slot_for(uint8_t instance) {
  for (Slot& s : slots_) {
    if (s.used && s.bank.instance == instance) return &s;
  }
  return nullptr;
}

const SwitchBanks::Slot* SwitchBanks::slot_for(uint8_t instance) const {
  for (const Slot& s : slots_) {
    if (s.used && s.bank.instance == instance) return &s;
  }
  return nullptr;
}

void SwitchBanks::observe(const tN2kMsg& msg) {
  if (msg.PGN == kAddressClaim) {
    if (msg.Source >= kNullAddress) return;
    const uint16_t maker = manufacturer_of_claim(msg);
    std::lock_guard<std::mutex> g(lock_);
    for (Slot& s : slots_) {
      if (s.used && s.bank.source == msg.Source) {
        s.bank.manufacturer = maker;
        s.asked = false;
      }
    }
    return;
  }
  if (msg.PGN != kBankStatus || msg.DataLen < 1 || msg.Source >= kNullAddress)
    return;
  const uint8_t instance = msg.Data[0];
  if (instance > 252) return;
  std::lock_guard<std::mutex> g(lock_);
  Slot* s = slot_for(instance);
  if (!s) {
    for (Slot& free : slots_) {
      if (!free.used) {
        s = &free;
        break;
      }
    }
    if (!s) return;
    s->used = true;
    s->bank.instance = instance;
    s->bank.source = msg.Source;
    s->bank.manufacturer = kUnknownManufacturer;
    s->asked = false;
    return;
  }
  if (s->bank.source != msg.Source) {
    // Another device now reports the bank, or the same one at a new
    // address: either way, who it is has to be asked again.
    s->bank.source = msg.Source;
    s->bank.manufacturer = kUnknownManufacturer;
    s->asked = false;
  }
}

bool SwitchBanks::find(uint8_t instance, Bank* out) const {
  std::lock_guard<std::mutex> g(lock_);
  const Slot* s = slot_for(instance);
  if (!s) return false;
  if (out) *out = s->bank;
  return true;
}

size_t SwitchBanks::commands(uint8_t bank, uint8_t channel, bool on,
                             tN2kMsg (&out)[2]) const {
  if (channel < 1 || channel > 28 || bank > 252) return 0;
  tN2kBinaryStatus status;
  N2kResetBinaryStatus(status);
  N2kSetStatusBinaryOnStatus(status, on ? N2kOnOff_On : N2kOnOff_Off, channel);
  out[0].Clear();
  SetN2kPGN127502(out[0], bank, status);

  Bank b;
  if (!find(bank, &b) || b.manufacturer != kMaretronManufacturer) return 1;
  out[1].Clear();
  command_127501(out[1], b.source, bank, channel, on);
  return 2;
}

bool SwitchBanks::take_claim_request(tN2kMsg* out) {
  std::lock_guard<std::mutex> g(lock_);
  for (Slot& s : slots_) {
    if (!s.used || s.asked || s.bank.manufacturer != kUnknownManufacturer)
      continue;
    const uint8_t source = s.bank.source;
    // One request answers every bank of that device.
    for (Slot& other : slots_) {
      if (other.used && other.bank.source == source) other.asked = true;
    }
    if (out) {
      out->Clear();
      SetN2kPGN59904(*out, source, kAddressClaim);
    }
    return true;
  }
  return false;
}

}  // namespace espos_n2k
