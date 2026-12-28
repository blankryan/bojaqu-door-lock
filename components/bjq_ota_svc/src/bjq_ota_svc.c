/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_app_desc.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_http_client.h"
#include "esp_https_ota.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "esp_timer.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "bjq_ota_svc.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_mfrc522.h"

static const char *TAG = "bjq_ota_svc";

#define BJQ_OTA_TASK_STACK_BYTES 8192U
#define BJQ_OTA_TASK_PRIO 4U
#define BJQ_OTA_TASK_TICK_MS 1000U
#define BJQ_OTA_HTTP_TIMEOUT_MS 10000

static SemaphoreHandle_t s_mutex = NULL;
static TaskHandle_t s_ota_task = NULL;
static bool s_initialized = false;
static volatile bool s_running = false;
static volatile bool s_stop_requested = false;

static char s_manifest_url[BJQ_OTA_URL_MAX_LEN];
static const char *s_server_cert_pem = NULL;
static uint32_t s_check_interval_s = CONFIG_BJQ_OTA_CHECK_INTERVAL_S;
static uint32_t s_selftest_timeout_s = CONFIG_BJQ_OTA_SELFTEST_TIMEOUT_S;
static bool s_auto_update_enabled = false;

static bjq_ota_state_t s_state = BJQ_OTA_STATE_IDLE;
static bool s_pending_verify = false;
static bool s_reboot_pending = false;
static uint8_t s_progress_pct = 0U;
static esp_err_t s_last_error = ESP_OK;
static char s_running_version[BJQ_OTA_VERSION_MAX_LEN];
static bjq_ota_manifest_t s_pending_manifest = {0};

static bool s_check_requested = false;
static bool s_download_requested = false;
static int64_t s_boot_time_us = 0;
static int64_t s_last_check_us = 0;

static bjq_ota_selftest_cb_t s_selftest_cb = NULL;
static void *s_selftest_ctx = NULL;
static bjq_ota_reboot_blocker_cb_t s_reboot_blocker_cb = NULL;
static void *s_reboot_blocker_ctx = NULL;

static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_size - 1U);
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static void emit_ota_status_locked(void)
{
    bjq_lock_ota_status_evt_t evt = {
        .state = s_state,
        .progress_pct = s_progress_pct,
        .err = s_last_error,
    };
    copy_cstr(evt.target_version, sizeof(evt.target_version), s_pending_manifest.version);

    esp_err_t err = esp_event_post(BJQ_LOCK_EVENT, BJQ_LOCK_EVENT_OTA_STATUS, &evt, sizeof(evt), pdMS_TO_TICKS(50));
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "Failed to post BJQ_LOCK_EVENT_OTA_STATUS: %s", esp_err_to_name(err));
    }
}

static void set_state_locked(bjq_ota_state_t new_state, uint8_t progress_pct, esp_err_t err_code)
{
    s_state = new_state;
    s_progress_pct = progress_pct;
    s_last_error = err_code;
    emit_ota_status_locked();
}

