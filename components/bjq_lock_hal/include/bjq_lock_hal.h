/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "sdkconfig.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_err.h"
#include "bjq_mfrc522.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bjq_lock_hal.h
 * @brief Board Hardware Abstraction Layer (HAL) and shared bus ownership for Bojaqu Smart Door-Lock (Rev A).
 */

/* Shared I2C0 bus pins and device addresses */
#define BJQ_HAL_I2C0_PORT I2C_NUM_0
#define BJQ_HAL_PIN_I2C0_SDA GPIO_NUM_1
#define BJQ_HAL_PIN_I2C0_SCL GPIO_NUM_7
#define BJQ_HAL_I2C0_FREQ_HZ 400000U
#define BJQ_HAL_I2C_ADDR_ES8311 0x18U
#define BJQ_HAL_I2C_ADDR_PCF8575 0x20U
#define BJQ_HAL_I2C_ADDR_OV5640 0x3CU

/* RFID SPI2 bus pins */
#define BJQ_HAL_SPI_HOST SPI2_HOST
#define BJQ_HAL_PIN_RFID_MISO GPIO_NUM_2
#define BJQ_HAL_PIN_RFID_MOSI GPIO_NUM_4
#define BJQ_HAL_PIN_RFID_SCLK GPIO_NUM_5
#define BJQ_HAL_PIN_RFID_CS GPIO_NUM_6

/* OV5640 DVP camera pins */
#define BJQ_HAL_PIN_CAM_VSYNC GPIO_NUM_8
#define BJQ_HAL_PIN_CAM_HREF GPIO_NUM_9
#define BJQ_HAL_PIN_CAM_D0 GPIO_NUM_10
#define BJQ_HAL_PIN_CAM_D1 GPIO_NUM_11
#define BJQ_HAL_PIN_CAM_D2 GPIO_NUM_12
#define BJQ_HAL_PIN_CAM_PCLK GPIO_NUM_13
#define BJQ_HAL_PIN_CAM_D3 GPIO_NUM_14
#define BJQ_HAL_PIN_CAM_XCLK GPIO_NUM_15
#define BJQ_HAL_PIN_CAM_D4 GPIO_NUM_16
#define BJQ_HAL_PIN_CAM_D5 GPIO_NUM_17
#define BJQ_HAL_PIN_CAM_D6 GPIO_NUM_18
#define BJQ_HAL_PIN_CAM_D7 GPIO_NUM_47

/* Dedicated lock actuator & PCF8575 interrupt GPIOs */
#define BJQ_HAL_PIN_LOCK_ACTUATOR GPIO_NUM_21
#define BJQ_HAL_PIN_IOEXP_INT GPIO_NUM_38

/* Full-duplex I2S0 audio pins */
#define BJQ_HAL_I2S_PORT I2S_NUM_0
#define BJQ_HAL_PIN_I2S0_MCLK GPIO_NUM_39
#define BJQ_HAL_PIN_I2S0_SCLK GPIO_NUM_40
#define BJQ_HAL_PIN_I2S0_LRCK GPIO_NUM_41
#define BJQ_HAL_PIN_I2S0_DOUT GPIO_NUM_42
#define BJQ_HAL_PIN_I2S0_DIN GPIO_NUM_48

/* PCF8575 port masks and bit assignments */
#define BJQ_PCF8575_OUTPUT_INIT_MASK 0x00FFU
#define BJQ_PCF8575_INPUT_MASK 0xFF00U

#define BJQ_IOEXP_BIT_AUDIO_PA_EN_N 0U
#define BJQ_IOEXP_BIT_CAM_PWDN 1U
#define BJQ_IOEXP_BIT_CAM_RST_N 2U
#define BJQ_IOEXP_BIT_RFID_RST_N 3U
#define BJQ_IOEXP_BIT_LED_R_N 4U
#define BJQ_IOEXP_BIT_LED_G_N 5U
#define BJQ_IOEXP_BIT_LED_B_N 6U
#define BJQ_IOEXP_BIT_CAM_FLASH_LED_N 7U

#define BJQ_IOEXP_BIT_DOOR_REED_SW 8U
#define BJQ_IOEXP_BIT_BTN_DOORBELL 9U
#define BJQ_IOEXP_BIT_BTN_EXIT 10U
#define BJQ_IOEXP_BIT_TAMPER_SW 11U
#define BJQ_IOEXP_BIT_RFID_IRQ_N 12U

/**
 * @brief ISR-context callback invoked when PCF8575 IOEXP_INT (GPIO38) triggers a falling edge.
 *
 * @note Runs in ISR context. Implementations must only notify a task (never execute I2C).
 *
 * @param[in] user_ctx User pointer passed to bjq_lock_hal_register_ioexp_isr_cb().
 */
typedef void (*bjq_hal_ioexp_isr_cb_t)(void *user_ctx);

/**
 * @brief Callback invoked if the 15 s solenoid energization watchdog clamps GPIO21 LOW.
 *
 * @param[in] user_ctx User pointer passed to bjq_lock_hal_register_actuator_watchdog_cb().
 */
