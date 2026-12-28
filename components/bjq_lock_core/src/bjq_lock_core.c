/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stdint.h>
#include <string.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"

ESP_EVENT_DEFINE_BASE(BJQ_LOCK_EVENT);

static const char *TAG = "bjq_lock_core";

#define BJQ_CORE_CMD_QUEUE_LEN 16U
#define BJQ_CORE_POLL_PERIOD_MS 200U

enum {
    BJQ_CORE_EVT_IOEXP = (1U << 0),
    BJQ_CORE_EVT_AUTO_RELOCK = (1U << 1),
    BJQ_CORE_EVT_AJAR_ALARM = (1U << 2),
    BJQ_CORE_EVT_DOOR_SETTLE = (1U << 3),
    BJQ_CORE_EVT_LOCKOUT_END = (1U << 4),
    BJQ_CORE_EVT_SOLENOID_WDT = (1U << 5),
    BJQ_CORE_EVT_CMD_READY = (1U << 6),
    BJQ_CORE_EVT_STOP = (1U << 7),
};

static bool s_initialized = false;
static bool s_running = false;
static bjq_lock_core_config_t s_cfg = {0};

static QueueHandle_t s_cmd_queue = NULL;
static SemaphoreHandle_t s_state_mutex = NULL;
static TaskHandle_t s_lock_task = NULL;

static esp_timer_handle_t s_relock_timer = NULL;
static esp_timer_handle_t s_ajar_timer = NULL;
static esp_timer_handle_t s_settle_timer = NULL;
static esp_timer_handle_t s_lockout_timer = NULL;

static bjq_lock_state_t s_state = BJQ_LOCK_STATE_LOCKED;
static bool s_door_open = false;
static bool s_doorbell_pressed = false;
static bool s_exit_pressed = false;
static bool s_tamper_active = false;
static uint8_t s_lockout_escalations = 0;
static int64_t s_last_rfid_activity_us = 0;

static void core_notify_from_isr_bit(uint32_t bit)
{
    TaskHandle_t task = s_lock_task;
    if (task == NULL) {
        return;
    }
    BaseType_t higher_woken = pdFALSE;
    (void)xTaskNotifyFromISR(task, bit, eSetBits, &higher_woken);
    portYIELD_FROM_ISR(higher_woken);
}

static void core_notify_task_bit(uint32_t bit)
{
    TaskHandle_t task = s_lock_task;
    if (task != NULL) {
        (void)xTaskNotify(task, bit, eSetBits);
    }
}

static void IRAM_ATTR core_ioexp_isr_cb(void *user_ctx)
{
    (void)user_ctx;
    if (xPortInIsrContext()) {
        core_notify_from_isr_bit(BJQ_CORE_EVT_IOEXP);
    } else {
        core_notify_task_bit(BJQ_CORE_EVT_IOEXP);
    }
}

static void core_watchdog_cb(void *user_ctx)
{
    (void)user_ctx;
    core_notify_task_bit(BJQ_CORE_EVT_SOLENOID_WDT);
}

static void core_relock_timer_cb(void *arg)
{
    (void)arg;
    core_notify_task_bit(BJQ_CORE_EVT_AUTO_RELOCK);
}

static void core_ajar_timer_cb(void *arg)
{
    (void)arg;
    core_notify_task_bit(BJQ_CORE_EVT_AJAR_ALARM);
}

static void core_settle_timer_cb(void *arg)
{
    (void)arg;
    core_notify_task_bit(BJQ_CORE_EVT_DOOR_SETTLE);
}

static void core_lockout_timer_cb(void *arg)
{
    (void)arg;
    core_notify_task_bit(BJQ_CORE_EVT_LOCKOUT_END);
}

