/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"
#include "bjq_lock_hal.h"
#include "bjq_mfrc522.h"
#include "bjq_lock_types.h"
#include "bjq_lock_core.h"
#include "bjq_access_mgr.h"
#include "bjq_media_svc.h"
#include "bjq_comms_mgr.h"
#include "bjq_ota_svc.h"

static const char *TAG = "bjq_main";

static esp_err_t app_init_nvs(void)
{
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
#if CONFIG_NVS_ENCRYPTION
        ESP_LOGE(TAG, "Encrypted NVS init failed (%s); refusing automatic erase in production", esp_err_to_name(err));
        return err;
#else
        ESP_LOGW(TAG, "NVS init returned %s; erasing and re-initializing", esp_err_to_name(err));
        err = nvs_flash_erase();
        if (err != ESP_OK) {
            return err;
        }
        err = nvs_flash_init();
#endif
    }
    return err;
}

static esp_err_t app_webrtc_send_cb(const char *payload, size_t payload_len, void *user_ctx)
{
    (void)user_ctx;
    return bjq_comms_mgr_publish_webrtc_signal(payload, payload_len);
}

static void app_webrtc_recv_cb(const char *payload, size_t payload_len, void *user_ctx)
{
    (void)user_ctx;
    esp_err_t err = bjq_media_svc_handle_webrtc_signal(payload, payload_len);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "WebRTC signal dispatch warning: %s", esp_err_to_name(err));
    }
}

static void app_copy_rfid_card(const bjq_comms_rfid_card_t *src, bjq_access_card_record_t *dst)
{
    memset(dst, 0, sizeof(*dst));
    strlcpy(dst->card_id, src->card_id, sizeof(dst->card_id));
    strlcpy(dst->label, src->label, sizeof(dst->label));
    memcpy(dst->uid_hash, src->uid_hash, sizeof(dst->uid_hash));
    memcpy(dst->uid, src->uid, sizeof(dst->uid));
    dst->uid_len = src->uid_len;
    dst->key_version = src->key_version;
    dst->access_flags = src->access_flags;
    dst->valid_from_epoch = src->valid_from_epoch;
    dst->valid_until_epoch = src->valid_until_epoch;
    dst->enabled = src->enabled;
    dst->revoked = src->revoked;
}

