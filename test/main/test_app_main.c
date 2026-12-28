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
#include "esp_netif.h"
#include "esp_netif_defaults.h"
#include "lwip/ip4_addr.h"
#include "nvs_flash.h"
#include "unity.h"
#include "bjq_access_mgr.h"
#include "bjq_comms_mgr.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_media_svc.h"
#include "bjq_ota_svc.h"

static const char *TAG = "bjq_test_runner";

typedef struct {
    esp_netif_driver_base_t base;
} test_dummy_netif_driver_t;

static test_dummy_netif_driver_t s_dummy_driver;
static esp_netif_t *s_dummy_netif = NULL;

static esp_err_t test_dummy_netif_tx(void *h, void *buffer, size_t len)
{
    (void)h;
    (void)buffer;
    (void)len;
    return ESP_OK;
}

static esp_err_t test_dummy_netif_post_attach(esp_netif_t *netif, esp_netif_iodriver_handle h)
{
    const esp_netif_driver_ifconfig_t driver_cfg = {
        .handle = h,
        .transmit = test_dummy_netif_tx,
    };
    return esp_netif_set_driver_config(netif, &driver_cfg);
}

static void init_dummy_test_netif(void)
{
    if (s_dummy_netif != NULL) {
        return;
    }

    esp_netif_ip_info_t ip_info = {0};
    IP4_ADDR(&ip_info.ip, 10, 0, 0, 2);
    IP4_ADDR(&ip_info.gw, 10, 0, 0, 1);
    IP4_ADDR(&ip_info.netmask, 255, 255, 255, 0);

    const esp_netif_inherent_config_t base_cfg = {
        .flags = ESP_NETIF_FLAG_AUTOUP,
        .mac = {0x02U, 0x42U, 0x4AU, 0x51U, 0x00U, 0x01U},
        .ip_info = &ip_info,
        .if_key = "BJQ_TEST_NET",
        .if_desc = "bjq_test",
        .route_prio = 100,
    };
    const esp_netif_config_t cfg = {
        .base = &base_cfg,
        .driver = NULL,
        .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH,
    };

    s_dummy_netif = esp_netif_new(&cfg);
    if (s_dummy_netif == NULL) {
        ESP_LOGW(TAG, "Failed to create dummy test netif");
        return;
    }

    s_dummy_driver.base.post_attach = test_dummy_netif_post_attach;
    ESP_ERROR_CHECK(esp_netif_attach(s_dummy_netif, &s_dummy_driver));
    esp_netif_action_start(s_dummy_netif, NULL, 0, NULL);
    esp_netif_action_connected(s_dummy_netif, NULL, 0, NULL);
    (void)esp_netif_set_default_netif(s_dummy_netif);
}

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
    (void)bjq_media_svc_deinit();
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

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }
    init_dummy_test_netif();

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