static esp_err_t run_https_ota_download(const bjq_ota_manifest_t *manifest, const char *cert_pem)
{
    esp_http_client_config_t http_cfg = {
        .url = manifest->firmware_url,
        .timeout_ms = BJQ_OTA_HTTP_TIMEOUT_MS,
        .keep_alive_enable = true,
    };

    if (cert_pem != NULL) {
        http_cfg.cert_pem = cert_pem;
    } else {
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
        http_cfg.crt_bundle_attach = esp_crt_bundle_attach;
#endif
    }

    esp_https_ota_config_t ota_cfg = {
        .http_config = &http_cfg,
    };

    esp_https_ota_handle_t ota_handle = NULL;
    esp_err_t err = esp_https_ota_begin(&ota_cfg, &ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_begin failed: %s", esp_err_to_name(err));
        return err;
    }

    esp_app_desc_t new_app_desc = {0};
    if (esp_https_ota_get_img_desc(ota_handle, &new_app_desc) == ESP_OK) {
        ESP_LOGI(TAG, "Downloading firmware version %s (running %s)", new_app_desc.version, s_running_version);
    }

    while (!s_stop_requested) {
        err = esp_https_ota_perform(ota_handle);
        if (err != ESP_ERR_HTTPS_OTA_IN_PROGRESS) {
            break;
        }

        int total_bytes = esp_https_ota_get_image_size(ota_handle);
        int read_bytes = esp_https_ota_get_image_len_read(ota_handle);
        if (total_bytes > 0 && read_bytes >= 0) {
            uint32_t pct = ((uint32_t)read_bytes * 100U) / (uint32_t)total_bytes;
            if (pct > 100U) {
                pct = 100U;
            }
            xSemaphoreTake(s_mutex, portMAX_DELAY);
            if (pct != s_progress_pct && (pct % 10U == 0U || pct == 100U)) {
                set_state_locked(BJQ_OTA_STATE_DOWNLOADING, (uint8_t)pct, ESP_OK);
            }
            xSemaphoreGive(s_mutex);
        }
    }

    if (s_stop_requested) {
        (void)esp_https_ota_abort(ota_handle);
        return ESP_ERR_INVALID_STATE;
    }

    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_perform failed: %s", esp_err_to_name(err));
        (void)esp_https_ota_abort(ota_handle);
        return err;
    }

    if (!esp_https_ota_is_complete_data_received(ota_handle)) {
        ESP_LOGE(TAG, "Incomplete OTA firmware payload received");
        (void)esp_https_ota_abort(ota_handle);
        return ESP_ERR_INVALID_SIZE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    set_state_locked(BJQ_OTA_STATE_VERIFYING, 100U, ESP_OK);
    xSemaphoreGive(s_mutex);

    err = esp_https_ota_finish(ota_handle);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "esp_https_ota_finish validation failed: %s", esp_err_to_name(err));
        return err;
    }

    return ESP_OK;
}

static void perform_manifest_check(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state != BJQ_OTA_STATE_IDLE) {
        s_check_requested = false;
        xSemaphoreGive(s_mutex);
        return;
    }
    set_state_locked(BJQ_OTA_STATE_CHECKING, 0U, ESP_OK);
    char url_copy[BJQ_OTA_URL_MAX_LEN];
    copy_cstr(url_copy, sizeof(url_copy), s_manifest_url);
    s_check_requested = false;
    s_last_check_us = esp_timer_get_time();
    xSemaphoreGive(s_mutex);

    /* Manifest HTTPS fetch & JSON verification hook (stubbed until cloud CDN endpoint is active). */
    ESP_LOGI(TAG, "Manifest check hook executed (url=%s, running=%s)", url_copy, s_running_version);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state == BJQ_OTA_STATE_CHECKING) {
        set_state_locked(BJQ_OTA_STATE_IDLE, 0U, ESP_OK);
    }
    xSemaphoreGive(s_mutex);
}

static void handle_download_request(void)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_download_requested) {
        xSemaphoreGive(s_mutex);
        return;
    }
    s_download_requested = false;
    bjq_ota_manifest_t manifest = s_pending_manifest;
    const char *cert_pem = s_server_cert_pem;
    set_state_locked(BJQ_OTA_STATE_DOWNLOADING, 0U, ESP_OK);
    xSemaphoreGive(s_mutex);

    esp_err_t err = run_https_ota_download(&manifest, cert_pem);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (err == ESP_OK) {
        s_reboot_pending = true;
        set_state_locked(BJQ_OTA_STATE_WAITING_SAFE_REBOOT, 100U, ESP_OK);
        ESP_LOGI(TAG, "OTA image staged for %s; waiting for safe reboot gate", manifest.version);
    } else {
        s_reboot_pending = false;
        set_state_locked(BJQ_OTA_STATE_FAILED, 0U, err);
        set_state_locked(BJQ_OTA_STATE_IDLE, 0U, err);
    }
    xSemaphoreGive(s_mutex);
}