static esp_err_t app_rfid_cmd_cb(const bjq_comms_rfid_cmd_t *cmd, void *user_ctx)
{
    (void)user_ctx;
    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    switch (cmd->op) {
    case BJQ_COMMS_RFID_OP_ENROLL: {
        if (cmd->cards == NULL || cmd->card_count < 1U) {
            return ESP_ERR_INVALID_ARG;
        }
        bjq_access_card_record_t rec = {0};
        app_copy_rfid_card(&cmd->cards[0], &rec);
        esp_err_t err = bjq_access_mgr_enroll_card(&rec);
        mbedtls_platform_zeroize(&rec, sizeof(rec));
        return err;
    }

    case BJQ_COMMS_RFID_OP_REVOKE:
        return bjq_access_mgr_revoke_card(cmd->card_id);

    case BJQ_COMMS_RFID_OP_START_ENROLL_WINDOW:
        return bjq_access_mgr_start_enroll_window(cmd->enroll_duration_s);

    case BJQ_COMMS_RFID_OP_SYNC: {
        if (cmd->card_count == 0U) {
            return bjq_access_mgr_sync_cards(NULL, 0U);
        }
        if (cmd->cards == NULL) {
            return ESP_ERR_INVALID_ARG;
        }
        bjq_access_card_record_t *records =
            (bjq_access_card_record_t *)calloc(cmd->card_count, sizeof(bjq_access_card_record_t));
        if (records == NULL) {
            return ESP_ERR_NO_MEM;
        }
        for (size_t i = 0U; i < cmd->card_count; ++i) {
            app_copy_rfid_card(&cmd->cards[i], &records[i]);
        }
        esp_err_t err = bjq_access_mgr_sync_cards(records, cmd->card_count);
        mbedtls_platform_zeroize(records, cmd->card_count * sizeof(bjq_access_card_record_t));
        free(records);
        return err;
    }

    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

static esp_err_t app_ota_cmd_cb(const bjq_comms_ota_cmd_t *cmd, void *user_ctx)
{
    (void)user_ctx;
    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    switch (cmd->op) {
    case BJQ_COMMS_OTA_OP_AVAILABLE: {
        bjq_ota_manifest_t manifest = {0};
        strlcpy(manifest.version, cmd->version, sizeof(manifest.version));
        manifest.sec_ver = cmd->sec_ver;
        strlcpy(manifest.firmware_url, cmd->firmware_url, sizeof(manifest.firmware_url));
        strlcpy(manifest.sha256_hex, cmd->sha256_hex, sizeof(manifest.sha256_hex));
        manifest.urgent = cmd->urgent;
        manifest.auto_update = cmd->auto_update;
        return bjq_ota_svc_notify_available(&manifest);
    }

    case BJQ_COMMS_OTA_OP_CONFIRM:
        return bjq_ota_svc_confirm_update(cmd->accept);

    case BJQ_COMMS_OTA_OP_CHECK_NOW:
        return bjq_ota_svc_check_now();

    default:
        return ESP_ERR_NOT_SUPPORTED;
    }
}

static bool app_ota_reboot_blocker_cb(void *user_ctx)
{
    (void)user_ctx;
    return bjq_media_svc_is_intercom_active();
}

static esp_err_t app_ota_selftest_cb(void *user_ctx)
{
    (void)user_ctx;

    bjq_access_status_t access_status = {0};
    esp_err_t err = bjq_access_mgr_get_status(&access_status);
    if (err != ESP_OK || !access_status.initialized || !access_status.running) {
        ESP_LOGE(TAG, "OTA self-test: access manager not healthy (err=%s)", esp_err_to_name(err));
        return (err != ESP_OK) ? err : ESP_ERR_INVALID_STATE;
    }

    bjq_comms_status_t comms_status = {0};
    err = bjq_comms_mgr_get_status(&comms_status);
    if (err != ESP_OK || !comms_status.mqtt_connected) {
        ESP_LOGE(TAG, "OTA self-test: communications manager offline (err=%s)", esp_err_to_name(err));
        return (err != ESP_OK) ? err : ESP_ERR_INVALID_STATE;
    }

    return ESP_OK;
}

static void app_log_rfid_probe(void)
{
    bjq_mfrc522_handle_t reader = bjq_lock_hal_get_rfid_handle();
    if (reader == NULL) {
        ESP_LOGW(TAG, "MFRC522 reader handle unavailable; RFID polling running in degraded mode");
        return;
    }

    uint8_t version = 0U;
    esp_err_t err = bjq_mfrc522_read_version(reader, &version);
    if (err == ESP_OK) {
        ESP_LOGI(TAG, "MFRC522 VersionReg=0x%02X", version);
    } else {
        ESP_LOGW(TAG, "Failed to read MFRC522 VersionReg: %s", esp_err_to_name(err));
    }
}

void app_main(void)
{
#if CONFIG_BJQ_ENV_PRODUCTION
    const char *env_name = "prod";
#else
    const char *env_name = "staging";
#endif

    ESP_LOGI(TAG, "Booting Bojaqu Smart Door-Lock (model=%s, env=%s)", CONFIG_BJQ_DEVICE_MODEL, env_name);

    /* 1. Storage & core ESP-IDF event/netif infrastructure */
    ESP_ERROR_CHECK(app_init_nvs());

    esp_err_t err = esp_event_loop_create_default();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_ERROR_CHECK(err);
    }

    /* 2. Board HAL (boot-safe GPIO21 LOW, shared I2C0, PCF8575, SPI2 MFRC522) */
    ESP_ERROR_CHECK(bjq_lock_hal_init());
    app_log_rfid_probe();

    /* 3. Core Lock FSM & Offline-First Access Control (< 1 s local access readiness) */
    ESP_ERROR_CHECK(bjq_lock_core_init(NULL));
    ESP_ERROR_CHECK(bjq_lock_core_start());

    ESP_ERROR_CHECK(bjq_access_mgr_init(NULL));
    ESP_ERROR_CHECK(bjq_access_mgr_start());

    /* 4. Media & Comms Services (decoupled via BJQ_LOCK_EVENT + signaling hooks) */
    ESP_ERROR_CHECK(bjq_media_svc_init(NULL));

    ESP_ERROR_CHECK(bjq_comms_mgr_init(NULL));
    ESP_ERROR_CHECK(bjq_media_svc_register_webrtc_send_cb(app_webrtc_send_cb, NULL));
    ESP_ERROR_CHECK(bjq_comms_mgr_register_webrtc_sig_cb(app_webrtc_recv_cb, NULL));
    ESP_ERROR_CHECK(bjq_comms_mgr_register_rfid_cmd_cb(app_rfid_cmd_cb, NULL));
    ESP_ERROR_CHECK(bjq_comms_mgr_register_ota_parsed_cb(app_ota_cmd_cb, NULL));
    ESP_ERROR_CHECK(bjq_comms_mgr_start());

    /* 5. Safety-Gated OTA Service & Post-Boot Rollback Self-Test */
    ESP_ERROR_CHECK(bjq_ota_svc_init(NULL));
    ESP_ERROR_CHECK(bjq_ota_svc_register_selftest_cb(app_ota_selftest_cb, NULL));
    ESP_ERROR_CHECK(bjq_ota_svc_register_reboot_blocker_cb(app_ota_reboot_blocker_cb, NULL));
    ESP_ERROR_CHECK(bjq_ota_svc_start());

    ESP_LOGI(TAG, "All door-lock services started (state=%s)", bjq_lock_state_name(bjq_lock_core_get_state()));

    int64_t last_health_us = esp_timer_get_time();
    const int64_t health_interval_us = (int64_t)CONFIG_BJQ_MAIN_HEARTBEAT_INTERVAL_S * 1000000LL;

    while (true) {
        if (bjq_ota_svc_is_pending_verify()) {
            esp_err_t st_err = bjq_ota_svc_run_post_boot_selftest(bjq_comms_mgr_is_mqtt_connected());
            if (st_err != ESP_OK && st_err != ESP_ERR_NOT_FINISHED) {
                ESP_LOGE(TAG, "Post-boot OTA self-test failed: %s", esp_err_to_name(st_err));
            }
        }

        int64_t now_us = esp_timer_get_time();
        if ((now_us - last_health_us) >= health_interval_us) {
            last_health_us = now_us;
            size_t free_internal = heap_caps_get_free_size(MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
            size_t free_spiram = heap_caps_get_free_size(MALLOC_CAP_SPIRAM);
            ESP_LOGD(TAG, "Health: state=%s mqtt=%s internal_free=%u psram_free=%u",
                     bjq_lock_state_name(bjq_lock_core_get_state()), bjq_comms_mgr_is_mqtt_connected() ? "up" : "down",
                     (unsigned)free_internal, (unsigned)free_spiram);
        }

        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
