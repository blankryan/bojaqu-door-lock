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
 * @file bjq_lock_core.h
 * @brief Public API for the core lock controller finite-state machine and safety gates.
 */

/**
 * @brief Runtime timing configuration for @ref bjq_lock_core_init.
 *
 * Pass NULL to bjq_lock_core_init() or set any field to 0 to use Kconfig defaults.
 */
typedef struct {
    uint32_t auto_relock_ms;       /**< Default auto-relock duration (0 -> Kconfig). */
    uint32_t ajar_alarm_ms;        /**< Door open threshold before ajar alarm (0 -> Kconfig). */
    uint32_t door_close_settle_ms; /**< Settle debounce after door closes (0 -> Kconfig). */
    uint32_t ota_rfid_quiet_ms;    /**< Quiet window after RFID tap for OTA reboot (0 -> Kconfig). */
} bjq_lock_core_config_t;

/**
 * @brief Initialize the lock core FSM, command queue, timers, and HAL callbacks.
 *
 * @param[in] config Optional runtime configuration (NULL uses Kconfig defaults).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_NO_MEM if queue or timer creation fails
 *      - ESP_ERR_INVALID_STATE if HAL is not initialized
 */
esp_err_t bjq_lock_core_init(const bjq_lock_core_config_t *config);

/**
 * @brief Start the Core 1 lock_core_task and begin monitoring sensors and commands.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_lock_core_start(void);

/**
 * @brief Stop lock_core_task and ensure the lock actuator is de-energized.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_core_stop(void);

/**
 * @brief Stop lock_core_task (if running), release timers/queues/mutexes, and unregister HAL callbacks.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_core_deinit(void);

/**
 * @brief Submit a command to the lock core FSM queue.
 *
 * @param[in] cmd        Command payload. Must not be NULL.
 * @param[in] timeout_ms Queue send timeout in milliseconds.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if @p cmd is NULL
 *      - ESP_ERR_INVALID_STATE if lock core is not initialized
 *      - ESP_ERR_TIMEOUT if the command queue is full
 */
esp_err_t bjq_lock_core_submit_cmd(const bjq_lock_cmd_t *cmd, uint32_t timeout_ms);

/**
 * @brief Return the current lock FSM state in a thread-safe manner.
 *
 * @return Current @ref bjq_lock_state_t.
 */
bjq_lock_state_t bjq_lock_core_get_state(void);

/**
 * @brief Return the latest debounced door-open sensor state.
 *
 * @return True if door is open, false if closed.
 */
bool bjq_lock_core_is_door_open(void);

/**
 * @brief Return the latest enclosure tamper switch state.
 *
 * @return True if tamper is active, false if closed.
 */
bool bjq_lock_core_is_tamper_active(void);

/**
 * @brief Record recent RFID card activity to defer OTA reboots during active use.
 */
void bjq_lock_core_notify_rfid_activity(void);

/**
 * @brief Evaluate whether the physical lock is in a safe state to reboot for OTA.
 *
 * Returns true only when lock core is running, the door is closed, the FSM state is
 * @ref BJQ_LOCK_STATE_LOCKED, and at least 10 s (or configured quiet window) has elapsed
 * since the last RFID tap.
 *
 * @return True if safe to reboot for OTA, false otherwise.
 */
bool bjq_lock_core_is_safe_for_ota(void);

/**
 * @brief Return a human-readable string name for a @ref bjq_lock_state_t value.
 *
 * @param[in] state FSM state enum.
 *
 * @return Static NUL-terminated string (never NULL).
 */
const char *bjq_lock_state_name(bjq_lock_state_t state);

/**
 * @brief Return a human-readable string name for a @ref bjq_unlock_source_t value.
 *
 * @param[in] source Unlock source enum.
 *
 * @return Static NUL-terminated string (never NULL).
 */
const char *bjq_unlock_source_name(bjq_unlock_source_t source);

#ifdef __cplusplus
}
#endif