static void core_stop_all_timers(void)
{
    if (s_relock_timer != NULL) {
        (void)esp_timer_stop(s_relock_timer);
    }
    if (s_ajar_timer != NULL) {
        (void)esp_timer_stop(s_ajar_timer);
    }
    if (s_settle_timer != NULL) {
        (void)esp_timer_stop(s_settle_timer);
    }
    if (s_lockout_timer != NULL) {
        (void)esp_timer_stop(s_lockout_timer);
    }
}

static void core_post_event(bjq_lock_event_id_t id, const void *data, size_t size)
{
    esp_err_t err = esp_event_post(BJQ_LOCK_EVENT, id, data, size, pdMS_TO_TICKS(50));
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGW(TAG, "esp_event_post(%d) failed: %s", (int)id, esp_err_to_name(err));
    }
}

static void core_apply_state_led(bjq_lock_state_t state)
{
    bjq_hal_status_led_t led = BJQ_LED_IDLE_GREEN;
    switch (state) {
    case BJQ_LOCK_STATE_UNLOCKING:
    case BJQ_LOCK_STATE_UNLOCKED:
    case BJQ_LOCK_STATE_DOOR_OPEN:
        led = BJQ_LED_UNLOCKED_GREEN;
        break;
    case BJQ_LOCK_STATE_DOOR_AJAR_ALARM:
    case BJQ_LOCK_STATE_FORCED_OPEN_ALARM:
    case BJQ_LOCK_STATE_LOCKOUT:
        led = BJQ_LED_ALARM_RED_BLINK;
        break;
    case BJQ_LOCK_STATE_LOCKED:
    default:
        led = BJQ_LED_IDLE_GREEN;
        break;
    }
    (void)bjq_lock_hal_set_status_led(led);
}

static void core_transition(bjq_lock_state_t next_state, bjq_unlock_source_t source, const char *actor_id)
{
    bjq_lock_state_t prev_state;
    if (xSemaphoreTake(s_state_mutex, portMAX_DELAY) == pdTRUE) {
        prev_state = s_state;
        s_state = next_state;
        xSemaphoreGive(s_state_mutex);
    } else {
        prev_state = s_state;
        s_state = next_state;
    }

    if (prev_state == next_state) {
        return;
    }

    if (next_state == BJQ_LOCK_STATE_LOCKED || next_state == BJQ_LOCK_STATE_FORCED_OPEN_ALARM ||
        next_state == BJQ_LOCK_STATE_LOCKOUT || next_state == BJQ_LOCK_STATE_DOOR_AJAR_ALARM) {
        (void)bjq_lock_hal_set_actuator(false);
    }

    core_apply_state_led(next_state);

    bjq_lock_state_evt_t evt = {
        .prev_state = prev_state,
        .new_state = next_state,
        .source = source,
        .timestamp_us = esp_timer_get_time(),
    };
    if (actor_id != NULL) {
        strlcpy(evt.actor_id, actor_id, sizeof(evt.actor_id));
    }

    ESP_LOGI(TAG, "State: %s -> %s (src=%s)", bjq_lock_state_name(prev_state), bjq_lock_state_name(next_state),
             bjq_unlock_source_name(source));
    core_post_event(BJQ_LOCK_EVENT_STATE_CHANGED, &evt, sizeof(evt));
}

static void core_start_unlock(bjq_unlock_source_t source, uint32_t duration_ms, const char *actor_id)
{
    uint32_t relock_ms = (duration_ms == 0U) ? s_cfg.auto_relock_ms : duration_ms;
    if (relock_ms > 15000U) {
        relock_ms = 15000U;
    }

    core_stop_all_timers();
    s_lockout_escalations = 0;

    core_transition(BJQ_LOCK_STATE_UNLOCKING, source, actor_id);
    esp_err_t err = bjq_lock_hal_set_actuator(true);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to energize GPIO21 actuator: %s", esp_err_to_name(err));
        core_transition(BJQ_LOCK_STATE_LOCKED, BJQ_UNLOCK_SRC_INTERNAL, "hal_err");
        return;
    }

    (void)esp_timer_start_once(s_relock_timer, (uint64_t)relock_ms * 1000ULL);
    core_transition(BJQ_LOCK_STATE_UNLOCKED, source, actor_id);
}

