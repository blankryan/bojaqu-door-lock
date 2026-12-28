/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_event.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bjq_lock_types.h
 * @brief Shared event base, states, commands, and payloads across Bojaqu door-lock services.
 */

/**
 * @brief ESP event base for all door-lock domain events.
 */
ESP_EVENT_DECLARE_BASE(BJQ_LOCK_EVENT);

/**
 * @brief Event IDs emitted under @ref BJQ_LOCK_EVENT.
 */
typedef enum {
    BJQ_LOCK_EVENT_STATE_CHANGED = 0,
    BJQ_LOCK_EVENT_DOOR_SENSOR_CHANGED,
    BJQ_LOCK_EVENT_DOORBELL_PRESSED,
    BJQ_LOCK_EVENT_TAMPER_ALERT,
    BJQ_LOCK_EVENT_ACCESS_RESULT,
    BJQ_LOCK_EVENT_OTA_STATUS,
} bjq_lock_event_id_t;

/**
 * @brief Lock controller finite-state machine states.
 */
typedef enum {
    BJQ_LOCK_STATE_LOCKED = 0,
    BJQ_LOCK_STATE_UNLOCKING,
    BJQ_LOCK_STATE_UNLOCKED,
    BJQ_LOCK_STATE_DOOR_OPEN,
    BJQ_LOCK_STATE_DOOR_AJAR_ALARM,
    BJQ_LOCK_STATE_FORCED_OPEN_ALARM,
    BJQ_LOCK_STATE_LOCKOUT,
} bjq_lock_state_t;

/**
 * @brief Source / actor category for lock and access operations.
 */
typedef enum {
    BJQ_UNLOCK_SRC_RFID = 0,
    BJQ_UNLOCK_SRC_REMOTE_MQTT,
    BJQ_UNLOCK_SRC_OFFLINE_BLE,
    BJQ_UNLOCK_SRC_EXIT_BUTTON,
    BJQ_UNLOCK_SRC_INTERNAL,
} bjq_unlock_source_t;

/**
 * @brief Command types accepted by bjq_lock_core_submit_cmd().
 */
typedef enum {
    BJQ_LOCK_CMD_UNLOCK = 0,
    BJQ_LOCK_CMD_LOCK,
    BJQ_LOCK_CMD_REPORT_INVALID_RFID,
    BJQ_LOCK_CMD_ENTER_LOCKOUT,
    BJQ_LOCK_CMD_CLEAR_ALARM,
} bjq_lock_cmd_type_t;

/**
 * @brief Command message submitted to the lock core FSM queue.
 */
typedef struct {
    bjq_lock_cmd_type_t type;   /**< Requested FSM command. */
    bjq_unlock_source_t source; /**< Requesting subsystem or actor. */
    uint32_t duration_ms;       /**< Optional unlock/lockout duration override (0 = default). */
    char actor_id[32];          /**< Non-secret credential ID, request ID, or label. */
} bjq_lock_cmd_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_STATE_CHANGED.
 */
typedef struct {
    bjq_lock_state_t prev_state; /**< Previous FSM state. */
    bjq_lock_state_t new_state;  /**< New FSM state. */
    bjq_unlock_source_t source;  /**< Triggering source. */
    int64_t timestamp_us;        /**< Monotonic esp_timer timestamp in microseconds. */
    char actor_id[32];           /**< Associated non-secret actor/credential ID. */
} bjq_lock_state_evt_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_DOOR_SENSOR_CHANGED.
 */
typedef struct {
    bool door_open;       /**< True if door reed indicates open, false if closed. */
    int64_t timestamp_us; /**< Monotonic esp_timer timestamp in microseconds. */
} bjq_lock_door_evt_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_DOORBELL_PRESSED.
 */
typedef struct {
    int64_t timestamp_us; /**< Monotonic esp_timer timestamp in microseconds. */
} bjq_lock_doorbell_evt_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_TAMPER_ALERT.
 */
typedef struct {
    bool active;          /**< True when enclosure tamper switch is open/active. */
    int64_t timestamp_us; /**< Monotonic esp_timer timestamp in microseconds. */
} bjq_lock_tamper_evt_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_ACCESS_RESULT.
 */
typedef struct {
    bool granted;               /**< True if access granted, false if denied. */
    bjq_unlock_source_t source; /**< Verification channel. */
    esp_err_t reason;           /**< ESP_OK when granted or denial reason code. */
    uint8_t fail_count;         /**< Consecutive failure counter when applicable. */
    int64_t timestamp_us;       /**< Monotonic esp_timer timestamp in microseconds. */
    char credential_id[32];     /**< Non-secret credential label or masked UID/key ID. */
} bjq_lock_access_result_evt_t;

/**
 * @brief OTA update lifecycle states reported via @ref BJQ_LOCK_EVENT_OTA_STATUS.
 */
typedef enum {
    BJQ_OTA_STATE_IDLE = 0,
    BJQ_OTA_STATE_CHECKING,
    BJQ_OTA_STATE_AWAITING_CONFIRM,
    BJQ_OTA_STATE_DOWNLOADING,
    BJQ_OTA_STATE_VERIFYING,
    BJQ_OTA_STATE_WAITING_SAFE_REBOOT,
    BJQ_OTA_STATE_REBOOTING,
    BJQ_OTA_STATE_PENDING_VERIFY,
    BJQ_OTA_STATE_FAILED,
} bjq_ota_state_t;

/**
 * @brief Payload for @ref BJQ_LOCK_EVENT_OTA_STATUS.
 */
typedef struct {
    bjq_ota_state_t state;   /**< Current OTA service state. */
    uint8_t progress_pct;    /**< Download progress 0..100%. */
    esp_err_t err;           /**< ESP_OK or error reason on failure. */
    char target_version[32]; /**< Target firmware version string if known. */
} bjq_lock_ota_status_evt_t;

#ifdef __cplusplus
}
#endif
