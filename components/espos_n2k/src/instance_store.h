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
    // What the store held when the bus changed, kept with the change: a
    // later loaded() must not replace it.
    base_[key] = stored_[key];
    base_at_[key] = stored_at_[key];
    base_known_[key] = stored_known_[key];
  }

  bool pending() const {
    return pending_[kDeviceInstanceKey] || pending_[kSystemInstanceKey];
  }

  bool pending(InstanceKey key) const { return pending_[key]; }

  /// What settings -> NAME should use for `key`, given what the store holds.
  int32_t effective(InstanceKey key, int32_t stored) const {
    return pending_[key] ? value_[key] : stored;
  }

  /// The store held `value` for `key` at write stamp `stamp`: nothing was
  /// written between taking the stamp and reading the value.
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
  /// the caller applies the settings again. So is one with no such value to
  /// go by, which also sets `*unknown`: the store cannot tell, and the
  /// person's setting is the one kept. True when nothing is left pending.
  template <class Write, class Reread>
  bool save(Write write, Reread reread, esp_err_t* first_err = nullptr,
            bool* edited = nullptr, bool* unknown = nullptr) {
    for (uint8_t i = 0; i < kInstanceKeyCount; i++) {
      const auto key = static_cast<InstanceKey>(i);
      if (!pending_[key]) continue;
      bool swapped = false;
      esp_err_t err = write(key, since_[key], value_[key], &swapped);
      if (err == ESP_ERR_INVALID_VERSION) {
        // The log cannot say: the value can, if it was read before. A
        // failed read says nothing either way, so the change stays pending.
        bool unchanged = false;
        if (!baseline_ok(key) && unknown) *unknown = true;
        err = unchanged_since(key, reread, &unchanged);
        if (err == ESP_OK && unchanged) {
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
  // Only a value read before the bus change can say what it was then.
  bool baseline_ok(InstanceKey key) const {
    return base_known_[key] &&
           static_cast<int32_t>(since_[key] - base_at_[key]) >= 0;
  }

  template <class Reread>
  esp_err_t unchanged_since(InstanceKey key, Reread reread, bool* unchanged) {
    *unchanged = false;
    if (!baseline_ok(key)) return ESP_OK;
    int32_t cur = 0;
    const esp_err_t err = reread(key, &cur, &recheck_at_);
    *unchanged = err == ESP_OK && cur == base_[key];
    return err;
  }

  int32_t value_[kInstanceKeyCount] = {0, 0};
  uint32_t since_[kInstanceKeyCount] = {0, 0};
  bool pending_[kInstanceKeyCount] = {false, false};
  int32_t stored_[kInstanceKeyCount] = {0, 0};
  uint32_t stored_at_[kInstanceKeyCount] = {0, 0};
  bool stored_known_[kInstanceKeyCount] = {false, false};
  int32_t base_[kInstanceKeyCount] = {0, 0};
  uint32_t base_at_[kInstanceKeyCount] = {0, 0};
  bool base_known_[kInstanceKeyCount] = {false, false};
  uint32_t recheck_at_ = 0;
};

}  // namespace detail
}  // namespace espos_n2k

#endif  // ESPOS_N2K_SRC_INSTANCE_STORE_H_