static void core_enter_lockout(bjq_unlock_source_t source, uint32_t duration_ms, const char *actor_id)
{
    core_stop_all_timers();
    uint32_t cooldown_ms = duration_ms;
    if (cooldown_ms == 0U) {
        uint32_t shift = (s_lockout_escalations > 2U) ? 2U : s_lockout_escalations;
        cooldown_ms = CONFIG_BJQ_LOCK_LOCKOUT_BASE_MS << shift;
        if (cooldown_ms > CONFIG_BJQ_LOCK_LOCKOUT_MAX_MS) {
            cooldown_ms = CONFIG_BJQ_LOCK_LOCKOUT_MAX_MS;
        }
        if (s_lockout_escalations < 2U) {
            s_lockout_escalations++;
        }
    }

    core_transition(BJQ_LOCK_STATE_LOCKOUT, source, actor_id);
    (void)esp_timer_start_once(s_lockout_timer, (uint64_t)cooldown_ms * 1000ULL);
}

static void core_handle_cmd(const bjq_lock_cmd_t *cmd)
{
    if (cmd->source == BJQ_UNLOCK_SRC_RFID) {
        bjq_lock_core_notify_rfid_activity();
    }

    bjq_lock_state_t cur = bjq_lock_core_get_state();

    switch (cmd->type) {
    case BJQ_LOCK_CMD_UNLOCK:
        /* Life-safety invariant: indoor exit button always overrides LOCKOUT. */
        if (cur == BJQ_LOCK_STATE_LOCKOUT && cmd->source != BJQ_UNLOCK_SRC_EXIT_BUTTON &&
            cmd->source != BJQ_UNLOCK_SRC_REMOTE_MQTT) {
            ESP_LOGW(TAG, "Unlock denied during LOCKOUT (src=%s)", bjq_unlock_source_name(cmd->source));
            return;
        }
        if (cur == BJQ_LOCK_STATE_FORCED_OPEN_ALARM && cmd->source != BJQ_UNLOCK_SRC_EXIT_BUTTON) {
            ESP_LOGW(TAG, "Unlock blocked during FORCED_OPEN_ALARM (src=%s)", bjq_unlock_source_name(cmd->source));
            return;
        }
        core_start_unlock(cmd->source, cmd->duration_ms, cmd->actor_id);
        break;

    case BJQ_LOCK_CMD_LOCK:
        if (cur == BJQ_LOCK_STATE_UNLOCKED || cur == BJQ_LOCK_STATE_UNLOCKING) {
            core_stop_all_timers();
            core_transition(BJQ_LOCK_STATE_LOCKED, cmd->source, cmd->actor_id);
        }
        break;

    case BJQ_LOCK_CMD_REPORT_INVALID_RFID:
        bjq_lock_core_notify_rfid_activity();
        (void)bjq_lock_hal_set_status_led(BJQ_LED_DENIED_RED);
        break;

    case BJQ_LOCK_CMD_ENTER_LOCKOUT:
        core_enter_lockout(cmd->source, cmd->duration_ms, cmd->actor_id);
        break;

    case BJQ_LOCK_CMD_CLEAR_ALARM:
        if (cur == BJQ_LOCK_STATE_FORCED_OPEN_ALARM && !s_door_open) {
            core_stop_all_timers();
            core_transition(BJQ_LOCK_STATE_LOCKED, cmd->source, cmd->actor_id);
        } else if (cur == BJQ_LOCK_STATE_LOCKOUT) {
            core_stop_all_timers();
            s_lockout_escalations = 0;
            core_transition(BJQ_LOCK_STATE_LOCKED, cmd->source, cmd->actor_id);
        }
        break;

    default:
        break;
    }
}

