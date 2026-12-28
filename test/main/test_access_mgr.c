/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "unity.h"
#include "bjq_access_mgr.h"
#include "test_helpers.h"

static bjq_access_card_record_t make_card_record(const char *card_id, const uint8_t uid[4])
{
    bjq_access_card_record_t rec = {0};
    strlcpy(rec.card_id, card_id, sizeof(rec.card_id));
    strlcpy(rec.label, card_id, sizeof(rec.label));
    memcpy(rec.uid, uid, 4U);
    rec.uid_len = 4U;
    rec.access_flags = 1U;
    rec.enabled = true;
    rec.revoked = false;
    return rec;
}

TEST_CASE("access manager enroll verify grant unknown and revoke card", "[access_mgr]")
{
    test_erase_access_nvs();
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_init(NULL));

    static const uint8_t s_uid_known[4] = {0x01U, 0x02U, 0x03U, 0x04U};
    static const uint8_t s_uid_unknown[4] = {0xAAU, 0xBBU, 0xCCU, 0xDDU};
    bjq_access_card_record_t rec = make_card_record("card-test-01", s_uid_known);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_enroll_card(&rec));

    bjq_access_verify_result_t res = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_known, sizeof(s_uid_known), 0x08U, &res));
    TEST_ASSERT_TRUE(res.granted);
    TEST_ASSERT_EQUAL(BJQ_ACCESS_VERIFY_GRANTED, res.status);
    TEST_ASSERT_EQUAL_STRING("card-test-01", res.card_id);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_unknown, sizeof(s_uid_unknown), 0x08U, &res));
    TEST_ASSERT_FALSE(res.granted);
    TEST_ASSERT_EQUAL(BJQ_ACCESS_VERIFY_DENIED_UNKNOWN, res.status);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_revoke_card("card-test-01"));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_known, sizeof(s_uid_known), 0x08U, &res));
    TEST_ASSERT_FALSE(res.granted);
    TEST_ASSERT_EQUAL(BJQ_ACCESS_VERIFY_DENIED_REVOKED, res.status);
}

TEST_CASE("access manager brute force lockout exponential backoff and clear", "[access_mgr]")
{
    test_erase_access_nvs();

    bjq_access_config_t cfg = {
        .lockout_threshold = 3U,
        .lockout_cooldown_s = 1U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_init(&cfg));

    static const uint8_t s_uid_bad[4] = {0xDEU, 0xADU, 0xBEU, 0xEFU};
    bjq_access_verify_result_t res = {0};
    bjq_access_status_t st = {0};

    /* 3 invalid taps engage Tier-1 lockout (1 s) and bump multiplier to 2x. */
    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_bad, sizeof(s_uid_bad), 0x08U, &res));
        TEST_ASSERT_FALSE(res.granted);
    }

    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_get_status(&st));
    TEST_ASSERT_TRUE(st.locked_out);
    TEST_ASSERT_EQUAL_UINT32(2U, st.lockout_multiplier);

    /* Tap during active lockout returns DENIED_LOCKOUT without resetting cooldown. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_bad, sizeof(s_uid_bad), 0x08U, &res));
    TEST_ASSERT_FALSE(res.granted);
    TEST_ASSERT_EQUAL(BJQ_ACCESS_VERIFY_DENIED_LOCKOUT, res.status);

    /* Wait for 1 s Tier-1 lockout to expire, then trigger Tier-2 escalation (2 s, multiplier -> 4x). */
    vTaskDelay(pdMS_TO_TICKS(1150));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_get_status(&st));
    TEST_ASSERT_FALSE(st.locked_out);

    for (int i = 0; i < 3; ++i) {
        TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_bad, sizeof(s_uid_bad), 0x08U, &res));
        TEST_ASSERT_FALSE(res.granted);
    }
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_get_status(&st));
    TEST_ASSERT_TRUE(st.locked_out);
    TEST_ASSERT_EQUAL_UINT32(4U, st.lockout_multiplier);

    /* Manual admin clear resets lockout and multiplier back to 1x. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_clear_lockout());
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_get_status(&st));
    TEST_ASSERT_FALSE(st.locked_out);
    TEST_ASSERT_EQUAL_UINT32(0U, st.failed_attempts);
    TEST_ASSERT_EQUAL_UINT32(1U, st.lockout_multiplier);
}

TEST_CASE("access manager sync_cards replaces stored credential table", "[access_mgr]")
{
    test_erase_access_nvs();
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_init(NULL));

    static const uint8_t s_uid_old[4] = {0x11U, 0x11U, 0x11U, 0x11U};
    static const uint8_t s_uid_new_a[4] = {0x22U, 0x22U, 0x22U, 0x22U};
    static const uint8_t s_uid_new_b[4] = {0x33U, 0x33U, 0x33U, 0x33U};

    bjq_access_card_record_t old_rec = make_card_record("old-card", s_uid_old);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_enroll_card(&old_rec));

    bjq_access_card_record_t synced[2] = {
        make_card_record("sync-01", s_uid_new_a),
        make_card_record("sync-02", s_uid_new_b),
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_sync_cards(synced, 2U));

    bjq_access_verify_result_t res = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_old, sizeof(s_uid_old), 0x08U, &res));
    TEST_ASSERT_FALSE(res.granted);
    TEST_ASSERT_EQUAL(BJQ_ACCESS_VERIFY_DENIED_UNKNOWN, res.status);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_new_a, sizeof(s_uid_new_a), 0x08U, &res));
    TEST_ASSERT_TRUE(res.granted);
    TEST_ASSERT_EQUAL_STRING("sync-01", res.card_id);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_verify_uid(s_uid_new_b, sizeof(s_uid_new_b), 0x08U, &res));
    TEST_ASSERT_TRUE(res.granted);
    TEST_ASSERT_EQUAL_STRING("sync-02", res.card_id);

    bjq_access_card_record_t listed[4] = {0};
    size_t out_count = 0U;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_access_mgr_list_cards(listed, 4U, &out_count));
    TEST_ASSERT_EQUAL_UINT32(2U, (uint32_t)out_count);
}
