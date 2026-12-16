/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#ifndef ESPOS_N2K_SRC_INSTANCE_STORE_H_
#define ESPOS_N2K_SRC_INSTANCE_STORE_H_

#include <cstdint>

#include "esp_err.h"

namespace espos_n2k {
namespace detail {

enum InstanceKey : uint8_t {
  kDeviceInstanceKey = 0,
  kSystemInstanceKey = 1,
  kInstanceKeyCount = 2,
};

/// Saving the instances an MFD set on the bus, one key at a time.
///
/// Only a key the bus changed is saved, with the value it changed to. The
/// other key may hold a default the node fell back to when its setting could
/// not be read at start, and writing that back would replace the stored
/// instance for good. A change that could not be saved stays pending, and
/// wins over the stored value when settings are applied again (saving the
/// other key notifies, which reloads both), until a later save gets it in.
///
/// A save writes only over the value the settings held when they were last
/// read (`loaded`). Anything else in the store is an edit the node has not
/// applied yet, however it got there: it wins, and the change from the bus
/// is dropped. Until a key has been read, it is not saved at all, and the
/// first value read for a pending key is held for one retry before a save
/// goes over it: it may be an edit whose notification is still on its way.
/// Header-only and IDF-free apart from esp_err_t, so it is host-tested.
class InstanceStore {
 public:
  /// The bus now uses `value` for `key`.
  void changed(InstanceKey key, int32_t value) {
    value_[key] = value;
    pending_[key] = true;
  }

  /// Applying the settings read `stored` for `key`. A value that moved
  /// since the last read was written by someone else, and wins over a
  /// change from the bus not saved yet, even before its notification comes.
  /// A read that fails changes nothing: the last value read stays the one a
  /// save may go over.
  void loaded(InstanceKey key, int32_t stored) {
    if (known_[key] && stored != stored_[key]) pending_[key] = false;
    if (!known_[key] && pending_[key]) held_[key] = true;
    stored_[key] = stored;
    known_[key] = true;
  }

  /// A person set `key` in the settings: that wins over a change from the
  /// bus not saved yet.
  void drop(InstanceKey key) { pending_[key] = false; }

  bool pending() const {
    return pending_[kDeviceInstanceKey] || pending_[kSystemInstanceKey];
  }

  bool pending(InstanceKey key) const { return pending_[key]; }

  /// What settings -> NAME should use for `key`, given what the store holds.
  int32_t effective(InstanceKey key, int32_t stored) const {
    return pending_[key] ? value_[key] : stored;
  }

  /// Saves every pending key. `write_if(key, expected, value, bool*
  /// swapped)` returns esp_err_t and writes only while the key still holds
  /// `expected`. A key whose write fails, or that was never read, stays
  /// pending, as does a held one (until the next call); the first such
  /// error goes to `*first_err` when given. A key someone else changed is
  /// dropped and `*edited` set, so the caller applies the settings again.
  /// True when nothing is left pending.
  template <class WriteIf>
  bool save(WriteIf write_if, esp_err_t* first_err = nullptr,
            bool* edited = nullptr) {
    for (uint8_t i = 0; i < kInstanceKeyCount; i++) {
      const auto key = static_cast<InstanceKey>(i);
      if (!pending_[key]) continue;
      esp_err_t err = ESP_ERR_INVALID_STATE;
      bool swapped = false;
      if (held_[key]) {
        held_[key] = false;
      } else if (known_[key]) {
        swapped = stored_[key] == value_[key];
        err = swapped ? ESP_OK
                      : write_if(key, stored_[key], value_[key], &swapped);
      }
      if (err != ESP_OK) {
        if (first_err && *first_err == ESP_OK) *first_err = err;
        continue;
      }
      pending_[key] = false;
      if (swapped) {
        stored_[key] = value_[key];
      } else {
        // Read again before any save: the edit is the new baseline.
        known_[key] = false;
        if (edited) *edited = true;
      }
    }
    return !pending();
  }

 private:
  int32_t value_[kInstanceKeyCount] = {0, 0};
  bool pending_[kInstanceKeyCount] = {false, false};
  int32_t stored_[kInstanceKeyCount] = {0, 0};
  bool known_[kInstanceKeyCount] = {false, false};
  bool held_[kInstanceKeyCount] = {false, false};
};

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_INSTANCE_STORE_H_
