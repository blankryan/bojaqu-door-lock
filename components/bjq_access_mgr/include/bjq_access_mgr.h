/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bjq_lock_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bjq_access_mgr.h
 * @brief Offline-first RFID credential management, verification, and lockout policy.
 */

/** @brief Maximum ISO/IEC 14443-3A UID length in bytes. */
#define BJQ_ACCESS_UID_MAX_LEN 10U

/** @brief Maximum length of a card identifier string (including NUL terminator). */
#define BJQ_ACCESS_CARD_ID_MAX_LEN 32U

/** @brief Maximum length of a human-readable card label (including NUL terminator). */
#define BJQ_ACCESS_LABEL_MAX_LEN 32U

/** @brief Length of a SHA-256 salted UID digest in bytes. */
#define BJQ_ACCESS_UID_HASH_LEN 32U

/** @brief AES-128 diversification master key length in bytes. */
#define BJQ_ACCESS_KEY_LEN 16U

/** @brief NVS namespace used to persist local credential records and master key metadata. */
#define BJQ_ACCESS_NVS_NAMESPACE "bjq_access"

/**
 * @brief Authentication mechanism used to validate an RFID credential.
 */
typedef enum {
    BJQ_ACCESS_AUTH_DESFIRE_AES = 0, /**< Production MIFARE DESFire EV2/EV3 AES-128 mutual auth. */
    BJQ_ACCESS_AUTH_UID_FALLBACK,    /**< Dev-only ISO/IEC 14443-3A UID whitelist fallback. */
} bjq_access_auth_mode_t;

/**
 * @brief Detailed outcome of an RFID verification attempt.
 */
typedef enum {
    BJQ_ACCESS_VERIFY_GRANTED = 0,        /**< Credential matched and is currently valid. */
    BJQ_ACCESS_VERIFY_DENIED_UNKNOWN,     /**< Credential is not enrolled in the local store. */
    BJQ_ACCESS_VERIFY_DENIED_REVOKED,     /**< Credential exists but was revoked or disabled. */
    BJQ_ACCESS_VERIFY_DENIED_EXPIRED,     /**< Credential validity window is not active. */
    BJQ_ACCESS_VERIFY_DENIED_LOCKOUT,     /**< Reader is temporarily locked out due to failures. */
    BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL,   /**< Cryptographic authentication failed. */
    BJQ_ACCESS_VERIFY_DENIED_UNSUPPORTED, /**< Card type or policy is disallowed in this build. */
} bjq_access_verify_status_t;

/**
 * @brief Local RFID credential record stored in NVS.
 */
typedef struct {
    char card_id[BJQ_ACCESS_CARD_ID_MAX_LEN];  /**< Unique backend card identifier. */
    char label[BJQ_ACCESS_LABEL_MAX_LEN];      /**< Friendly label (for audit/display). */
    uint8_t uid_hash[BJQ_ACCESS_UID_HASH_LEN]; /**< Salted SHA-256 hash of card UID. */
    uint8_t uid[BJQ_ACCESS_UID_MAX_LEN];       /**< Raw UID bytes (used only in dev fallback). */
    uint8_t uid_len;                           /**< Valid byte count in @p uid (4, 7, or 10). */
    uint8_t key_version;                       /**< Diversified DESFire key version. */
    uint32_t access_flags;                     /**< Policy bitmask (bit 0 = normal unlock). */
    int64_t valid_from_epoch;                  /**< UTC start epoch in seconds (0 = unbounded). */
    int64_t valid_until_epoch;                 /**< UTC end epoch in seconds (0 = unbounded). */
    bool enabled;                              /**< True when card is active. */
    bool revoked;                              /**< True when card has been permanently revoked. */
} bjq_access_card_record_t;

/**
 * @brief Runtime configuration for the access manager service.
 */
typedef struct {
    uint32_t poll_interval_ms;   /**< RFID polling interval in ms (0 uses 100 ms default). */
    uint32_t lockout_threshold;  /**< Failed attempts before lockout (0 uses Kconfig default). */
    uint32_t lockout_cooldown_s; /**< Initial lockout cooldown in s (0 uses Kconfig default). */
    uint32_t auto_relock_ms;     /**< Requested unlock hold time in ms (0 uses core default). */
} bjq_access_config_t;

/**
 * @brief Current runtime status of the access manager.
 */
typedef struct {
    bool initialized;             /**< True if bjq_access_mgr_init() succeeded. */
    bool running;                 /**< True if RFID polling task is running. */
    bool enroll_mode_active;      /**< True if timed card enrollment window is open. */
    bool locked_out;              /**< True while brute-force cooldown is active. */
    uint32_t card_count;          /**< Number of enrolled records in local store. */
    uint32_t failed_attempts;     /**< Failed attempts within the active 60 s window. */
    uint32_t lockout_remaining_s; /**< Remaining cooldown seconds if @p locked_out is true. */
    uint32_t lockout_multiplier;  /**< Exponential cooldown multiplier (1x..4x). */
} bjq_access_status_t;

