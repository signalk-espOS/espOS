/* SPDX-FileCopyrightText: 2026 Dirk Wahrheit */
/* SPDX-License-Identifier: Apache-2.0 */
#include <string.h>

#include "unity.h"
#include "safeboot.h"

static espos_ota_layout_t layout(int ota, bool factory, bool running_factory)
{
    espos_ota_slots_t s = { .ota_slots = ota, .have_factory = factory, .running_factory = running_factory };
    return espos_ota_layout_of(&s);
}

TEST_CASE("layout: two slots are A/B, factory plus one is safeboot", "[safeboot]")
{
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_AB, layout(2, false, false));
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_AB, layout(2, true, true));   /* the app can write the other slot */
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_APP, layout(1, true, false));
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_RECOVERY, layout(1, true, true));
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_SINGLE, layout(0, true, true)); /* the BLE gateway's partitions-4mb.csv */
    TEST_ASSERT_EQUAL(ESPOS_OTA_LAYOUT_SINGLE, layout(1, false, false));
    TEST_ASSERT_EQUAL_STRING("safeboot_recovery", espos_ota_layout_name(ESPOS_OTA_LAYOUT_RECOVERY));
}

static espos_ota_handoff_t job(void)
{
    espos_ota_handoff_t j = { .version = ESPOS_OTA_HANDOFF_VERSION };
    strcpy(j.project, "ble-gateway");
    strcpy(j.url, "http://pi/fw.bin");
    return j;
}

TEST_CASE("handoff: a record from another version or unterminated is no record", "[safeboot]")
{
    espos_ota_handoff_t j = job();
    TEST_ASSERT_TRUE(espos_ota_handoff_valid(&j));
    j.version = ESPOS_OTA_HANDOFF_VERSION + 1;
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(&j));
    j = job();
    memset(j.url, 'x', sizeof(j.url));
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(&j));
    j = job();
    j.url[0] = '\0';
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(&j));
    j = job();
    memset(j.project, 'x', sizeof(j.project));
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(&j));
    j = job();
    memset(j.build, 'x', sizeof(j.build));
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(&j));
    TEST_ASSERT_FALSE(espos_ota_handoff_valid(NULL));
}

TEST_CASE("handoff: backoff grows and stops growing", "[safeboot]")
{
    TEST_ASSERT_EQUAL_UINT32(0, espos_ota_handoff_backoff_s(0));
    TEST_ASSERT_EQUAL_UINT32(30, espos_ota_handoff_backoff_s(1));
    TEST_ASSERT_EQUAL_UINT32(120, espos_ota_handoff_backoff_s(2));
    TEST_ASSERT_EQUAL_UINT32(600, espos_ota_handoff_backoff_s(3));
    TEST_ASSERT_EQUAL_UINT32(1800, espos_ota_handoff_backoff_s(4));
    TEST_ASSERT_EQUAL_UINT32(espos_ota_handoff_backoff_s(4), espos_ota_handoff_backoff_s(200));
}

TEST_CASE("recovery: installs a job once the network is up and the backoff passed", "[safeboot]")
{
    espos_ota_handoff_t j = job();
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_WAIT, espos_ota_recovery_decide(&j, true, false, 0, 100, 0));
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_INSTALL, espos_ota_recovery_decide(&j, true, true, 0, 100, 0));
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_WAIT, espos_ota_recovery_decide(&j, false, true, 0, 100, 130));
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_INSTALL, espos_ota_recovery_decide(&j, false, true, 0, 130, 130));
}

TEST_CASE("recovery: a job is never left for an app that can still boot", "[safeboot]")
{
    /* After the handoff the app in ota_0 is intact and bootable; the job wins. */
    espos_ota_handoff_t j = job();
    TEST_ASSERT_NOT_EQUAL(ESPOS_OTA_RCV_BOOT_APP, espos_ota_recovery_decide(&j, true, false, 0, 0, 0));
}

TEST_CASE("recovery: without network for long it boots an app that is still whole", "[safeboot]")
{
    espos_ota_handoff_t j = job();
    const uint32_t off = ESPOS_OTA_RECOVERY_OFFLINE_S;
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_WAIT, espos_ota_recovery_decide(&j, true, false, off - 1, off - 1, 0));
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_BOOT_APP, espos_ota_recovery_decide(&j, true, false, off, off, 0));
    /* Nothing to go back to: keep waiting for the network. */
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_WAIT, espos_ota_recovery_decide(&j, false, false, off, off, 0));
}

