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
  msg.Clear();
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

void SwitchBanks::retire(uint32_t now_ms) {
  // Dropped rather than only skipped: a millisecond clock wraps after 49
  // days, and an entry left in place would come back to life then.
  for (Entry& e : entries_) {
    if (e.used && !fresh(e, now_ms)) e.used = false;
  }
}

void SwitchBanks::observe(const tN2kMsg& msg, uint32_t now_ms) {
  if (msg.Source >= kNullAddress) return;
  {
    std::lock_guard<std::mutex> g(lock_);
    retire(now_ms);
  }
  if (msg.PGN == kAddressClaim) {
    if (msg.DataLen < 8) return;
    const uint16_t maker = manufacturer_of_claim(msg);
    std::lock_guard<std::mutex> g(lock_);
    // Whoever claims an address is the device behind it from now on, also
    // for entries heard from a device that held it before.
    for (Entry& e : entries_) {
      if (e.used && e.bank.source == msg.Source) e.bank.manufacturer = maker;
    }
    return;
  }
  if (msg.PGN != kBankStatus || msg.DataLen < 1) return;
  const uint8_t instance = msg.Data[0];
  if (instance > 252) return;
  std::lock_guard<std::mutex> g(lock_);
  Entry* slot = nullptr;
  Entry* oldest = nullptr;
  for (Entry& e : entries_) {
    if (e.used && e.bank.instance == instance && e.bank.source == msg.Source) {
      e.heard_ms = now_ms;
      return;
    }
    if (!e.used) {
      if (!slot) slot = &e;
    } else if (!oldest ||
               since(now_ms, e.heard_ms) > since(now_ms, oldest->heard_ms)) {
      oldest = &e;
    }
  }
  if (!slot) slot = oldest;
  // What is known about the device at that address from another bank.
  uint16_t maker = kUnknownManufacturer;
  for (const Entry& e : entries_) {
    if (e.used && &e != slot && e.bank.source == msg.Source) {
      maker = e.bank.manufacturer;
      break;
    }
  }
  *slot = Entry{{instance, msg.Source, maker}, now_ms, 0, true, false};
}

bool SwitchBanks::find(uint8_t instance, uint32_t now_ms, Bank* out) const {
  std::lock_guard<std::mutex> g(lock_);
  const Entry* found = nullptr;
  for (const Entry& e : entries_) {
    if (!fresh(e, now_ms) || e.bank.instance != instance) continue;
    if (!found || e.bank.manufacturer == kMaretronManufacturer) found = &e;
    if (found->bank.manufacturer == kMaretronManufacturer) break;
  }
  if (!found) return false;
  if (out) *out = found->bank;
  return true;
}

size_t SwitchBanks::commands(uint8_t bank, uint8_t channel, bool on,
                             uint32_t now_ms, const SendFn& send) const {
  if (channel < 1 || channel > 28 || bank > 252 || !send) return 0;
  uint8_t maretron[kMaxEntries];
  size_t count = 0;
  {
    std::lock_guard<std::mutex> g(lock_);
    for (const Entry& e : entries_) {
      if (fresh(e, now_ms) && e.bank.instance == bank &&
          e.bank.manufacturer == kMaretronManufacturer) {
        maretron[count++] = e.bank.source;
      }
    }
  }
  // One message at a time on this stack: a tN2kMsg is some 240 bytes.
  tN2kMsg msg;
  tN2kBinaryStatus status;
  N2kResetBinaryStatus(status);
  N2kSetStatusBinaryOnStatus(status, on ? N2kOnOff_On : N2kOnOff_Off, channel);
  SetN2kPGN127502(msg, bank, status);
  send(msg);
  for (size_t i = 0; i < count; ++i) {
    command_127501(msg, maretron[i], bank, channel, on);
    send(msg);
  }
  return count + 1;
}

bool SwitchBanks::take_claim_request(uint32_t now_ms, tN2kMsg* out) {
  std::lock_guard<std::mutex> g(lock_);
  // A device never asked goes before one asked again, and of those the one
  // asked longest ago: retries must not keep a later device from its turn.
  Entry* pick = nullptr;
  for (Entry& e : entries_) {
    if (!fresh(e, now_ms) || e.bank.manufacturer != kUnknownManufacturer)
      continue;
    if (!e.asked) {
      pick = &e;
      break;
    }
    if (since(now_ms, e.asked_ms) < kClaimRetryMs) continue;
    if (!pick || since(now_ms, e.asked_ms) > since(now_ms, pick->asked_ms))
      pick = &e;
  }
  if (!pick) return false;
  const uint8_t source = pick->bank.source;
  // One request answers every bank of that device.
  for (Entry& other : entries_) {
    if (other.used && other.bank.source == source) {
      other.asked = true;
      other.asked_ms = now_ms;
    }
  }
  if (out) {
    out->Clear();
    SetN2kPGN59904(*out, source, kAddressClaim);
  }
  return true;
}

}  // namespace espos_n2k
