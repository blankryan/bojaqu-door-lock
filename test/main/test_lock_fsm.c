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
#include "esp_event.h"
#include "unity.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_lock_types.h"
#include "test_helpers.h"

typedef struct {
    uint32_t state_changes;
    uint32_t doorbell_count;
    uint32_t tamper_events;
    bool last_tamper_active;
    bjq_lock_state_t last_state;
    bjq_unlock_source_t last_source;
} fsm_evt_capture_t;

static void fsm_event_cb(void *arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)base;
    fsm_evt_capture_t *cap = (fsm_evt_capture_t *)arg;
    if (cap == NULL || event_data == NULL) {
        return;
    }

    switch ((bjq_lock_event_id_t)event_id) {
    case BJQ_LOCK_EVENT_STATE_CHANGED: {
        const bjq_lock_state_evt_t *evt = (const bjq_lock_state_evt_t *)event_data;
        cap->state_changes++;
        cap->last_state = evt->new_state;
        cap->last_source = evt->source;
        break;
    }
    case BJQ_LOCK_EVENT_DOORBELL_PRESSED:
        cap->doorbell_count++;
        break;
    case BJQ_LOCK_EVENT_TAMPER_ALERT: {
        const bjq_lock_tamper_evt_t *evt = (const bjq_lock_tamper_evt_t *)event_data;
        cap->tamper_events++;
        cap->last_tamper_active = evt->active;
        break;
    }
    default:
        break;
    }
}

TEST_CASE("lock FSM unlock auto-relock and early manual lock", "[lock_fsm]")
{
    test_start_lock_core(250U, 2000U, 150U, 1000U);

    fsm_evt_capture_t cap = {0};
    esp_event_handler_instance_t handle = NULL;
    TEST_ASSERT_EQUAL(
        ESP_OK, esp_event_handler_instance_register(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, fsm_event_cb, &cap, &handle));

    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    bjq_lock_cmd_t unlock_cmd = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 250U,
        .actor_id = "card-01",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&unlock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    /* Wait for auto-relock timer to return to LOCKED and de-energize GPIO21. */
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 600U));
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    /* Verify early manual re-lock cancels a long unlock hold immediately. */
    unlock_cmd.duration_ms = 5000U;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&unlock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    bjq_lock_cmd_t lock_cmd = {
        .type = BJQ_LOCK_CMD_LOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .actor_id = "card-01",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_GREATER_OR_EQUAL_UINT32(4U, cap.state_changes);
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, cap.last_state);

    TEST_ASSERT_EQUAL(ESP_OK, esp_event_handler_instance_unregister(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, handle));
}

TEST_CASE("lock FSM door open ajar alarm and closed settle relock", "[lock_fsm]")
{
    test_start_lock_core(2000U, 250U, 150U, 1000U);

    bjq_lock_cmd_t unlock_cmd = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 2000U,
        .actor_id = "card-02",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&unlock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));

    /* Opening door transitions UNLOCKED -> DOOR_OPEN. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_DOOR_OPEN, 300U));
    TEST_ASSERT_TRUE(bjq_lock_core_is_door_open());

    /* Holding door open past ajar_alarm_ms transitions DOOR_OPEN -> DOOR_AJAR_ALARM and drops GPIO21. */
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_DOOR_AJAR_ALARM, 600U));
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    /* Closing door starts door_close_settle_ms debounce, then latches LOCKED. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 500U));
    TEST_ASSERT_FALSE(bjq_lock_core_is_door_open());
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());
}

TEST_CASE("lock FSM forced open alarm blocks unlock and requires door closed to clear", "[lock_fsm]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);

    /* Opening door while LOCKED triggers FORCED_OPEN_ALARM immediately. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, 300U));
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    /* RFID and remote MQTT unlock must be blocked during FORCED_OPEN_ALARM. */
    bjq_lock_cmd_t rfid_unlock = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 1000U,
    };
    bjq_lock_cmd_t mqtt_unlock = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .duration_ms = 1000U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&rfid_unlock, 100U));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&mqtt_unlock, 100U));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, bjq_lock_core_get_state());
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    /* Admin clear must fail while door reed is still open. */
    bjq_lock_cmd_t clear_cmd = {
        .type = BJQ_LOCK_CMD_CLEAR_ALARM,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .actor_id = "admin-01",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&clear_cmd, 100U));
    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, bjq_lock_core_get_state());

    /* Once door is closed, admin clear returns FSM to LOCKED. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&clear_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));
}

TEST_CASE("lock FSM indoor exit button overrides lockout and forced open alarm", "[lock_fsm]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);

    bjq_lock_cmd_t lockout_cmd = {
        .type = BJQ_LOCK_CMD_ENTER_LOCKOUT,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 5000U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lockout_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKOUT, 300U));

    /* RFID unlock is blocked while in LOCKOUT. */
    bjq_lock_cmd_t rfid_unlock = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 1000U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&rfid_unlock, 100U));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKOUT, bjq_lock_core_get_state());
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    /* Life-safety invariant: indoor exit button (P12) ALWAYS overrides LOCKOUT. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, true, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    /* Release exit button, return to LOCKED, enter FORCED_OPEN_ALARM, and confirm exit override. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    bjq_lock_cmd_t lock_cmd = {
        .type = BJQ_LOCK_CMD_LOCK,
        .source = BJQ_UNLOCK_SRC_INTERNAL,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));

    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, 300U));

    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, true, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());
}

TEST_CASE("lock FSM remote admin unlock overrides lockout and lockout timer recovers", "[lock_fsm]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);

    bjq_lock_cmd_t lockout_cmd = {
        .type = BJQ_LOCK_CMD_ENTER_LOCKOUT,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 250U,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lockout_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKOUT, 300U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 600U));

    /* Remote MQTT admin unlock overrides an active LOCKOUT. */
    lockout_cmd.duration_ms = 5000U;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&lockout_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKOUT, 300U));

    bjq_lock_cmd_t admin_unlock = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .duration_ms = 1000U,
        .actor_id = "admin-remote",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&admin_unlock, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());
}

TEST_CASE("lock FSM emits doorbell and tamper sensor events", "[lock_fsm]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);

    fsm_evt_capture_t cap = {0};
    esp_event_handler_instance_t handle = NULL;
    TEST_ASSERT_EQUAL(
        ESP_OK, esp_event_handler_instance_register(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, fsm_event_cb, &cap, &handle));

    /* Doorbell edge-triggered press. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, true, false, false));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, true, false, false));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_EQUAL_UINT32(1U, cap.doorbell_count);

    /* Tamper switch opened then closed. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, true));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_TRUE(bjq_lock_core_is_tamper_active());
    TEST_ASSERT_EQUAL_UINT32(1U, cap.tamper_events);
    TEST_ASSERT_TRUE(cap.last_tamper_active);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(false, false, false, false));
    vTaskDelay(pdMS_TO_TICKS(80));
    TEST_ASSERT_FALSE(bjq_lock_core_is_tamper_active());
    TEST_ASSERT_EQUAL_UINT32(2U, cap.tamper_events);
    TEST_ASSERT_FALSE(cap.last_tamper_active);

    TEST_ASSERT_EQUAL(ESP_OK, esp_event_handler_instance_unregister(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, handle));
}
