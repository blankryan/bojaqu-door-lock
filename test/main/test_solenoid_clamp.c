/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "unity.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_lock_types.h"
#include "test_helpers.h"

static void test_wdt_counter_cb(void *user_ctx)
{
    volatile uint32_t *count = (volatile uint32_t *)user_ctx;
    if (count != NULL) {
        (*count)++;
    }
}

TEST_CASE("HAL solenoid hard cap clamps above 15000 ms and preserves PCF8575 input mask", "[solenoid_clamp]")
{
    /* Verify 15 s absolute hardware safety cap cannot be bypassed even via test hook. */
    TEST_ASSERT_EQUAL_UINT32(15000U, bjq_lock_hal_test_set_solenoid_max_ms(60000U));
    TEST_ASSERT_EQUAL_UINT32(15000U, bjq_lock_hal_test_get_solenoid_max_ms());
    TEST_ASSERT_EQUAL_UINT32(15000U, bjq_lock_hal_test_set_solenoid_max_ms(15001U));

    /* Passing 0 restores Kconfig default (<= 15000 ms). */
    uint32_t default_max = bjq_lock_hal_test_set_solenoid_max_ms(0U);
    TEST_ASSERT_EQUAL_UINT32(CONFIG_BJQ_HAL_SOLENOID_MAX_ON_MS, default_max);
    TEST_ASSERT_LESS_OR_EQUAL_UINT32(15000U, default_max);

    /* Verify Port 1 input mask invariant (0xFF00) stays HIGH across every Port 0 output update. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_status_led(BJQ_LED_DENIED_RED));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_audio_pa_enable(true));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_camera_power(true));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_camera_flash(true));

    uint16_t shadow = 0U;
    uint16_t input_mask = 0U;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_get_ioexp_shadow(&shadow, &input_mask));
    TEST_ASSERT_EQUAL_HEX16(BJQ_PCF8575_INPUT_MASK, input_mask);
    TEST_ASSERT_EQUAL_HEX16(BJQ_PCF8575_INPUT_MASK, (uint16_t)(shadow & BJQ_PCF8575_INPUT_MASK));

    /* Restore muted/powered-down Port 0 defaults. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_audio_pa_enable(false));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_camera_power(false));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_camera_flash(false));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_status_led(BJQ_LED_OFF));
}

TEST_CASE("HAL solenoid watchdog clamps GPIO21 LOW and invokes callback", "[solenoid_clamp]")
{
    volatile uint32_t wdt_fired = 0U;
    TEST_ASSERT_EQUAL_UINT32(250U, bjq_lock_hal_test_set_solenoid_max_ms(250U));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_register_actuator_watchdog_cb(test_wdt_counter_cb, (void *)&wdt_fired));

    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_set_actuator(true));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    vTaskDelay(pdMS_TO_TICKS(100));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());
    TEST_ASSERT_EQUAL_UINT32(0U, wdt_fired);

    /* Watchdog must clamp GPIO21 LOW and invoke callback once timeout expires. */
    TEST_ASSERT_TRUE(test_wait_for_actuator(false, 400U));
    TEST_ASSERT_EQUAL_UINT32(1U, wdt_fired);
}

TEST_CASE("lock core clamps excessive unlock duration and transitions LOCKED on watchdog", "[solenoid_clamp]")
{
    TEST_ASSERT_EQUAL_UINT32(250U, bjq_lock_hal_test_set_solenoid_max_ms(250U));
    test_start_lock_core(5000U, 5000U, 150U, 1000U);

    bjq_lock_cmd_t excessive_unlock = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .duration_ms = 60000U,
        .actor_id = "excessive-req",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&excessive_unlock, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    /* Watchdog must clamp GPIO21 LOW and force lock core back to LOCKED. */
    TEST_ASSERT_TRUE(test_wait_for_actuator(false, 500U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 300U));
}

TEST_CASE("HAL solenoid watchdog clamps GPIO21 LOW while door remains open", "[solenoid_clamp]")
{
    TEST_ASSERT_EQUAL_UINT32(250U, bjq_lock_hal_test_set_solenoid_max_ms(250U));
    test_start_lock_core(5000U, 5000U, 150U, 1000U);

    bjq_lock_cmd_t unlock_cmd = {
        .type = BJQ_LOCK_CMD_UNLOCK,
        .source = BJQ_UNLOCK_SRC_RFID,
        .duration_ms = 5000U,
        .actor_id = "ajar-card",
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_submit_cmd(&unlock_cmd, 100U));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));

    /* Opening door cancels auto-relock timer and enters DOOR_OPEN. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_hal_test_set_inputs(true, false, false, false));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_DOOR_OPEN, 300U));

    /* Solenoid watchdog still clamps GPIO21 LOW while FSM accurately stays in DOOR_OPEN. */
    TEST_ASSERT_TRUE(test_wait_for_actuator(false, 500U));
    vTaskDelay(pdMS_TO_TICKS(50));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_DOOR_OPEN, bjq_lock_core_get_state());
}
