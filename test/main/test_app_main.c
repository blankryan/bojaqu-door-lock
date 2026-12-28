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
#include "esp_event.h"
#include "esp_log.h"
#include "nvs_flash.h"
#include "unity.h"
#include "bjq_access_mgr.h"
#include "bjq_comms_mgr.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_ota_svc.h"

static const char *TAG = "bjq_test_runner";

void setUp(void)
{
    (void)bjq_lock_hal_set_actuator(false);
    (void)bjq_lock_hal_register_actuator_watchdog_cb(NULL, NULL);
    (void)bjq_lock_hal_register_ioexp_isr_cb(NULL, NULL);
#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
    (void)bjq_lock_hal_test_set_solenoid_max_ms(0U);
    if (!bjq_lock_hal_is_ioexp_present()) {
        (void)bjq_lock_hal_test_set_inputs(false, false, false, false);
    }
#endif
}

void tearDown(void)
{
    (void)bjq_ota_svc_deinit();
    (void)bjq_comms_mgr_deinit();
    (void)bjq_access_mgr_deinit();
    (void)bjq_lock_core_deinit();
    (void)bjq_lock_hal_set_actuator(false);
    (void)bjq_lock_hal_register_actuator_watchdog_cb(NULL, NULL);
    (void)bjq_lock_hal_register_ioexp_isr_cb(NULL, NULL);
#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
    (void)bjq_lock_hal_test_set_solenoid_max_ms(0U);
    if (!bjq_lock_hal_is_ioexp_present()) {
        (void)bjq_lock_hal_test_set_inputs(false, false, false, false);
    }
#endif
}

static void init_test_platform(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        ESP_ERROR_CHECK(nvs_flash_erase());
        err = nvs_flash_init();
    }
    ESP_ERROR_CHECK(err);

    err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    ESP_ERROR_CHECK(bjq_lock_hal_init());
    if (bjq_lock_hal_is_ioexp_present()) {
        ESP_LOGW(TAG, "Physical PCF8575 detected; sensor-injection tests require stubbed I/O");
    }
}

void app_main(void)
{
    init_test_platform();

    ESP_LOGI(TAG, "Bojaqu Smart Door-Lock Unity Test Runner (%d test cases registered)", unity_get_test_count());

#if CONFIG_BJQ_TEST_AUTORUN
    UNITY_BEGIN();
    unity_run_all_tests();
    int failures = UNITY_END();
    ESP_LOGI(TAG, "Automatic Unity run complete (failures=%d)", failures);
#endif

#if CONFIG_BJQ_TEST_ENTER_MENU_AFTER_AUTORUN
    unity_run_menu();
#else
    while (true) {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
#endif
}
