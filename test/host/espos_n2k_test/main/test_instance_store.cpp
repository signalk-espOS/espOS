/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Saving the instances an MFD set: only changed keys, each on its own, never
 * over a write that came after the change, and a change that could not be
 * saved survives the reload a save of the other key causes.
 */
#include "instance_store.h"
#include "unity.h"

using namespace espos_n2k::detail;

namespace
{

/// The settings store, with a write log like espos_config's and a write
/// fault per key.
struct Store {
    int32_t value[kInstanceKeyCount] = { 7, 3 };
    uint32_t written_at[kInstanceKeyCount] = { 0, 0 };
    uint32_t clock = 0;
    uint32_t floor = 0;
    bool read_fails = false;
    bool write_fails[kInstanceKeyCount] = { false, false };
    int writes = 0;
    bool edited = false;
    bool unknown = false;

    uint32_t stamp() const { return clock; }

    /// Someone else's write: a person, an import, a reset.
    void edit(InstanceKey k, int32_t v)
    {
        value[k] = v;
        written_at[k] = ++clock;
    }

    esp_err_t write(InstanceKey k, uint32_t since, int32_t v, bool *swapped)
    {
        *swapped = false;
        /* As espos_config_set_i32_unless_written: the write log is looked
         * at before the backend is touched. */
        if (written_at[k] > since) {
            return ESP_OK;
        }
        if (since < floor) {
            return ESP_ERR_INVALID_VERSION;
        }
        if (write_fails[k]) {
            return ESP_FAIL;
        }
        value[k] = v;
        written_at[k] = ++clock;
        *swapped = true;
        writes++;
        return ESP_OK;
    }

    /// Writes elsewhere pushed the write log past everything up to now.
    void forget()
    {
        floor = ++clock;
        written_at[kDeviceInstanceKey] = written_at[kSystemInstanceKey] = 0;
    }

    /// The node read the store, as apply_settings() does.
    void load(InstanceStore &s, InstanceKey k) { s.loaded(k, value[k], clock); }

    bool save(InstanceStore &s, esp_err_t *err = nullptr)
    {
        return s.save([this](InstanceKey k, uint32_t since, int32_t v, bool *sw) { return write(k, since, v, sw); },
                      [this](InstanceKey k, int32_t *v, uint32_t *at) {
                          *at = clock;
                          *v = value[k];
                          return read_fails ? ESP_FAIL : ESP_OK;
                      },
                      err, &edited, &unknown);
    }
};

} // namespace

TEST_CASE("an unchanged key is never written", "[instances]")
{
    // The device instance read failed at boot, so the bus runs on 0; the MFD
    // changes only the system instance.
    Store st;
    InstanceStore s;
    s.changed(kSystemInstanceKey, 4, st.stamp());
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(1, st.writes);
}

