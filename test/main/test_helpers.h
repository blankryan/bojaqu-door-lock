/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include <sys/time.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "nvs.h"
#include "unity.h"
#include "bjq_access_mgr.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file test_helpers.h
 * @brief Shared deterministic polling and environment helpers for Bojaqu Unity suites.
 */

static inline bool test_wait_for_state(bjq_lock_state_t expected, uint32_t timeout_ms)
{
    uint32_t waited_ms = 0U;
    while (waited_ms <= timeout_ms) {
        if (bjq_lock_core_get_state() == expected) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        waited_ms += 10U;
    }
    return bjq_lock_core_get_state() == expected;
}

static inline bool test_wait_for_actuator(bool expected_energized, uint32_t timeout_ms)
{
    uint32_t waited_ms = 0U;
    while (waited_ms <= timeout_ms) {
        if (bjq_lock_hal_is_actuator_energized() == expected_energized) {
            return true;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
        waited_ms += 10U;
    }
    return bjq_lock_hal_is_actuator_energized() == expected_energized;
}

static inline void test_set_utc_epoch(int64_t epoch_s)
{
    struct timeval tv = {
        .tv_sec = (time_t)epoch_s,
        .tv_usec = 0,
    };
    TEST_ASSERT_EQUAL_INT(0, settimeofday(&tv, NULL));
}

static inline void test_erase_access_nvs(void)
{
    nvs_handle_t nvs = 0;
    if (nvs_open(BJQ_ACCESS_NVS_NAMESPACE, NVS_READWRITE, &nvs) == ESP_OK) {
        (void)nvs_erase_all(nvs);
        (void)nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static inline void test_start_lock_core(uint32_t auto_relock_ms, uint32_t ajar_alarm_ms, uint32_t settle_ms,
                                        uint32_t rfid_quiet_ms)
{
    bjq_lock_core_config_t cfg = {
        .auto_relock_ms = auto_relock_ms,
        .ajar_alarm_ms = ajar_alarm_ms,
        .door_close_settle_ms = settle_ms,
        .ota_rfid_quiet_ms = rfid_quiet_ms,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_init(&cfg));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_lock_core_start());
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_LOCKED, 200U));
}

#ifdef __cplusplus
}
#endif
