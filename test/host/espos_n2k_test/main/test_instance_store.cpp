/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Saving the instances an MFD set: only changed keys, each on its own, only
 * over the value last loaded, and a change that could not be saved survives
 * the reload a save of the other key causes.
 */
#include "instance_store.h"
#include "unity.h"

using namespace espos_n2k::detail;

namespace
{

/// The settings store, with a write fault per key.
struct Store {
    int32_t value[kInstanceKeyCount] = { 7, 3 };
    bool write_fails[kInstanceKeyCount] = { false, false };
    int writes = 0;
    bool edited = false;

    /// Someone else's write, landing just before the conditional write.
    int32_t edit_before_write[kInstanceKeyCount] = { -1, -1 };

    esp_err_t write_if(InstanceKey k, int32_t expected, int32_t v, bool *swapped)
    {
        *swapped = false;
        if (edit_before_write[k] >= 0) {
            value[k] = edit_before_write[k];
            edit_before_write[k] = -1;
        }
        if (write_fails[k]) {
            return ESP_FAIL;
        }
        *swapped = value[k] == expected;
        if (*swapped) {
            value[k] = v;
            writes++;
        }
        return ESP_OK;
    }

    void load(InstanceStore &s) const
    {
        s.loaded(kDeviceInstanceKey, value[kDeviceInstanceKey]);
        s.loaded(kSystemInstanceKey, value[kSystemInstanceKey]);
    }

    bool save(InstanceStore &s, esp_err_t *err = nullptr)
    {
        return s.save([this](InstanceKey k, int32_t e, int32_t v, bool *sw) { return write_if(k, e, v, sw); }, err,
                      &edited);
    }
};

} // namespace

TEST_CASE("an unchanged key is never written", "[instances]")
{
    // The device instance read failed at boot, so the bus runs on 0; the MFD
    // changes only the system instance.
    Store st;
    InstanceStore s;
    s.loaded(kSystemInstanceKey, 3);
    s.changed(kSystemInstanceKey, 4);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(1, st.writes);
}

TEST_CASE("a failed save is kept and retried", "[instances]")
{
    Store st;
    InstanceStore s;
    st.load(s);
    st.write_fails[kSystemInstanceKey] = true;
    s.changed(kSystemInstanceKey, 4);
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

TEST_CASE("a key never read is not saved until it is", "[instances]")
{
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8);
    esp_err_t err = ESP_OK;
    TEST_ASSERT_FALSE(st.save(s, &err));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, err);
    TEST_ASSERT_EQUAL(0, st.writes);
    // The reload after the read fault: the bus change is newer than the
    // value read, so it stays pending, and goes in one retry later.
    st.load(s);
    TEST_ASSERT_EQUAL(8, s.effective(kDeviceInstanceKey, 7));
    TEST_ASSERT_FALSE(st.save(s));
    TEST_ASSERT_EQUAL(0, st.writes);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
}

static void partial_save(InstanceKey fails, InstanceKey saves)
{
    // Both instances change to 8/4; one write fails, the other key saves,
    // and its notification reloads the settings before the retry.
    Store st;
    InstanceStore s;
    st.load(s);
    s.changed(kDeviceInstanceKey, 8);
    s.changed(kSystemInstanceKey, 4);
    st.write_fails[fails] = true;
    TEST_ASSERT_FALSE(st.save(s));
    TEST_ASSERT_TRUE(s.pending(fails));
    TEST_ASSERT_FALSE(s.pending(saves));
    const int32_t want[kInstanceKeyCount] = { 8, 4 };
    TEST_ASSERT_EQUAL(want[saves], st.value[saves]);
    st.load(s);
    // The reload applies the pending value, not the stored one.
    TEST_ASSERT_EQUAL(want[fails], s.effective(fails, st.value[fails]));
    TEST_ASSERT_EQUAL(want[saves], s.effective(saves, st.value[saves]));
    st.write_fails[fails] = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
}

TEST_CASE("a device instance fault survives the system save", "[instances]")
{
    partial_save(kDeviceInstanceKey, kSystemInstanceKey);
}

TEST_CASE("a system instance fault survives the device save", "[instances]")
{
    partial_save(kSystemInstanceKey, kDeviceInstanceKey);
}

TEST_CASE("a value already stored is not written again", "[instances]")
{
    Store st;
    InstanceStore s;
    st.load(s);
    s.changed(kDeviceInstanceKey, 7);
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(0, st.writes);
    TEST_ASSERT_FALSE(s.pending());
}

TEST_CASE("a person's edit beats a pending change from the bus", "[instances]")
{
    // The MFD's 8 could not be saved; then someone sets 9 in the web UI.
    Store st;
    InstanceStore s;
    st.load(s);
    st.write_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8);
    TEST_ASSERT_FALSE(st.save(s));
    st.write_fails[kDeviceInstanceKey] = false;
    st.value[kDeviceInstanceKey] = 9;
    s.drop(kDeviceInstanceKey);
    TEST_ASSERT_EQUAL(9, s.effective(kDeviceInstanceKey, st.value[kDeviceInstanceKey]));
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
}

static void edit_kept(InstanceKey k, bool before_save)
{
    // The MFD sets 8; someone writes 9 before the save's conditional write,
    // either well before it (no notification yet) or right at it.
    Store st;
    InstanceStore s;
    st.load(s);
    s.changed(k, 8);
    if (before_save) {
        st.value[k] = 9;
    } else {
        st.edit_before_write[k] = 9;
    }
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_TRUE(st.edited);
    TEST_ASSERT_EQUAL(9, st.value[k]);
    TEST_ASSERT_EQUAL(0, st.writes);
    st.load(s);
    TEST_ASSERT_EQUAL(9, s.effective(k, st.value[k]));
}

TEST_CASE("a device instance edit before the save is kept", "[instances]")
{
    edit_kept(kDeviceInstanceKey, true);
}

TEST_CASE("a system instance edit before the save is kept", "[instances]")
{
    edit_kept(kSystemInstanceKey, true);
}

TEST_CASE("an edit at the conditional write is kept", "[instances]")
{
    edit_kept(kDeviceInstanceKey, false);
    edit_kept(kSystemInstanceKey, false);
}

TEST_CASE("a reload that finds an edit drops the bus change", "[instances]")
{
    // The save failed; someone wrote 9, and the settings are applied again
    // before that edit's notification is handled.
    Store st;
    InstanceStore s;
    st.load(s);
    st.write_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8);
    TEST_ASSERT_FALSE(st.save(s));
    st.value[kDeviceInstanceKey] = 9;
    st.load(s);
    TEST_ASSERT_FALSE(s.pending(kDeviceInstanceKey));
    TEST_ASSERT_EQUAL(9, s.effective(kDeviceInstanceKey, 9));
}

TEST_CASE("an edit read first after a fault waits for its notification", "[instances]")
{
    // The key was never read; the MFD sets 8; someone writes 9, and the
    // settings are applied before that edit's notification is handled.
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8);
    st.value[kDeviceInstanceKey] = 9;
    st.load(s);
    TEST_ASSERT_FALSE(st.save(s));
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
    s.drop(kDeviceInstanceKey); // the notification
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
}

TEST_CASE("an edit made while reads fail is kept", "[instances]")
{
    // A failed read leaves the last value read as the baseline, so a value
    // written meanwhile, even one that announced nothing, is never replaced.
    Store st;
    InstanceStore s;
    st.load(s);
    st.write_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8);
    TEST_ASSERT_FALSE(st.save(s));
    st.write_fails[kDeviceInstanceKey] = false;
    st.value[kDeviceInstanceKey] = 0;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(0, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_TRUE(st.edited);
}