static void ota_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "OTA service task started (check_interval=%" PRIu32 " s)", s_check_interval_s);

    while (!s_stop_requested) {
        int64_t now_us = esp_timer_get_time();
        bool do_check = false;
        bool do_download = false;
        bool wait_reboot = false;

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        if (s_state == BJQ_OTA_STATE_WAITING_SAFE_REBOOT && s_reboot_pending) {
            wait_reboot = true;
        } else if (s_download_requested) {
            do_download = true;
        } else if (s_state == BJQ_OTA_STATE_IDLE) {
            int64_t interval_us = (int64_t)s_check_interval_s * 1000000LL;
            if (s_check_requested || (s_last_check_us != 0 && (now_us - s_last_check_us) >= interval_us)) {
                do_check = true;
            }
        }
        xSemaphoreGive(s_mutex);

        if (wait_reboot) {
            if (bjq_ota_svc_is_safe_to_reboot()) {
                xSemaphoreTake(s_mutex, portMAX_DELAY);
                set_state_locked(BJQ_OTA_STATE_REBOOTING, 100U, ESP_OK);
                xSemaphoreGive(s_mutex);
                ESP_LOGI(TAG, "Safety gate passed; rebooting into newly flashed OTA slot");
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
        } else if (do_download) {
            handle_download_request();
        } else if (do_check) {
            perform_manifest_check();
        }

        vTaskDelay(pdMS_TO_TICKS(BJQ_OTA_TASK_TICK_MS));
    }

    s_running = false;
    s_ota_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t bjq_ota_svc_init(const bjq_ota_config_t *config)
{
    if (s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const char *url = (config != NULL && config->manifest_url != NULL && config->manifest_url[0] != '\0')
                          ? config->manifest_url
                          : CONFIG_BJQ_OTA_MANIFEST_URL;
    copy_cstr(s_manifest_url, sizeof(s_manifest_url), url);
    s_server_cert_pem = (config != NULL) ? config->server_cert_pem : NULL;
    s_check_interval_s = (config != NULL && config->check_interval_s > 0U) ? config->check_interval_s
                                                                           : (uint32_t)CONFIG_BJQ_OTA_CHECK_INTERVAL_S;
    s_selftest_timeout_s = (config != NULL && config->selftest_timeout_s > 0U)
                               ? config->selftest_timeout_s
                               : (uint32_t)CONFIG_BJQ_OTA_SELFTEST_TIMEOUT_S;
    s_auto_update_enabled = (config != NULL) ? config->auto_update_enabled : false;

    const esp_app_desc_t *app_desc = esp_app_get_description();
    copy_cstr(s_running_version, sizeof(s_running_version), (app_desc != NULL) ? app_desc->version : "0.0.0");

    memset(&s_pending_manifest, 0, sizeof(s_pending_manifest));
    s_progress_pct = 0U;
    s_last_error = ESP_OK;
    s_reboot_pending = false;
    s_check_requested = false;
    s_download_requested = false;
    s_selftest_cb = NULL;
    s_selftest_ctx = NULL;
    s_reboot_blocker_cb = NULL;
    s_reboot_blocker_ctx = NULL;
    s_boot_time_us = esp_timer_get_time();
    s_last_check_us = s_boot_time_us;

    s_pending_verify = false;
    s_state = BJQ_OTA_STATE_IDLE;

    const esp_partition_t *running = esp_ota_get_running_partition();
    if (running != NULL) {
        esp_ota_img_states_t ota_state = ESP_OTA_IMG_UNDEFINED;
        esp_err_t state_err = esp_ota_get_state_partition(running, &ota_state);
        if (state_err == ESP_OK && ota_state == ESP_OTA_IMG_PENDING_VERIFY) {
            s_pending_verify = true;
            s_state = BJQ_OTA_STATE_PENDING_VERIFY;
            ESP_LOGW(TAG,
                     "Partition '%s' (ver=%s) is ESP_OTA_IMG_PENDING_VERIFY; self-test required within %" PRIu32 " s",
                     running->label, s_running_version, s_selftest_timeout_s);
        } else {
            ESP_LOGI(TAG, "Running partition '%s' (ver=%s) validated", running->label, s_running_version);
        }
    }

    s_initialized = true;
    return ESP_OK;
}

esp_err_t bjq_ota_svc_deinit(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_running) {
        (void)bjq_ota_svc_stop();
    }

    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        s_initialized = false;
        s_selftest_cb = NULL;
        s_selftest_ctx = NULL;
        s_reboot_blocker_cb = NULL;
        s_reboot_blocker_ctx = NULL;
        xSemaphoreGive(s_mutex);
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    } else {
        s_initialized = false;
    }

    return ESP_OK;
}