typedef void (*bjq_hal_watchdog_cb_t)(void *user_ctx);

/**
 * @brief Status LED color/state patterns driven via PCF8575 P04..P06.
 */
typedef enum {
    BJQ_LED_OFF = 0,
    BJQ_LED_IDLE_GREEN,
    BJQ_LED_UNLOCKED_GREEN,
    BJQ_LED_DENIED_RED,
    BJQ_LED_ALARM_RED_BLINK,
    BJQ_LED_BLE_PROV_BLUE,
    BJQ_LED_OTA_BLUE,
} bjq_hal_status_led_t;

/**
 * @brief Initialize board-level safety GPIOs, shared I2C0 bus, PCF8575 routing, and SPI2 MFRC522.
 *
 * Forces GPIO21 (LOCK_ACTUATOR_EN) LOW before configuring outputs and installs the 15 s
 * continuous solenoid energization watchdog timer.
 *
 * @return
 *      - ESP_OK on success
 *      - Error code from underlying ESP-IDF drivers on unrecoverable bus failure
 */
esp_err_t bjq_lock_hal_init(void);

/**
 * @brief Deinitialize HAL-owned resources and ensure GPIO21 is forced LOW.
 *
 * @return ESP_OK on success or error code on failure.
 */
esp_err_t bjq_lock_hal_deinit(void);

/**
 * @brief Control the 12 V electric strike actuator on GPIO21.
 *
 * Setting @p unlock to true drives GPIO21 HIGH and starts the 15 s max energization watchdog.
 * Setting @p unlock to false stops the watchdog and drives GPIO21 LOW immediately.
 *
 * @param[in] unlock True to energize (unlock), false to de-energize (lock).
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if HAL is not initialized.
 */
esp_err_t bjq_lock_hal_set_actuator(bool unlock);

/**
 * @brief Return whether GPIO21 lock actuator is currently energized.
 *
 * @return True if unlocked/energized, false if de-energized.
 */
bool bjq_lock_hal_is_actuator_energized(void);

/**
 * @brief Register a callback notified when the solenoid safety watchdog clamps GPIO21 LOW.
 *
 * @param[in] cb       Callback function, or NULL to clear.
 * @param[in] user_ctx Context pointer passed to @p cb.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_register_actuator_watchdog_cb(bjq_hal_watchdog_cb_t cb, void *user_ctx);

/**
 * @brief Retrieve the shared I2C_NUM_0 master bus handle initialized by the HAL.
 *
 * @param[out] out_bus Destination pointer receiving the bus handle. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_bus is NULL,
 *         ESP_ERR_INVALID_STATE if HAL is not initialized.
 */
esp_err_t bjq_lock_hal_get_i2c_bus(i2c_master_bus_handle_t *out_bus);

/**
 * @brief Retrieve the initialized MFRC522 driver handle, or NULL if absent/uninitialized.
 *
 * @return Handle to bjq_mfrc522 instance, or NULL.
 */
bjq_mfrc522_handle_t bjq_lock_hal_get_rfid_handle(void);

/**
 * @brief Populate standard I2S0 GPIO pin assignments for ES8311 full-duplex audio.
 *
 * @param[out] out_gpio_cfg Destination I2S GPIO config struct. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_gpio_cfg is NULL.
 */
esp_err_t bjq_lock_hal_get_i2s_pins(i2s_std_gpio_config_t *out_gpio_cfg);

/**
 * @brief Allocate and initialize full-duplex I2S_NUM_0 standard Philips channels.
 *
 * @param[in]  sample_rate_hz Sample rate in Hz (0 defaults to 16000 Hz).
 * @param[out] out_tx_chan    Optional destination for TX channel handle.
 * @param[out] out_rx_chan    Optional destination for RX channel handle.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if both output pointers are NULL,
 *         or ESP-IDF I2S driver error code.
 */
esp_err_t bjq_lock_hal_init_i2s_full_duplex(uint32_t sample_rate_hz, i2s_chan_handle_t *out_tx_chan,
                                            i2s_chan_handle_t *out_rx_chan);

/**
 * @brief Check whether a PCF8575 expander responded on I2C0 address 0x20 during init.
 *
 * @return True if hardware PCF8575 is present, false if running in stubbed fallback mode.
 */
bool bjq_lock_hal_is_ioexp_present(void);

/**
 * @brief Register an ISR-safe callback for GPIO38 (IOEXP_INT) falling-edge interrupts.
 *
 * @param[in] cb       ISR callback, or NULL to clear.
 * @param[in] user_ctx Context pointer passed to @p cb.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_register_ioexp_isr_cb(bjq_hal_ioexp_isr_cb_t cb, void *user_ctx);

/**
 * @brief Read PCF8575 inputs over I2C0 in task context and refresh cached sensor states.
 *
 * Clears the PCF8575 hardware INT line when hardware is present; returns ESP_OK with
 * fail-safe idle input states in stubbed mode.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if HAL is not initialized, or I2C error.
 */
esp_err_t bjq_lock_hal_ioexp_sync_inputs(void);

