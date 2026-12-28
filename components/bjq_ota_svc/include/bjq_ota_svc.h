/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "bjq_lock_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bjq_ota_svc.h
 * @brief Safety-gated HTTPS OTA manager and post-boot rollback verification service.
 */

/** @brief Maximum semantic version string length (including NUL terminator). */
#define BJQ_OTA_VERSION_MAX_LEN 32U

/** @brief Maximum HTTPS firmware or manifest URL length (including NUL terminator). */
#define BJQ_OTA_URL_MAX_LEN 256U

/** @brief Hex-encoded SHA-256 string length (64 hex chars + NUL terminator). */
#define BJQ_OTA_SHA256_HEX_LEN 65U

/**
 * @brief Parsed firmware release manifest metadata.
 */
typedef struct {
    char version[BJQ_OTA_VERSION_MAX_LEN];   /**< Target semantic version (e.g., "1.2.0"). */
    uint32_t sec_ver;                        /**< Monotonic security version from manifest. */
    char firmware_url[BJQ_OTA_URL_MAX_LEN];  /**< HTTPS binary URL for esp_https_ota. */
    char sha256_hex[BJQ_OTA_SHA256_HEX_LEN]; /**< Expected lowercase/uppercase hex SHA-256 digest. */
    bool urgent;                             /**< True for urgent security patches overriding deferral. */
    bool auto_update;                        /**< Manifest-level auto-update hint. */
} bjq_ota_manifest_t;

/**
 * @brief Current runtime status of the OTA service.
 */
typedef struct {
    bool pending_verify;                           /**< True if booted slot is ESP_OTA_IMG_PENDING_VERIFY. */
    bool reboot_pending;                           /**< True if new image is staged and awaiting safe reboot. */
    bjq_ota_state_t state;                         /**< Current OTA state machine state. */
    uint8_t download_progress_pct;                 /**< Download progress percentage (0..100). */
    char running_version[BJQ_OTA_VERSION_MAX_LEN]; /**< Running app version from esp_app_desc. */
    char target_version[BJQ_OTA_VERSION_MAX_LEN];  /**< Target version for active/pending update. */
    esp_err_t last_error;                          /**< Last recorded OTA operation error code. */
} bjq_ota_status_t;

/**
 * @brief Application-supplied health check callback executed during post-boot OTA self-test.
 *
 * @param[in] user_ctx User context registered via bjq_ota_svc_register_selftest_cb().
 *
 * @return ESP_OK when application subsystems (Wi-Fi, MQTTS, peripherals) are healthy.
 */
typedef esp_err_t (*bjq_ota_selftest_cb_t)(void *user_ctx);

/**
 * @brief Optional callback queried by the OTA safety gate to check external reboot blockers.
 *
 * Return true when an external activity (such as an active WebRTC intercom call) must defer
 * an OTA reboot; return false when no external blocker is active.
 *
 * @param[in] user_ctx User context registered via bjq_ota_svc_register_reboot_blocker_cb().
 *
 * @return True if OTA reboot must be deferred, false otherwise.
 */
typedef bool (*bjq_ota_reboot_blocker_cb_t)(void *user_ctx);

/**
 * @brief Configuration options for the OTA service.
 */
typedef struct {
    const char *manifest_url;    /**< Manifest HTTPS URL (NULL uses CONFIG_BJQ_OTA_MANIFEST_URL). */
    const char *server_cert_pem; /**< Optional pinned server CA PEM (NULL uses CRT bundle). */
    uint32_t check_interval_s;   /**< Periodic check interval in s (0 uses Kconfig default). */
    uint32_t selftest_timeout_s; /**< Post-boot self-test timeout in s (0 uses Kconfig default). */
    bool auto_update_enabled;    /**< Local user preference for automatic OTA installation. */
} bjq_ota_config_t;

/**
 * @brief Initialize the OTA service and inspect the running partition's OTA verify state.
 *
 * @param[in] config Optional configuration struct, or NULL to use Kconfig defaults.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if already initialized
 *      - ESP_ERR_NO_MEM if synchronization primitive allocation fails
 */
esp_err_t bjq_ota_svc_init(const bjq_ota_config_t *config);