static void core_poll_ioexp_sensors(void)
{
    (void)bjq_lock_hal_ioexp_sync_inputs();

    bool door_open = false;
    bool doorbell = false;
    bool exit_btn = false;
    bool tamper = false;

    (void)bjq_lock_hal_get_door_open(&door_open);
    (void)bjq_lock_hal_get_doorbell_pressed(&doorbell);
    (void)bjq_lock_hal_get_exit_button_pressed(&exit_btn);
    (void)bjq_lock_hal_get_tamper_active(&tamper);

    int64_t now_us = esp_timer_get_time();

    if (doorbell && !s_doorbell_pressed) {
        bjq_lock_doorbell_evt_t evt = {.timestamp_us = now_us};
        core_post_event(BJQ_LOCK_EVENT_DOORBELL_PRESSED, &evt, sizeof(evt));
    }
    s_doorbell_pressed = doorbell;

    if (tamper != s_tamper_active) {
        s_tamper_active = tamper;
        bjq_lock_tamper_evt_t evt = {.active = tamper, .timestamp_us = now_us};
        core_post_event(BJQ_LOCK_EVENT_TAMPER_ALERT, &evt, sizeof(evt));
    }

    if (exit_btn && !s_exit_pressed) {
        core_start_unlock(BJQ_UNLOCK_SRC_EXIT_BUTTON, 0U, "exit_btn");
    }
    s_exit_pressed = exit_btn;

    if (door_open != s_door_open) {
        s_door_open = door_open;
        bjq_lock_door_evt_t evt = {.door_open = door_open, .timestamp_us = now_us};
        core_post_event(BJQ_LOCK_EVENT_DOOR_SENSOR_CHANGED, &evt, sizeof(evt));

        bjq_lock_state_t cur = bjq_lock_core_get_state();
        if (door_open) {
            (void)esp_timer_stop(s_settle_timer);
            if (cur == BJQ_LOCK_STATE_UNLOCKED || cur == BJQ_LOCK_STATE_UNLOCKING) {
                (void)esp_timer_stop(s_relock_timer);
                (void)esp_timer_start_once(s_ajar_timer, (uint64_t)s_cfg.ajar_alarm_ms * 1000ULL);
                core_transition(BJQ_LOCK_STATE_DOOR_OPEN, BJQ_UNLOCK_SRC_INTERNAL, "reed_open");
            } else if (cur == BJQ_LOCK_STATE_LOCKED || cur == BJQ_LOCK_STATE_LOCKOUT) {
                core_stop_all_timers();
                core_transition(BJQ_LOCK_STATE_FORCED_OPEN_ALARM, BJQ_UNLOCK_SRC_INTERNAL, "forced_open");
            }
        } else {
            (void)esp_timer_stop(s_ajar_timer);
            if (cur == BJQ_LOCK_STATE_DOOR_OPEN || cur == BJQ_LOCK_STATE_DOOR_AJAR_ALARM) {
                (void)esp_timer_start_once(s_settle_timer, (uint64_t)s_cfg.door_close_settle_ms * 1000ULL);
            }
        }
    }
}