esp_err_t bjq_ota_svc_start(void)
{
    if (!s_initialized || s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_stop_requested = false;
    s_running = true;

    BaseType_t ok = xTaskCreatePinnedToCore(ota_task, "ota_task", BJQ_OTA_TASK_STACK_BYTES, NULL, BJQ_OTA_TASK_PRIO,
                                            &s_ota_task, 0);
    if (ok != pdPASS) {
        s_running = false;
        s_ota_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t bjq_ota_svc_stop(void)
{
    if (!s_initialized || !s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_stop_requested = true;
    for (int i = 0; i < 50 && s_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(30));
    }

    if (s_running && s_ota_task != NULL) {
        vTaskDelete(s_ota_task);
        s_ota_task = NULL;
        s_running = false;
    }

    return ESP_OK;
}

esp_err_t bjq_ota_svc_check_now(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state != BJQ_OTA_STATE_IDLE) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_STATE;
    }
    s_check_requested = true;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_ota_svc_notify_available(const bjq_ota_manifest_t *manifest)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (manifest == NULL || manifest->version[0] == '\0' || manifest->firmware_url[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state != BJQ_OTA_STATE_IDLE && s_state != BJQ_OTA_STATE_CHECKING) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    s_pending_manifest = *manifest;
    s_pending_manifest.version[BJQ_OTA_VERSION_MAX_LEN - 1U] = '\0';
    s_pending_manifest.firmware_url[BJQ_OTA_URL_MAX_LEN - 1U] = '\0';
    s_pending_manifest.sha256_hex[BJQ_OTA_SHA256_HEX_LEN - 1U] = '\0';

    if (s_auto_update_enabled || manifest->auto_update || manifest->urgent) {
        s_download_requested = true;
        set_state_locked(BJQ_OTA_STATE_DOWNLOADING, 0U, ESP_OK);
    } else {
        s_download_requested = false;
        set_state_locked(BJQ_OTA_STATE_AWAITING_CONFIRM, 0U, ESP_OK);
    }
    xSemaphoreGive(s_mutex);

    return ESP_OK;
}

esp_err_t bjq_ota_svc_confirm_update(bool accept)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_state != BJQ_OTA_STATE_AWAITING_CONFIRM) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_INVALID_STATE;
    }

    if (accept) {
        s_download_requested = true;
        set_state_locked(BJQ_OTA_STATE_DOWNLOADING, 0U, ESP_OK);
    } else {
        s_download_requested = false;
        memset(&s_pending_manifest, 0, sizeof(s_pending_manifest));
        set_state_locked(BJQ_OTA_STATE_IDLE, 0U, ESP_OK);
    }
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_ota_svc_register_selftest_cb(bjq_ota_selftest_cb_t cb, void *user_ctx)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_selftest_cb = cb;
    s_selftest_ctx = user_ctx;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_ota_svc_register_reboot_blocker_cb(bjq_ota_reboot_blocker_cb_t cb, void *user_ctx)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_reboot_blocker_cb = cb;
    s_reboot_blocker_ctx = user_ctx;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_ota_svc_run_post_boot_selftest(bool network_ready)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (!s_pending_verify) {
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }
    bjq_ota_selftest_cb_t cb = s_selftest_cb;
    void *ctx = s_selftest_ctx;
    int64_t elapsed_s = (esp_timer_get_time() - s_boot_time_us) / 1000000LL;
    xSemaphoreGive(s_mutex);

    /* Verify core HAL bus and RFID silicon probe before confirming OTA slot. */
    i2c_master_bus_handle_t i2c_bus = NULL;
    esp_err_t hw_err = bjq_lock_hal_get_i2c_bus(&i2c_bus);
    if (hw_err == ESP_OK && i2c_bus == NULL) {
        hw_err = ESP_ERR_INVALID_STATE;
    }

    bjq_mfrc522_handle_t rfid = bjq_lock_hal_get_rfid_handle();
    if (hw_err == ESP_OK && rfid != NULL) {
        uint8_t ver = 0U;
        hw_err = bjq_mfrc522_read_version(rfid, &ver);
        if (hw_err == ESP_OK && (ver == 0x00U || ver == 0xFFU)) {
            hw_err = ESP_ERR_INVALID_RESPONSE;
        }
    }

    if (hw_err != ESP_OK) {
        ESP_LOGE(TAG, "OTA self-test hardware probe failed (%s); rolling back", esp_err_to_name(hw_err));
        (void)esp_ota_mark_app_invalid_rollback_and_reboot();
        return hw_err;
    }

    if (!network_ready) {
        if (elapsed_s < (int64_t)s_selftest_timeout_s) {
            return ESP_ERR_NOT_FINISHED;
        }
        ESP_LOGE(TAG, "OTA self-test timed out after %" PRId64 " s; rolling back", elapsed_s);
        esp_err_t rb_err = esp_ota_mark_app_invalid_rollback_and_reboot();
        return (rb_err != ESP_OK) ? rb_err : ESP_ERR_TIMEOUT;
    }

    if (cb != NULL) {
        esp_err_t cb_err = cb(ctx);
        if (cb_err != ESP_OK) {
            ESP_LOGE(TAG, "OTA self-test callback failed (%s); rolling back", esp_err_to_name(cb_err));
            (void)esp_ota_mark_app_invalid_rollback_and_reboot();
            return cb_err;
        }
    }

    esp_err_t mark_err = esp_ota_mark_app_valid_cancel_rollback();
    if (mark_err != ESP_OK) {
        ESP_LOGE(TAG, "esp_ota_mark_app_valid_cancel_rollback failed: %s", esp_err_to_name(mark_err));
        return mark_err;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_pending_verify = false;
    set_state_locked(BJQ_OTA_STATE_IDLE, 0U, ESP_OK);
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "Post-boot OTA self-test passed; image confirmed valid");
    return ESP_OK;
}

