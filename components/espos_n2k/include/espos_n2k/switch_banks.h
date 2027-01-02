/* SPDX-FileCopyrightText: 2027 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SWITCH_BANKS_H_
#define ESPOS_N2K_SWITCH_BANKS_H_

#include <cstddef>
#include <cstdint>
#include <functional>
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
/// and the 126208 command to each device reporting the bank that claimed its
/// address with Maretron's manufacturer code.
///
/// Build with CONFIG_ESPOS_N2K_NODE. Feed every message a Node receives to
/// observe(), from the node's listener. All of it is safe from any task;
/// `now_ms` is any monotonic millisecond clock, the same one throughout.
namespace espos_n2k {

/// Manufacturer code Maretron claims addresses with (canboat's
/// MANUFACTURER_CODE lookup).
inline constexpr uint16_t kMaretronManufacturer = 137;

class SwitchBanks {
 public:
  /// Devices remembered per bank, counted over all banks: a bank reported
  /// by two devices (a relay module and a keypad showing its state) takes
  /// two. An entry gone stale is dropped at the next observe(); a table
  /// full of live ones replaces the one heard from longest ago.
  static constexpr size_t kMaxEntries = 32;
  /// A device whose 127501 has not been heard for this long is forgotten
  /// for switching: it left the bus, or moved to another address that a
  /// different device may have taken. Switch banks send 127501 every few
  /// seconds (15 s at most on the ones known here).
  static constexpr uint32_t kStaleMs = 60000;
  /// How long to wait for the answer to a claim request before asking again.
  static constexpr uint32_t kClaimRetryMs = 10000;
  static constexpr uint16_t kUnknownManufacturer = 0xFFFF;

  struct Bank {
    uint8_t instance;
    uint8_t source;         ///< address of a device that reports it
    uint16_t manufacturer;  ///< kUnknownManufacturer until its claim is seen
  };

  /// Learns which devices report which bank (127501) and who each device is
  /// (60928 ISO Address Claim).
  void observe(const tN2kMsg& msg, uint32_t now_ms);

  /// A device heard reporting the bank within kStaleMs, the Maretron one
  /// first if there is one; false when none was.
  bool find(uint8_t instance, uint32_t now_ms, Bank* out) const;

  using SendFn = std::function<void(const tN2kMsg&)>;

  /// Hands `send` the messages that switch `channel` (1..28) of `bank` on or
  /// off, in the order to send them, and returns how many: 0 for a bad bank
  /// or channel, else 127502 and a 126208 command for each Maretron device
  /// heard reporting the bank. `send` runs on the caller's task, one message
  /// at a time, with nothing locked: Node::send() is what it is for. The
  /// switch state itself comes back in the device's next 127501; nothing
  /// here assumes it changed.
  size_t commands(uint8_t bank, uint8_t channel, bool on, uint32_t now_ms,
                  const SendFn& send) const;

  /// An ISO Request for the address claim of a device reporting a bank
  /// whose claim this has not seen, so commands() can tell a Maretron device
  /// after a reboot without waiting for the device to claim again. Call it
  /// now and then (every second is plenty): a device is asked again after
  /// kClaimRetryMs without an answer, so a request that was not sent or got
  /// no answer is not the last. False when there is nothing to ask.
  bool take_claim_request(uint32_t now_ms, tN2kMsg* out);

 private:
  struct Entry {
    Bank bank;
    uint32_t heard_ms;
    uint32_t asked_ms;
    bool used;
    bool asked;
  };

  // Time since `then`, taking a `then` up to a minute ahead of `now` as
  // just now: another task may have recorded a report after the caller
  // read its clock.
  void retire(uint32_t now_ms);

  static uint32_t since(uint32_t now_ms, uint32_t then_ms) {
    return then_ms - now_ms < kStaleMs ? 0 : now_ms - then_ms;
  }
  static bool fresh(const Entry& e, uint32_t now_ms) {
    return e.used && since(now_ms, e.heard_ms) < kStaleMs;
  }

  mutable std::mutex lock_;
  Entry entries_[kMaxEntries] = {};
};

}  // namespace espos_n2k

#endif  // ESPOS_N2K_SWITCH_BANKS_H_
