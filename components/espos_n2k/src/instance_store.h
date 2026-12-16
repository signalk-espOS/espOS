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
/// Header-only and IDF-free apart from esp_err_t, so it is host-tested.
class InstanceStore {
 public:
  /// The bus now uses `value` for `key`.
  void changed(InstanceKey key, int32_t value) {
    value_[key] = value;
    pending_[key] = true;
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

  /// Saves every pending key. `read(key, int32_t*)` and
  /// `write_if(key, expected, value, bool* swapped)` return esp_err_t;
  /// write_if writes only while the key still holds `expected`, so a value
  /// someone wrote after the read is kept, and the change from the bus is
  /// dropped for it. A key whose read or write fails stays pending; the
  /// first such error goes to `*first_err` when given. True when nothing is
  /// left pending.
  template <class Read, class WriteIf>
  bool save(Read read, WriteIf write_if, esp_err_t* first_err = nullptr) {
    for (uint8_t i = 0; i < kInstanceKeyCount; i++) {
      const auto key = static_cast<InstanceKey>(i);
      if (!pending_[key]) continue;
      int32_t cur = 0;
      esp_err_t err = read(key, &cur);
      if (err == ESP_OK && cur != value_[key]) {
        bool swapped = false;
        err = write_if(key, cur, value_[key], &swapped);
      }
      if (err == ESP_OK) {
        pending_[key] = false;
      } else if (first_err && *first_err == ESP_OK) {
        *first_err = err;
      }
    }
    return !pending();
  }

 private:
  int32_t value_[kInstanceKeyCount] = {0, 0};
  bool pending_[kInstanceKeyCount] = {false, false};
};

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_INSTANCE_STORE_H_
