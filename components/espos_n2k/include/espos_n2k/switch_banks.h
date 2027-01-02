/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SWITCH_BANKS_H_
#define ESPOS_N2K_SWITCH_BANKS_H_

#include <cstddef>
#include <cstdint>
#include <mutex>

#include "N2kMsg.h"

/// Switching the boat's NMEA 2000 switch banks from a node of our own, the
/// way an MFD does (docs/n2k.md, "Switching without a server").
///
/// Vendors do not agree on the command. The standard one is PGN 127502
/// Switch Bank Control, broadcast; Yacht Devices' YDCC-04 takes it. Maretron's
/// DCR100 ignores it and wants an NMEA Command (PGN 126208, addressed to the
/// device) that writes the channel's indicator in 127501 Binary Switch Bank
/// Status. signalk-n2k-switching sends both, and so does this: 127502 always,
/// and the 126208 command when the device that reports the bank claimed its
/// address with Maretron's manufacturer code.
///
/// Build with CONFIG_ESPOS_N2K_NODE. Feed every message a Node receives to
/// observe(), from the node's listener; commands() and the request are safe
/// from any task.
namespace espos_n2k {

/// Manufacturer code Maretron claims addresses with (canboat's
/// MANUFACTURER_CODE lookup).
inline constexpr uint16_t kMaretronManufacturer = 137;

class SwitchBanks {
 public:
  /// Banks remembered; a bank past this is not switchable until one goes
  /// (banks are never forgotten today, as a bus does not grow while sailing).
  static constexpr size_t kMaxBanks = 16;
  static constexpr uint16_t kUnknownManufacturer = 0xFFFF;

  struct Bank {
    uint8_t instance;
    uint8_t source;         ///< address of the device that reports it
    uint16_t manufacturer;  ///< kUnknownManufacturer until its claim is seen
  };

  /// Learns which device reports which bank (127501) and who each device is
  /// (60928 ISO Address Claim). A device that moves to another address is
  /// followed at its next 127501.
  void observe(const tN2kMsg& msg);

  /// The bank as last reported; false for a bank no device has reported.
  bool find(uint8_t instance, Bank* out) const;

  /// Fills `out` with the messages that switch `channel` (1..28) of `bank`
  /// on or off and returns how many (0 for a bad channel; 1 while the
  /// reporting device is unknown or not Maretron; 2 for a Maretron device).
  /// Send them with Node::send(), in order. The switch state itself comes
  /// back in the device's next 127501; nothing here assumes it changed.
  size_t commands(uint8_t bank, uint8_t channel, bool on,
                  tN2kMsg (&out)[2]) const;

  /// An ISO Request for the address claim of a bank's device whose claim
  /// this has not seen, so commands() can tell a Maretron device after a
  /// reboot without waiting for the device to claim again. One request per
  /// device until a claim answers it; false when there is nothing to ask.
  bool take_claim_request(tN2kMsg* out);

 private:
  struct Slot {
    Bank bank;
    bool used;
    bool asked;
  };

  Slot* slot_for(uint8_t instance);
  const Slot* slot_for(uint8_t instance) const;

  mutable std::mutex lock_;
  Slot slots_[kMaxBanks] = {};
};

}  // namespace espos_n2k

#endif  // ESPOS_N2K_SWITCH_BANKS_H_