TEST_CASE("a failed save is kept and retried", "[instances]")
{
    Store st;
    InstanceStore s;
    st.write_fails[kSystemInstanceKey] = true;
    s.changed(kSystemInstanceKey, 4, st.stamp());
    esp_err_t err = ESP_OK;
    TEST_ASSERT_FALSE(st.save(s, &err));
    TEST_ASSERT_EQUAL(ESP_FAIL, err);
    TEST_ASSERT_EQUAL(3, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(4, s.effective(kSystemInstanceKey, st.value[kSystemInstanceKey]));
    st.write_fails[kSystemInstanceKey] = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(3, s.effective(kSystemInstanceKey, 3));
    TEST_ASSERT_FALSE(st.edited);
}

static void partial_save(InstanceKey fails, InstanceKey saves)
{
    // Both instances change to 8/4; one write fails, the other key saves,
    // and its notification reloads the settings before the retry. The save
    // of one key is no edit of the other.
    Store st;
    InstanceStore s;
    const uint32_t stamp = st.stamp();
    s.changed(kDeviceInstanceKey, 8, stamp);
    s.changed(kSystemInstanceKey, 4, stamp);
    st.write_fails[fails] = true;
    TEST_ASSERT_FALSE(st.save(s));
    TEST_ASSERT_TRUE(s.pending(fails));
    TEST_ASSERT_FALSE(s.pending(saves));
    const int32_t want[kInstanceKeyCount] = { 8, 4 };
    TEST_ASSERT_EQUAL(want[saves], st.value[saves]);
    // The reload applies the pending value, not the stored one.
    TEST_ASSERT_EQUAL(want[fails], s.effective(fails, st.value[fails]));
    TEST_ASSERT_EQUAL(want[saves], s.effective(saves, st.value[saves]));
    st.write_fails[fails] = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
    TEST_ASSERT_FALSE(st.edited);
}

TEST_CASE("a device instance fault survives the system save", "[instances]")
{
    partial_save(kDeviceInstanceKey, kSystemInstanceKey);
}

TEST_CASE("a system instance fault survives the device save", "[instances]")
{
    partial_save(kSystemInstanceKey, kDeviceInstanceKey);
}

TEST_CASE("an edit from before the bus change does not cancel it", "[instances]")
{
    // Someone sets 9, then an MFD sets 8 in a later pass; the 9's
    // notification arrives only then. The bus change is the newer one.
    Store st;
    InstanceStore s;
    st.edit(kDeviceInstanceKey, 9);
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_FALSE(st.edited);
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
}

TEST_CASE("an edit wins over a pending change while writes fail", "[instances]")
{
    // The MFD's 8 could not be saved; someone stores 9, and the store
    // fails again for the retry: the 9 is still newer, so the 8 goes.
    Store st;
    InstanceStore s;
    st.write_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    TEST_ASSERT_FALSE(st.save(s));
    st.edit(kDeviceInstanceKey, 9);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_EQUAL(9, s.effective(kDeviceInstanceKey, st.value[kDeviceInstanceKey]));
}

TEST_CASE("a lost write history alone does not drop a bus change", "[instances]")
{
    // The node read 3; the MFD sets 8; then enough other settings are
    // written that the store can no longer tell whether the key was.
    Store st;
    InstanceStore s;
    st.value[kDeviceInstanceKey] = 3;
    st.load(s, kDeviceInstanceKey);
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    st.forget();
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_FALSE(st.edited);
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
}

TEST_CASE("a reload while a save is pending keeps its baseline", "[instances]")
{
    // The node read 3; the MFD sets 8; the save fails, other writes move
    // the stamp, and the settings are read again before the retry.
    Store st;
    InstanceStore s;
    st.value[kSystemInstanceKey] = 3;
    st.load(s, kSystemInstanceKey);
    st.write_fails[kSystemInstanceKey] = true;
    s.changed(kSystemInstanceKey, 8, st.stamp());
    TEST_ASSERT_FALSE(st.save(s));
    st.edit(kDeviceInstanceKey, 1);
    st.load(s, kSystemInstanceKey);
    st.write_fails[kSystemInstanceKey] = false;
    st.forget();
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_FALSE(st.edited);
    TEST_ASSERT_EQUAL(8, st.value[kSystemInstanceKey]);
}

TEST_CASE("a failed reread keeps the bus change pending", "[instances]")
{
    Store st;
    InstanceStore s;
    st.value[kDeviceInstanceKey] = 3;
    st.load(s, kDeviceInstanceKey);
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    st.forget();
    st.read_fails = true;
    esp_err_t err = ESP_OK;
    TEST_ASSERT_FALSE(st.save(s, &err));
    TEST_ASSERT_EQUAL(ESP_FAIL, err);
    TEST_ASSERT_FALSE(st.edited);
    TEST_ASSERT_EQUAL(8, s.effective(kDeviceInstanceKey, st.value[kDeviceInstanceKey]));
    st.read_fails = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
}

TEST_CASE("a lost write history with a changed value drops the bus change", "[instances]")
{
    Store st;
    InstanceStore s;
    st.value[kDeviceInstanceKey] = 3;
    st.load(s, kDeviceInstanceKey);
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    st.edit(kDeviceInstanceKey, 9);
    st.forget();
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_FALSE(st.unknown);
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
}

TEST_CASE("a value read after the bus change says nothing about before", "[instances]")
{
    // The read came after the edit: it cannot show the key unchanged.
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    st.edit(kDeviceInstanceKey, 9);
    st.load(s, kDeviceInstanceKey);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_FALSE(st.unknown);
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
}

TEST_CASE("an edit back to the value read is still an edit", "[instances]")
{
    // The node read 7; the MFD sets 8 and the save fails; someone saves 7
    // to cancel it. The log has that write, so the 8 goes.
    Store st;
    InstanceStore s;
    st.value[kDeviceInstanceKey] = 7;
    st.load(s, kDeviceInstanceKey);
    st.write_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    TEST_ASSERT_FALSE(st.save(s));
    st.write_fails[kDeviceInstanceKey] = false;
    st.edit(kDeviceInstanceKey, 7);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
}

static void edit_kept(InstanceKey k, int32_t edit)
{
    // The MFD sets 8 and the save fails; then someone writes `edit`, with no
    // notification yet, or none at all (the default over an unreadable
    // value, or the value already stored).
    Store st;
    InstanceStore s;
    st.write_fails[k] = true;
    s.changed(k, 8, st.stamp());
    TEST_ASSERT_FALSE(st.save(s));
    st.write_fails[k] = false;
    st.edit(k, edit);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_EQUAL(edit, st.value[k]);
    TEST_ASSERT_EQUAL(0, st.writes);
    TEST_ASSERT_EQUAL(edit, s.effective(k, st.value[k]));
}

TEST_CASE("a device instance edit after the change is kept", "[instances]")
{
    edit_kept(kDeviceInstanceKey, 9);
    edit_kept(kDeviceInstanceKey, 0);
    edit_kept(kDeviceInstanceKey, 7);
}

TEST_CASE("a system instance edit after the change is kept", "[instances]")
{
    edit_kept(kSystemInstanceKey, 9);
    edit_kept(kSystemInstanceKey, 0);
    edit_kept(kSystemInstanceKey, 3);
}

TEST_CASE("an edit before the change loses to it", "[instances]")
{
    // The edit came first, the MFD's change after it: the bus is newer.
    Store st;
    InstanceStore s;
    st.edit(kDeviceInstanceKey, 9);
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_FALSE(st.edited);
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
}

TEST_CASE("a value already stored is saved without harm", "[instances]")
{
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 7, st.stamp());
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_FALSE(s.pending());
}

TEST_CASE("a lost write history without a value read first is reported", "[instances]")
{
    // Nothing was read before the bus change and the log cannot reach
    // back: the setting is kept, and the caller is told why.
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8, st.stamp());
    st.forget();
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_TRUE(st.unknown);
    TEST_ASSERT_EQUAL(0, st.writes);
}