/**
 * @brief Inspect the PCF8575 output shadow register and input mask invariant.
 *
 * @param[out] out_output_shadow Optional pointer receiving current 16-bit shadow value.
 * @param[out] out_input_mask    Optional pointer receiving 0xFF00 input mask.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_get_ioexp_shadow(uint16_t *out_output_shadow, uint16_t *out_input_mask);

/**
 * @brief Enable or mute the NS4150B speaker amplifier via PCF8575 P00 (AUDIO_PA_EN_N).
 *
 * @param[in] enable True to unmute (P00 LOW), false to mute (P00 HIGH).
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_set_audio_pa_enable(bool enable);

/**
 * @brief Power up or power down the OV5640 camera via PCF8575 P01 (CAM_PWDN).
 *
 * @param[in] power_on True to enable camera (P01 LOW), false to power down (P01 HIGH).
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_set_camera_power(bool power_on);

/**
 * @brief Pulse OV5640 reset line (PCF8575 P02 CAM_RST_N) LOW for at least @p low_ms.
 *
 * @param[in] low_ms Duration in milliseconds to hold reset LOW (0 defaults to 15 ms).
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_pulse_camera_reset(uint32_t low_ms);

/**
 * @brief Pulse MFRC522 reset line (PCF8575 P03 RFID_RST_N) LOW for @p low_ms.
 *
 * @param[in] low_ms Duration in milliseconds to hold reset LOW (0 defaults to 10 ms).
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_pulse_rfid_reset(uint32_t low_ms);

/**
 * @brief Update RGB status LEDs on PCF8575 P04..P06.
 *
 * @param[in] pattern Desired LED state pattern.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_set_status_led(bjq_hal_status_led_t pattern);

/**
 * @brief Enable or disable the camera low-light fill LED via PCF8575 P07 (CAM_FLASH_LED_N).
 *
 * @param[in] enable True to turn LED ON (P07 LOW), false to turn OFF (P07 HIGH).
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_lock_hal_set_camera_flash(bool enable);

/**
 * @brief Read cached door reed switch state (PCF8575 P10 DOOR_REED_SW, active-LOW closed).
 *
 * @param[out] out_open Set to true if door is open, false if closed. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_open is NULL.
 */
esp_err_t bjq_lock_hal_get_door_open(bool *out_open);

/**
 * @brief Read cached doorbell button state (PCF8575 P11 BTN_DOORBELL, active-LOW).
 *
 * @param[out] out_pressed Set to true if pressed, false otherwise. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_pressed is NULL.
 */
esp_err_t bjq_lock_hal_get_doorbell_pressed(bool *out_pressed);

/**
 * @brief Read cached indoor exit button state (PCF8575 P12 BTN_EXIT, active-LOW).
 *
 * @param[out] out_pressed Set to true if pressed, false otherwise. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_pressed is NULL.
 */
esp_err_t bjq_lock_hal_get_exit_button_pressed(bool *out_pressed);

/**
 * @brief Read cached tamper switch state (PCF8575 P13 TAMPER_SW, active-HIGH NC).
 *
 * @param[out] out_tamper Set to true if enclosure tamper is active, false if closed. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_tamper is NULL.
 */
esp_err_t bjq_lock_hal_get_tamper_active(bool *out_tamper);

#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
/**
 * @brief Inject simulated PCF8575 Port 1 sensor levels and fire the registered IOEXP ISR callback (TEST ONLY).
 *
 * Only operates when no physical PCF8575 hardware is attached (`!bjq_lock_hal_is_ioexp_present()`).
 *
 * @param[in] door_open        Simulated door reed state (true = open, false = closed).
 * @param[in] doorbell_pressed Simulated doorbell button state (true = pressed).
 * @param[in] exit_pressed     Simulated indoor exit button state (true = pressed).
 * @param[in] tamper_active    Simulated enclosure tamper switch state (true = open/tampered).
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if HAL is not initialized or real PCF8575 is present.
 */
esp_err_t bjq_lock_hal_test_set_inputs(bool door_open, bool doorbell_pressed, bool exit_pressed, bool tamper_active);

/**
 * @brief Override the HAL solenoid watchdog timeout for unit tests while still enforcing the 15 s hard cap (TEST ONLY).
 *
 * Pass 0 to restore CONFIG_BJQ_HAL_SOLENOID_MAX_ON_MS. Any value above 15000 ms is clamped to 15000 ms.
 *
 * @param[in] max_ms Desired test watchdog timeout in milliseconds (0 resets to Kconfig default).
 *
 * @return Effective watchdog timeout in milliseconds after applying the 15000 ms hard ceiling.
 */
uint32_t bjq_lock_hal_test_set_solenoid_max_ms(uint32_t max_ms);

/**
 * @brief Query the currently effective HAL solenoid watchdog timeout in milliseconds (TEST ONLY).
 *
 * @return Active watchdog clamp duration in milliseconds (always <= 15000 ms).
 */
uint32_t bjq_lock_hal_test_get_solenoid_max_ms(void);
#endif

#ifdef __cplusplus
}
#endif