esp_err_t bjq_ota_svc_get_status(bjq_ota_status_t *out_status)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (out_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memset(out_status, 0, sizeof(*out_status));
    out_status->pending_verify = s_pending_verify;
    out_status->reboot_pending = s_reboot_pending;
    out_status->state = s_state;
    out_status->download_progress_pct = s_progress_pct;
    out_status->last_error = s_last_error;
    copy_cstr(out_status->running_version, sizeof(out_status->running_version), s_running_version);
    copy_cstr(out_status->target_version, sizeof(out_status->target_version), s_pending_manifest.version);
    xSemaphoreGive(s_mutex);

    return ESP_OK;
}

bool bjq_ota_svc_is_pending_verify(void)
{
    return s_pending_verify;
}

bool bjq_ota_svc_is_safe_to_reboot(void)
{
    if (!bjq_lock_core_is_safe_for_ota()) {
        return false;
    }

    bjq_ota_reboot_blocker_cb_t blocker_cb = NULL;
    void *blocker_ctx = NULL;
    if (s_initialized && s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        blocker_cb = s_reboot_blocker_cb;
        blocker_ctx = s_reboot_blocker_ctx;
        xSemaphoreGive(s_mutex);
    }

    if (blocker_cb != NULL && blocker_cb(blocker_ctx)) {
        return false;
    }
    return true;
}
