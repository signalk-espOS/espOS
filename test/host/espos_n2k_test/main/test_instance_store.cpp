/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit
 * SPDX-License-Identifier: Apache-2.0
 *
 * Saving the instances an MFD set: only changed keys, each on its own, and
 * a change that could not be saved survives the reload a save of the other
 * key causes.
 */
#include "instance_store.h"
#include "unity.h"

using namespace espos_n2k::detail;

namespace
{

/// The settings store, with a read fault per key.
struct Store {
    int32_t value[kInstanceKeyCount] = { 7, 3 };
    bool read_fails[kInstanceKeyCount] = { false, false };
    int writes = 0;

    esp_err_t read(InstanceKey k, int32_t *v) const
    {
        if (read_fails[k]) {
            return ESP_FAIL;
        }
        *v = value[k];
        return ESP_OK;
    }

    /// Someone else's write, landing between the save's read and its write.
    int32_t edit_after_read[kInstanceKeyCount] = { -1, -1 };

    esp_err_t write_if(InstanceKey k, int32_t expected, int32_t v, bool *swapped)
    {
        if (edit_after_read[k] >= 0) {
            value[k] = edit_after_read[k];
            edit_after_read[k] = -1;
        }
        *swapped = value[k] == expected;
        if (*swapped) {
            value[k] = v;
            writes++;
        }
        return ESP_OK;
    }

    bool save(InstanceStore &s)
    {
        return s.save([this](InstanceKey k, int32_t *v) { return read(k, v); },
                      [this](InstanceKey k, int32_t e, int32_t v, bool *sw) { return write_if(k, e, v, sw); });
    }
};

} // namespace

TEST_CASE("an unchanged key is never written", "[instances]")
{
    // The device instance read failed at boot, so the bus runs on 0; the MFD
    // changes only the system instance.
    Store st;
    InstanceStore s;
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
    st.read_fails[kSystemInstanceKey] = true;
    s.changed(kSystemInstanceKey, 4);
    esp_err_t err = ESP_OK;
    TEST_ASSERT_FALSE(s.save([&](InstanceKey k, int32_t *v) { return st.read(k, v); },
                             [&](InstanceKey k, int32_t e, int32_t v, bool *sw) { return st.write_if(k, e, v, sw); },
                             &err));
    TEST_ASSERT_EQUAL(ESP_FAIL, err);
    TEST_ASSERT_EQUAL(3, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(4, s.effective(kSystemInstanceKey, st.value[kSystemInstanceKey]));
    st.read_fails[kSystemInstanceKey] = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
    TEST_ASSERT_EQUAL(7, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(3, s.effective(kSystemInstanceKey, 3));
}

static void partial_save(InstanceKey fails, InstanceKey saves)
{
    // Both instances change to 8/4; one read fails, the other key saves,
    // and its notification reloads the settings before the retry.
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8);
    s.changed(kSystemInstanceKey, 4);
    st.read_fails[fails] = true;
    TEST_ASSERT_FALSE(st.save(s));
    TEST_ASSERT_TRUE(s.pending(fails));
    TEST_ASSERT_FALSE(s.pending(saves));
    const int32_t want[kInstanceKeyCount] = { 8, 4 };
    TEST_ASSERT_EQUAL(want[saves], st.value[saves]);
    // The reload applies the pending value, not the stored one.
    TEST_ASSERT_EQUAL(want[fails], s.effective(fails, st.value[fails]));
    TEST_ASSERT_EQUAL(want[saves], s.effective(saves, st.value[saves]));
    st.read_fails[fails] = false;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(8, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(4, st.value[kSystemInstanceKey]);
}

TEST_CASE("a device instance read fault survives the system save", "[instances]")
{
    partial_save(kDeviceInstanceKey, kSystemInstanceKey);
}

TEST_CASE("a system instance read fault survives the device save", "[instances]")
{
    partial_save(kSystemInstanceKey, kDeviceInstanceKey);
}

TEST_CASE("a value already stored is not written again", "[instances]")
{
    Store st;
    InstanceStore s;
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
    st.read_fails[kDeviceInstanceKey] = true;
    s.changed(kDeviceInstanceKey, 8);
    TEST_ASSERT_FALSE(st.save(s));
    st.read_fails[kDeviceInstanceKey] = false;
    st.value[kDeviceInstanceKey] = 9;
    s.drop(kDeviceInstanceKey);
    TEST_ASSERT_EQUAL(9, s.effective(kDeviceInstanceKey, st.value[kDeviceInstanceKey]));
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
}

TEST_CASE("an edit between the read and the write is kept", "[instances]")
{
    Store st;
    InstanceStore s;
    s.changed(kDeviceInstanceKey, 8);
    st.edit_after_read[kDeviceInstanceKey] = 9;
    TEST_ASSERT_TRUE(st.save(s));
    TEST_ASSERT_EQUAL(9, st.value[kDeviceInstanceKey]);
    TEST_ASSERT_EQUAL(0, st.writes);
    TEST_ASSERT_EQUAL(9, s.effective(kDeviceInstanceKey, st.value[kDeviceInstanceKey]));
}