TEST_CASE("recovery: after the last try runs the old app if it is whole, else stays", "[safeboot]")
{
    espos_ota_handoff_t j = job();
    j.tries = ESPOS_OTA_HANDOFF_TRIES;
    /* The attempts failed before the erase (a 404, the wrong project). */
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_BOOT_APP, espos_ota_recovery_decide(&j, true, true, 0, 99999, 0));
    /* An attempt erased the slot: wait for an install by hand. */
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_STAY, espos_ota_recovery_decide(&j, false, true, 0, 99999, 0));
}

TEST_CASE("recovery: without a job boots a bootable app, stays otherwise", "[safeboot]")
{
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_BOOT_APP, espos_ota_recovery_decide(NULL, true, false, 0, 0, 0));
    /* The bootloader fell back from ota_0: booting it again would fall back again. */
    TEST_ASSERT_EQUAL(ESPOS_OTA_RCV_STAY, espos_ota_recovery_decide(NULL, false, true, 0, 0, 0));
}

TEST_CASE("recovery: boots an app that rolled back offline again once online, a few times", "[safeboot]")
{
    /* The router was off when the new app started. */
    TEST_ASSERT_FALSE(espos_ota_recovery_retry_app(1, true, false));
    TEST_ASSERT_TRUE(espos_ota_recovery_retry_app(1, true, true));
    TEST_ASSERT_TRUE(espos_ota_recovery_retry_app(ESPOS_OTA_OFFLINE_RETRIES, true, true));
    /* The app's own network is what is broken: stop booting it. */
    TEST_ASSERT_FALSE(espos_ota_recovery_retry_app(ESPOS_OTA_OFFLINE_RETRIES + 1, true, true));
    /* It failed some other way, or the slot is no longer whole. */
    TEST_ASSERT_FALSE(espos_ota_recovery_retry_app(0, true, true));
    TEST_ASSERT_FALSE(espos_ota_recovery_retry_app(1, false, true));
}

TEST_CASE("recovery: the offline count belongs to one image", "[safeboot]")
{
    espos_ota_offline_mark_t m;
    espos_ota_offline_mark(&m, 4, "a1a1a1a1a1a1a1a1");
    TEST_ASSERT_EQUAL_UINT8(4, espos_ota_offline_count(&m, sizeof(m), "a1a1a1a1a1a1a1a1"));
    /* Another image starts with its full retries... */
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(&m, sizeof(m), "b2b2b2b2b2b2b2b2"));
    /* ...and reading for it leaves the first image's count alone. */
    TEST_ASSERT_EQUAL_UINT8(4, espos_ota_offline_count(&m, sizeof(m), "a1a1a1a1a1a1a1a1"));
    /* A slot with no image is an identity of its own. */
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(&m, sizeof(m), ""));
}

TEST_CASE("recovery: a damaged or cleared offline record counts as none", "[safeboot]")
{
    espos_ota_offline_mark_t m;
    espos_ota_offline_mark(&m, 2, "a1a1a1a1a1a1a1a1");
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(&m, sizeof(m) - 1, "a1a1a1a1a1a1a1a1"));
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(NULL, sizeof(m), "a1a1a1a1a1a1a1a1"));
    memset(m.app, 'a', sizeof(m.app));   /* no terminator */
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(&m, sizeof(m), "a1a1a1a1a1a1a1a1"));
    espos_ota_offline_mark(&m, 0, "a1a1a1a1a1a1a1a1");
    TEST_ASSERT_EQUAL_UINT8(0, espos_ota_offline_count(&m, sizeof(m), "a1a1a1a1a1a1a1a1"));
    /* An id longer than the field is cut, never overrun. */
    espos_ota_offline_mark(&m, 1, "a1a1a1a1a1a1a1a1ff");
    TEST_ASSERT_EQUAL_UINT8(1, espos_ota_offline_count(&m, sizeof(m), "a1a1a1a1a1a1a1a1"));
}
