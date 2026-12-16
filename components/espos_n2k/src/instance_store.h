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
/// Each change carries the store's write stamp from before the bus could
/// have made it (espos_config_write_stamp()), and is saved only if nobody
/// wrote the key since: a person's edit after the change wins, whatever it
/// wrote and whether or not the store could be read meanwhile or its
/// notification has come. Header-only and IDF-free apart from esp_err_t,
/// so it is host-tested.
class InstanceStore {
 public:
  /// The bus now uses `value` for `key`; `stamp` was taken before the bus
  /// was read.
  void changed(InstanceKey key, int32_t value, uint32_t stamp) {
    value_[key] = value;
    since_[key] = stamp;
    pending_[key] = true;
  }

  bool pending() const {
    return pending_[kDeviceInstanceKey] || pending_[kSystemInstanceKey];
  }

  bool pending(InstanceKey key) const { return pending_[key]; }

  /// What settings -> NAME should use for `key`, given what the store holds.
  int32_t effective(InstanceKey key, int32_t stored) const {
    return pending_[key] ? value_[key] : stored;
  }

  /// The store held `value` for `key` when it was last read, by a read that
  /// began at write stamp `stamp`.
  void loaded(InstanceKey key, int32_t value, uint32_t stamp) {
    stored_[key] = value;
    stored_at_[key] = stamp;
    stored_known_[key] = true;
  }

  /// The last read of `key` failed: nothing is known of what the store has.
  void unloaded(InstanceKey key) { stored_known_[key] = false; }

  /// Saves every pending key. `write(key, since, value, bool* swapped)`
  /// returns esp_err_t and writes only if nobody wrote the key since
  /// `since`. A key whose write fails stays pending; the first such error
  /// goes to `*first_err` when given.
  ///
  /// `write` answers ESP_ERR_INVALID_VERSION when the store's write log no
  /// longer reaches back to `since`. Then `reread(key, int32_t* value,
  /// uint32_t* stamp)`, which takes the stamp and then reads the key, decides:
  /// a key that still holds what was read before the bus changed it was not
  /// edited in any way that matters, and is written unless written after
  /// that read. A key someone wrote since is dropped and `*edited` set, so
  /// the caller applies the settings again. True when nothing is left
  /// pending.
  template <class Write, class Reread>
  bool save(Write write, Reread reread, esp_err_t* first_err = nullptr,
            bool* edited = nullptr) {
    for (uint8_t i = 0; i < kInstanceKeyCount; i++) {
      const auto key = static_cast<InstanceKey>(i);
      if (!pending_[key]) continue;
      bool swapped = false;
      esp_err_t err = write(key, since_[key], value_[key], &swapped);
      if (err == ESP_ERR_INVALID_VERSION) {
        // The log cannot say: the value can, if it was read before.
        err = ESP_OK;
        if (unchanged_since(key, reread)) {
          err = write(key, recheck_at_, value_[key], &swapped);
        }
      }
      if (err != ESP_OK) {
        if (first_err && *first_err == ESP_OK) *first_err = err;
        continue;
      }
      pending_[key] = false;
      if (!swapped && edited) *edited = true;
    }
    return !pending();
  }

 private:
  template <class Reread>
  bool unchanged_since(InstanceKey key, Reread reread) {
    // Only a value read before the bus change can say what it was then.
    if (!stored_known_[key] ||
        static_cast<int32_t>(since_[key] - stored_at_[key]) < 0) {
      return false;
    }
    int32_t cur = 0;
    return reread(key, &cur, &recheck_at_) == ESP_OK && cur == stored_[key];
  }

  int32_t value_[kInstanceKeyCount] = {0, 0};
  uint32_t since_[kInstanceKeyCount] = {0, 0};
  bool pending_[kInstanceKeyCount] = {false, false};
  int32_t stored_[kInstanceKeyCount] = {0, 0};
  uint32_t stored_at_[kInstanceKeyCount] = {0, 0};
  bool stored_known_[kInstanceKeyCount] = {false, false};
  uint32_t recheck_at_ = 0;
};

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_INSTANCE_STORE_H_