/**
 * @brief Result returned by bjq_access_mgr_verify_uid().
 */
typedef struct {
    bool granted;                             /**< True if access is granted. */
    bjq_access_verify_status_t status;        /**< Specific verification status code. */
    bjq_access_auth_mode_t auth_mode;         /**< Authentication mechanism used. */
    char card_id[BJQ_ACCESS_CARD_ID_MAX_LEN]; /**< Matched card ID (empty if unknown). */
} bjq_access_verify_result_t;

/**
 * @brief Initialize the access manager, load credential store metadata from NVS, and prepare locks.
 *
 * @param[in] config Optional configuration struct, or NULL to use defaults.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if already initialized
 *      - ESP_ERR_NO_MEM if memory or synchronization object allocation fails
 *      - Other NVS error codes on storage failure
 */
esp_err_t bjq_access_mgr_init(const bjq_access_config_t *config);

/**
 * @brief Stop polling (if running), release resources, and zeroize in-memory credential material.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_deinit(void);

/**
 * @brief Start the RFID polling and verification task on Core 1.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized or already running
 *      - ESP_ERR_NO_MEM if task creation fails
 */
esp_err_t bjq_access_mgr_start(void);

/**
 * @brief Stop the RFID polling and verification task.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized or not running
 */
esp_err_t bjq_access_mgr_stop(void);

/**
 * @brief Enroll or update an authorized RFID card record in the local store and persist to NVS.
 *
 * @param[in] record Pointer to credential record. Must not be NULL and must have non-empty card_id.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p record is NULL or invalid
 *      - ESP_ERR_INVALID_STATE if not initialized
 *      - ESP_ERR_NO_MEM if local store has reached CONFIG_BJQ_ACCESS_MAX_CARDS
 */
esp_err_t bjq_access_mgr_enroll_card(const bjq_access_card_record_t *record);

/**
 * @brief Open or close a timed enrollment window (for app-assisted physical tap enrollment).
 *
 * @param[in] duration_s Window duration in seconds (0 closes any active window immediately).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_start_enroll_window(uint32_t duration_s);

/**
 * @brief Revoke an enrolled card by card ID and persist the revocation to NVS.
 *
 * @param[in] card_id Null-terminated card identifier string. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p card_id is NULL or empty
 *      - ESP_ERR_NOT_FOUND if no matching card record exists
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_revoke_card(const char *card_id);

/**
 * @brief Replace the local credential table from a cloud/MQTTS sync payload and persist to NVS.
 *
 * @param[in] records Array of credential records (may be NULL only when @p count is 0).
 * @param[in] count Number of entries in @p records (must not exceed CONFIG_BJQ_ACCESS_MAX_CARDS).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p records is NULL with non-zero @p count, or @p count exceeds limit
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_sync_cards(const bjq_access_card_record_t *records, size_t count);

/**
 * @brief Verify a presented card UID/SAK against DESFire policy or dev-only UID fallback whitelist.
 *
 * Updates brute-force rate-limiting counters on failure. Does not log raw UIDs or secrets.
 *
 * @param[in] uid Pointer to card UID bytes. Must not be NULL.
 * @param[in] uid_len Length of @p uid (4, 7, or 10).
 * @param[in] sak ISO/IEC 14443-3A Select Acknowledge byte.
 * @param[out] out_result Verification outcome. Must not be NULL.
 *
 * @return
 *      - ESP_OK when verification completed (inspect @p out_result->granted for decision)
 *      - ESP_ERR_INVALID_ARG if pointers are NULL or @p uid_len is invalid
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_verify_uid(const uint8_t *uid, size_t uid_len, uint8_t sak,
                                    bjq_access_verify_result_t *out_result);

/**
 * @brief Store or rotate the AES-128 diversification master key in NVS.
 *
 * Zeroizes temporary stack buffers after persistence. Never logs key material.
 *
 * @param[in] key Pointer to key bytes. Must not be NULL.
 * @param[in] key_len Must equal @ref BJQ_ACCESS_KEY_LEN (16 bytes).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p key is NULL or @p key_len != BJQ_ACCESS_KEY_LEN
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_set_master_key(const uint8_t *key, size_t key_len);

/**
 * @brief Retrieve a snapshot of the access manager status and lockout counters.
 *
 * @param[out] out_status Destination status structure. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p out_status is NULL
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_get_status(bjq_access_status_t *out_status);

/**
 * @brief Clear any active RFID brute-force lockout and reset failure counters.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_clear_lockout(void);

/**
 * @brief Copy enrolled card metadata into a caller-supplied array.
 *
 * @param[out] out_records Destination array. Must not be NULL when @p max_records > 0.
 * @param[in] max_records Capacity of @p out_records.
 * @param[out] out_count Number of records copied. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p out_count is NULL or @p out_records is NULL with @p max_records > 0
 *      - ESP_ERR_INVALID_STATE if not initialized
 */
esp_err_t bjq_access_mgr_list_cards(bjq_access_card_record_t *out_records, size_t max_records, size_t *out_count);

#ifdef __cplusplus
}
#endif
