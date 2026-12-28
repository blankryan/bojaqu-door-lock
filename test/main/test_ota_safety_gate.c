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
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_lock_types.h"
#include "bjq_ota_svc.h"
#include "test_helpers.h"

static bool mock_call_blocker_cb(void *user_ctx)
{
    const bool *call_active = (const bool *)user_ctx;
    return (call_active != NULL) ? *call_active : false;
}

TEST_CASE("OTA safety gate allows reboot when locked closed quiet and idle", "[ota_safety_gate]")
{
    test_start_lock_core(2000U, 2000U, 150U, 300U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(NULL));

    TEST_ASSERT_TRUE(bjq_lock_core_is_safe_for_ota());
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());
}

TEST_CASE("OTA safety gate blocks reboot while unlocked door open or in alarm", "[ota_safety_gate]")
{
    test_start_lock_core(2000U, 250U, 150U, 300U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(NULL));
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());

    /* Blocked while UNLOCKED. */
    bjq_lock_cmd_t unlock_cmd = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .duration_ms = 2000U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&unlock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    /* Blocked while DOOR_OPEN and DOOR_AJAR_ALARM. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_DOOR_OPEN, 300U));
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_DOOR_AJAR_ALARM, 600U));
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    /* Closing door and completing settle restores safe state. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 500U));
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());

    /* Blocked during FORCED_OPEN_ALARM until closed and cleared. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, 300U));
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    vTaskDelay(pdMS_TO_TICKS(80));
    bjq_lock_cmd_t clear_cmd = {
        .type = BJQ_LOCK_CMD_CLEAR_ALARM,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&clear_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());
}

TEST_CASE("OTA safety gate blocks reboot during lockout and RFID quiet window", "[ota_safety_gate]")
{
    test_start_lock_core(2000U, 2000U, 150U, 300U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(NULL));

    /* Blocked during LOCKOUT. */
    bjq_lock_cmd_t lockout_cmd = {
        .type = BJQ_LOCK_CMD_ENTER_LOCKOUT,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 5000U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lockout_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKOUT, 300U));
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    bjq_lock_cmd_t clear_cmd = {
        .type = BJQ_LOCK_CMD_CLEAR_ALARM,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&clear_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));

    /* Blocked immediately after RFID activity until ota_rfid_quiet_ms (300 ms) elapses. */
    bjq_lock_core_notify_rfid_activity();
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    vTaskDelay(pdMS_TO_TICKS(350));
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());
}

TEST_CASE("OTA safety gate blocks reboot during active WebRTC intercom call", "[ota_safety_gate]")
{
    test_start_lock_core(2000U, 2000U, 150U, 300U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(NULL));

    bool call_active = false;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_register_reboot_blocker_cb(mock_call_blocker_cb, &call_active));
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());

    /* Active intercom call must defer reboot even while door is closed, LOCKED, and quiet. */
    call_active = true;
    TEST_ASSERT_TRUE(bjq_lock_core_is_safe_for_ota());
    TEST_ASSERT_FALSE(bjq_ota_svc_is_safe_to_reboot());

    /* Hanging up the call re-enables safe reboot. */
    call_active = false;
    TEST_ASSERT_TRUE(bjq_ota_svc_is_safe_to_reboot());
}

TEST_CASE("OTA service manifest notify confirm defer and urgent transitions", "[ota_safety_gate]")
{
    test_start_lock_core(2000U, 2000U, 150U, 300U);
    bjq_ota_config_t ota_cfg = {
        .auto_update_enabled = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(&ota_cfg));

    /* Invalid manifests rejected. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_ota_svc_notify_available(NULL));
    bjq_ota_manifest_t empty_manifest = {0};
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_ota_svc_notify_available(&empty_manifest));

    /* Non-urgent update waits for user confirmation. */
    bjq_ota_manifest_t normal_manifest = {
        .version = "1.2.0",
        .sec_ver = 1U,
        .firmware_url = "https://ota.bojaqu.example/fw-1.2.0.bin",
        .urgent = false,
        .auto_update = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_notify_available(&normal_manifest));

    bjq_ota_status_t st = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_get_status(&st));
    TEST_ASSERT_EQUAL(BJQ_OTA_STATE_AWAITING_CONFIRM, st.state);
    TEST_ASSERT_EQUAL_STRING("1.2.0", st.target_version);

    /* Deferring returns to IDLE cleanly. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_confirm_update(false));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_get_status(&st));
    TEST_ASSERT_EQUAL(BJQ_OTA_STATE_IDLE, st.state);

    /* Re-notifying and confirming transitions to DOWNLOADING. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_notify_available(&normal_manifest));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_confirm_update(true));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_get_status(&st));
    TEST_ASSERT_EQUAL(BJQ_OTA_STATE_DOWNLOADING, st.state);

    /* Urgent security patch bypasses AWAITING_CONFIRM directly into DOWNLOADING. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_deinit());
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_init(&ota_cfg));

    bjq_ota_manifest_t urgent_manifest = normal_manifest;
    urgent_manifest.urgent = true;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_notify_available(&urgent_manifest));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_ota_svc_get_status(&st));
    TEST_ASSERT_EQUAL(BJQ_OTA_STATE_DOWNLOADING, st.state);
}