/**
 * @brief Stop the OTA background task (if running) and release service resources.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_ota_svc_deinit(void);

/**
 * @brief Start the background OTA scheduler and safe-reboot monitor task on Core 0.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized or already running
 *      - ESP_ERR_NO_MEM if task creation fails
 */
esp_err_t bjq_ota_svc_start(void);

/**
 * @brief Stop the background OTA task.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized or not running
 */
esp_err_t bjq_ota_svc_stop(void);

/**
 * @brief Request an immediate firmware release manifest check.
 *
 * @return
 *      - ESP_OK if the check request was queued or initiated
 *      - ESP_ERR_INVALID_STATE if not initialized or an OTA transfer is already active
 */
esp_err_t bjq_ota_svc_check_now(void);

/**
 * @brief Supply release manifest metadata received from MQTTS cmd/ota_available.
 *
 * Transitions to AWAITING_CONFIRM or DOWNLOADING depending on auto-update/urgent flags.
 *
 * @param[in] manifest Pointer to manifest descriptor. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p manifest is NULL or contains empty version/URL
 *      - ESP_ERR_INVALID_STATE if not initialized or an update is already in progress
 */
esp_err_t bjq_ota_svc_notify_available(const bjq_ota_manifest_t *manifest);

/**
 * @brief Confirm or defer a pending OTA update awaiting user confirmation.
 *
 * @param[in] accept True to proceed with download/install, false to defer and return to IDLE.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized or no update is awaiting confirmation
 */
esp_err_t bjq_ota_svc_confirm_update(bool accept);

/**
 * @brief Register an optional application callback invoked during post-boot OTA self-test.
 *
 * @param[in] cb       Self-test callback function (may be NULL to clear).
 * @param[in] user_ctx Opaque pointer passed to @p cb.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_ota_svc_register_selftest_cb(bjq_ota_selftest_cb_t cb, void *user_ctx);

/**
 * @brief Register an optional callback indicating whether an external activity blocks OTA reboot.
 *
 * Decouples @c bjq_ota_svc from @c bjq_media_svc so active WebRTC calls defer OTA reboots
 * without introducing a circular component dependency.
 *
 * @param[in] cb       Reboot blocker callback function (may be NULL to clear).
 * @param[in] user_ctx Opaque pointer passed to @p cb.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_ota_svc_register_reboot_blocker_cb(bjq_ota_reboot_blocker_cb_t cb, void *user_ctx);

/**
 * @brief Evaluate post-boot OTA self-test checks and confirm or roll back the running image.
 *
 * When running in ESP_OTA_IMG_PENDING_VERIFY, verifies HAL/MFRC522 hardware readiness,
 * network readiness (or selftest timeout expiry), and any registered callback before calling
 * esp_ota_mark_app_valid_cancel_rollback() or esp_ota_mark_app_invalid_rollback_and_reboot().
 *
 * @param[in] network_ready True once Wi-Fi + MQTTS connectivity is confirmed healthy.
 *
 * @return
 *      - ESP_OK if image is already valid or has just been marked valid
 *      - ESP_ERR_NOT_FINISHED if still waiting for @p network_ready within timeout
 *      - ESP_ERR_INVALID_STATE if not initialized
 *      - Other error codes if health checks failed or rollback could not be executed
 */
esp_err_t bjq_ota_svc_run_post_boot_selftest(bool network_ready);

/**
 * @brief Retrieve a thread-safe snapshot of the current OTA status.
 *
 * @param[out] out_status Destination status structure. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p out_status is NULL
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_ota_svc_get_status(bjq_ota_status_t *out_status);

/**
 * @brief Check whether the currently booted slot is in ESP_OTA_IMG_PENDING_VERIFY state.
 *
 * @return True if post-boot confirmation is still pending, false otherwise.
 */
bool bjq_ota_svc_is_pending_verify(void);

/**
 * @brief Query the door-lock safety gate to determine if an OTA reboot is currently safe.
 *
 * Delegates to bjq_lock_core_is_safe_for_ota() (door closed, LOCKED, >= 10 s RFID quiet).
 *
 * @return True if safe to reboot into a newly flashed OTA slot, false otherwise.
 */
bool bjq_ota_svc_is_safe_to_reboot(void);

#ifdef __cplusplus
}
#endif