static void lock_core_task(void *arg)
{
    (void)arg;
    (void)esp_task_wdt_add(NULL);
    ESP_LOGI(TAG, "lock_core_task started on Core %d (prio %d)", (int)xPortGetCoreID(), CONFIG_BJQ_LOCK_TASK_PRIORITY);

    while (s_running) {
        uint32_t notify_bits = 0;
        (void)xTaskNotifyWait(0U, UINT32_MAX, &notify_bits, pdMS_TO_TICKS(BJQ_CORE_POLL_PERIOD_MS));
        (void)esp_task_wdt_reset();

        if ((notify_bits & BJQ_CORE_EVT_STOP) != 0U || !s_running) {
            break;
        }

        if ((notify_bits & BJQ_CORE_EVT_IOEXP) != 0U || notify_bits == 0U) {
            core_poll_ioexp_sensors();
        }

        bjq_lock_cmd_t cmd;
        while (xQueueReceive(s_cmd_queue, &cmd, 0) == pdTRUE) {
            core_handle_cmd(&cmd);
        }

        bjq_lock_state_t cur = bjq_lock_core_get_state();

        if ((notify_bits & BJQ_CORE_EVT_AUTO_RELOCK) != 0U) {
            if ((cur == BJQ_LOCK_STATE_UNLOCKED || cur == BJQ_LOCK_STATE_UNLOCKING) && !s_door_open) {
                core_transition(BJQ_LOCK_STATE_LOCKED, BJQ_UNLOCK_SRC_INTERNAL, "auto_relock");
            }
        }

        if ((notify_bits & BJQ_CORE_EVT_AJAR_ALARM) != 0U) {
            if (cur == BJQ_LOCK_STATE_DOOR_OPEN && s_door_open) {
                core_transition(BJQ_LOCK_STATE_DOOR_AJAR_ALARM, BJQ_UNLOCK_SRC_INTERNAL, "door_ajar");
            }
        }

        if ((notify_bits & BJQ_CORE_EVT_DOOR_SETTLE) != 0U) {
            if ((cur == BJQ_LOCK_STATE_DOOR_OPEN || cur == BJQ_LOCK_STATE_DOOR_AJAR_ALARM) && !s_door_open) {
                core_transition(BJQ_LOCK_STATE_LOCKED, BJQ_UNLOCK_SRC_INTERNAL, "door_closed");
            }
        }

        if ((notify_bits & BJQ_CORE_EVT_LOCKOUT_END) != 0U) {
            if (cur == BJQ_LOCK_STATE_LOCKOUT) {
                core_transition(BJQ_LOCK_STATE_LOCKED, BJQ_UNLOCK_SRC_INTERNAL, "lockout_end");
            }
        }

        if ((notify_bits & BJQ_CORE_EVT_SOLENOID_WDT) != 0U) {
            if (cur == BJQ_LOCK_STATE_UNLOCKED || cur == BJQ_LOCK_STATE_UNLOCKING) {
                core_transition(BJQ_LOCK_STATE_LOCKED, BJQ_UNLOCK_SRC_INTERNAL, "solenoid_wdt");
            }
        }
    }

    core_stop_all_timers();
    (void)bjq_lock_hal_set_actuator(false);
    (void)esp_task_wdt_delete(NULL);
    s_lock_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t bjq_lock_core_init(const bjq_lock_core_config_t *config)
{
    if (s_initialized) {
        return ESP_OK;
    }

    s_cfg.auto_relock_ms =
        (config != NULL && config->auto_relock_ms != 0U) ? config->auto_relock_ms : CONFIG_BJQ_LOCK_AUTO_RELOCK_MS;
    s_cfg.ajar_alarm_ms =
        (config != NULL && config->ajar_alarm_ms != 0U) ? config->ajar_alarm_ms : CONFIG_BJQ_LOCK_AJAR_ALARM_MS;
    s_cfg.door_close_settle_ms = (config != NULL && config->door_close_settle_ms != 0U)
                                     ? config->door_close_settle_ms
                                     : CONFIG_BJQ_LOCK_DOOR_SETTLE_MS;
    s_cfg.ota_rfid_quiet_ms = (config != NULL && config->ota_rfid_quiet_ms != 0U) ? config->ota_rfid_quiet_ms
                                                                                  : CONFIG_BJQ_LOCK_OTA_RFID_QUIET_MS;

    s_cmd_queue = xQueueCreate(BJQ_CORE_CMD_QUEUE_LEN, sizeof(bjq_lock_cmd_t));
    s_state_mutex = xSemaphoreCreateMutex();
    if (s_cmd_queue == NULL || s_state_mutex == NULL) {
        goto fail;
    }

    const esp_timer_create_args_t relock_args = {
        .callback = core_relock_timer_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "core_relock",
    };
    const esp_timer_create_args_t ajar_args = {
        .callback = core_ajar_timer_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "core_ajar",
    };
    const esp_timer_create_args_t settle_args = {
        .callback = core_settle_timer_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "core_settle",
    };
    const esp_timer_create_args_t lockout_args = {
        .callback = core_lockout_timer_cb,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "core_lockout",
    };

    if (esp_timer_create(&relock_args, &s_relock_timer) != ESP_OK ||
        esp_timer_create(&ajar_args, &s_ajar_timer) != ESP_OK ||
        esp_timer_create(&settle_args, &s_settle_timer) != ESP_OK ||
        esp_timer_create(&lockout_args, &s_lockout_timer) != ESP_OK) {
        goto fail;
    }

    s_state = BJQ_LOCK_STATE_LOCKED;
    s_door_open = false;
    s_doorbell_pressed = false;
    s_exit_pressed = false;
    s_tamper_active = false;
    s_lockout_escalations = 0;
    s_last_rfid_activity_us = 0;

    (void)bjq_lock_hal_set_actuator(false);
    (void)bjq_lock_hal_register_ioexp_isr_cb(core_ioexp_isr_cb, NULL);
    (void)bjq_lock_hal_register_actuator_watchdog_cb(core_watchdog_cb, NULL);
    core_apply_state_led(s_state);

    s_initialized = true;
    return ESP_OK;

fail:
    if (s_relock_timer != NULL) {
        (void)esp_timer_delete(s_relock_timer);
        s_relock_timer = NULL;
    }
    if (s_ajar_timer != NULL) {
        (void)esp_timer_delete(s_ajar_timer);
        s_ajar_timer = NULL;
    }
    if (s_settle_timer != NULL) {
        (void)esp_timer_delete(s_settle_timer);
        s_settle_timer = NULL;
    }
    if (s_lockout_timer != NULL) {
        (void)esp_timer_delete(s_lockout_timer);
        s_lockout_timer = NULL;
    }
    if (s_cmd_queue != NULL) {
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
    }
    if (s_state_mutex != NULL) {
        vSemaphoreDelete(s_state_mutex);
        s_state_mutex = NULL;
    }
    return ESP_ERR_NO_MEM;
}

esp_err_t bjq_lock_core_start(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_running && s_lock_task != NULL) {
        return ESP_OK;
    }

    s_running = true;
    BaseType_t ok = xTaskCreatePinnedToCore(lock_core_task, "lock_core_task", CONFIG_BJQ_LOCK_TASK_STACK_SIZE, NULL,
                                            CONFIG_BJQ_LOCK_TASK_PRIORITY, &s_lock_task, 1);
    if (ok != pdPASS) {
        s_running = false;
        s_lock_task = NULL;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

esp_err_t bjq_lock_core_stop(void)
{
    if (!s_initialized) {
        return ESP_OK;
    }

    s_running = false;
    core_notify_task_bit(BJQ_CORE_EVT_STOP);

    for (int i = 0; i < 20 && s_lock_task != NULL; ++i) {
        vTaskDelay(pdMS_TO_TICKS(25));
    }

    core_stop_all_timers();
    (void)bjq_lock_hal_set_actuator(false);
    return ESP_OK;
}

esp_err_t bjq_lock_core_deinit(void)
{
    if (!s_initialized) {
        return ESP_OK;
    }

    (void)bjq_lock_core_stop();

    (void)bjq_lock_hal_register_ioexp_isr_cb(NULL, NULL);
    (void)bjq_lock_hal_register_actuator_watchdog_cb(NULL, NULL);

    if (s_relock_timer != NULL) {
        (void)esp_timer_delete(s_relock_timer);
        s_relock_timer = NULL;
    }
    if (s_ajar_timer != NULL) {
        (void)esp_timer_delete(s_ajar_timer);
        s_ajar_timer = NULL;
    }
    if (s_settle_timer != NULL) {
        (void)esp_timer_delete(s_settle_timer);
        s_settle_timer = NULL;
    }
    if (s_lockout_timer != NULL) {
        (void)esp_timer_delete(s_lockout_timer);
        s_lockout_timer = NULL;
    }
    if (s_cmd_queue != NULL) {
        vQueueDelete(s_cmd_queue);
        s_cmd_queue = NULL;
    }
    if (s_state_mutex != NULL) {
        vSemaphoreDelete(s_state_mutex);
        s_state_mutex = NULL;
    }

    s_state = BJQ_LOCK_STATE_LOCKED;
    s_door_open = false;
    s_doorbell_pressed = false;
    s_exit_pressed = false;
    s_tamper_active = false;
    s_lockout_escalations = 0;
    s_last_rfid_activity_us = 0;
    s_initialized = false;
    return ESP_OK;
}

esp_err_t bjq_lock_core_submit_cmd(const bjq_lock_cmd_t *cmd, uint32_t timeout_ms)
{
    if (cmd == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized || s_cmd_queue == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xQueueSend(s_cmd_queue, cmd, pdMS_TO_TICKS(timeout_ms)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    core_notify_task_bit(BJQ_CORE_EVT_CMD_READY);
    return ESP_OK;
}

bjq_lock_state_t bjq_lock_core_get_state(void)
{
    if (!s_initialized || s_state_mutex == NULL) {
        return BJQ_LOCK_STATE_LOCKED;
    }

    bjq_lock_state_t state = BJQ_LOCK_STATE_LOCKED;
    if (xSemaphoreTake(s_state_mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        state = s_state;
        xSemaphoreGive(s_state_mutex);
    }
    return state;
}

bool bjq_lock_core_is_door_open(void)
{
    return s_door_open;
}

bool bjq_lock_core_is_tamper_active(void)
{
    return s_tamper_active;
}

void bjq_lock_core_notify_rfid_activity(void)
{
    s_last_rfid_activity_us = esp_timer_get_time();
}

bool bjq_lock_core_is_safe_for_ota(void)
{
    if (!s_initialized || !s_running) {
        return false;
    }
    if (s_door_open || bjq_lock_core_get_state() != BJQ_LOCK_STATE_LOCKED) {
        return false;
    }
    if (s_last_rfid_activity_us == 0) {
        return true;
    }
    int64_t elapsed_us = esp_timer_get_time() - s_last_rfid_activity_us;
    return elapsed_us >= ((int64_t)s_cfg.ota_rfid_quiet_ms * 1000LL);
}

const char *bjq_lock_state_name(bjq_lock_state_t state)
{
    switch (state) {
    case BJQ_LOCK_STATE_LOCKED:
        return "LOCKED";
    case BJQ_LOCK_STATE_UNLOCKING:
        return "UNLOCKING";
    case BJQ_LOCK_STATE_UNLOCKED:
        return "UNLOCKED";
    case BJQ_LOCK_STATE_DOOR_OPEN:
        return "DOOR_OPEN";
    case BJQ_LOCK_STATE_DOOR_AJAR_ALARM:
        return "DOOR_AJAR_ALARM";
    case BJQ_LOCK_STATE_FORCED_OPEN_ALARM:
        return "FORCED_OPEN_ALARM";
    case BJQ_LOCK_STATE_LOCKOUT:
        return "LOCKOUT";
    default:
        return "UNKNOWN";
    }
}

const char *bjq_unlock_source_name(bjq_unlock_source_t source)
{
    switch (source) {
    case BJQ_UNLOCK_SRC_RFID:
        return "RFID";
    case BJQ_UNLOCK_SRC_REMOTE_MQTT:
        return "REMOTE_MQTT";
    case BJQ_UNLOCK_SRC_OFFLINE_BLE:
        return "OFFLINE_BLE";
    case BJQ_UNLOCK_SRC_EXIT_BUTTON:
        return "EXIT_BUTTON";
    case BJQ_UNLOCK_SRC_INTERNAL:
        return "INTERNAL";
    default:
        return "UNKNOWN";
    }
}
