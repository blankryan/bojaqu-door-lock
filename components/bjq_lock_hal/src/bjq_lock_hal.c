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
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "driver/gpio.h"
#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/spi_master.h"
#include "esp_attr.h"
#include "esp_err.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "bjq_lock_hal.h"
#include "bjq_pcf8575.h"

#if defined(CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS) && defined(CONFIG_SECURE_BOOT)
#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS && CONFIG_SECURE_BOOT
#error "CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS must be disabled in production Secure Boot builds"
#endif
#endif

static const char *TAG = "bjq_lock_hal";

#define BJQ_HAL_SOLENOID_HARD_MAX_MS 15000U
#define BJQ_IOEXP_IDLE_INPUTS 0xF600U

static bool s_initialized = false;
static bool s_actuator_energized = false;
static esp_timer_handle_t s_solenoid_wdt_timer = NULL;
static bjq_hal_watchdog_cb_t s_wdt_cb = NULL;
static void *s_wdt_ctx = NULL;

static i2c_master_bus_handle_t s_i2c_bus = NULL;
static bjq_pcf8575_handle_t s_ioexp_handle = NULL;
static bool s_ioexp_present = false;
static SemaphoreHandle_t s_ioexp_mutex = NULL;
static uint16_t s_ioexp_out_shadow = (uint16_t)(BJQ_PCF8575_OUTPUT_INIT_MASK | BJQ_PCF8575_INPUT_MASK);
static uint16_t s_ioexp_in_state = BJQ_IOEXP_IDLE_INPUTS;

static bjq_hal_ioexp_isr_cb_t s_ioexp_isr_cb = NULL;
static void *s_ioexp_isr_ctx = NULL;

static bjq_mfrc522_handle_t s_rfid_handle = NULL;
static bool s_spi_bus_initialized = false;
#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
static uint32_t s_test_solenoid_max_ms = 0U;
#endif

static void IRAM_ATTR hal_pcf8575_isr_handler(bjq_pcf8575_handle_t handle, void *user_ctx)
{
    (void)handle;
    (void)user_ctx;
    if (s_ioexp_isr_cb != NULL) {
        s_ioexp_isr_cb(s_ioexp_isr_ctx);
    }
}

static esp_err_t hal_rfid_hw_reset_cb(bool assert_reset, void *user_ctx)
{
    (void)user_ctx;
    if (!s_ioexp_present || s_ioexp_handle == NULL) {
        return ESP_OK;
    }
    /* RFID_RST_N on PCF8575 P03 is active-LOW: assert_reset=true drives LOW. */
    return bjq_pcf8575_write_pin(s_ioexp_handle, BJQ_IOEXP_BIT_RFID_RST_N, !assert_reset);
}

static void hal_solenoid_wdt_cb(void *arg)
{
    (void)arg;
    (void)gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
    s_actuator_energized = false;
    ESP_LOGW(TAG, "Solenoid 15 s safety watchdog clamped GPIO21 LOW");
    if (s_wdt_cb != NULL) {
        s_wdt_cb(s_wdt_ctx);
    }
}

static uint32_t hal_get_solenoid_max_ms(void)
{
    uint32_t max_ms = CONFIG_BJQ_HAL_SOLENOID_MAX_ON_MS;
#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
    if (s_test_solenoid_max_ms > 0U) {
        max_ms = s_test_solenoid_max_ms;
    }
#endif
    if (max_ms > BJQ_HAL_SOLENOID_HARD_MAX_MS) {
        max_ms = BJQ_HAL_SOLENOID_HARD_MAX_MS;
    }
    return max_ms;
}

static esp_err_t hal_ioexp_set_bit(uint8_t bit, bool level)
{
    if (!s_initialized || s_ioexp_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (bit >= 8U) {
        return ESP_ERR_INVALID_ARG;
    }

    if (s_ioexp_present && s_ioexp_handle != NULL) {
        esp_err_t err = bjq_pcf8575_write_pin(s_ioexp_handle, bit, level);
        if (err == ESP_OK) {
            (void)bjq_pcf8575_get_shadow(s_ioexp_handle, &s_ioexp_out_shadow, NULL);
        }
        return err;
    }

    if (xSemaphoreTake(s_ioexp_mutex, pdMS_TO_TICKS(CONFIG_BJQ_HAL_I2C_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    uint16_t mask = (uint16_t)(1U << bit);
    if (level) {
        s_ioexp_out_shadow |= mask;
    } else {
        s_ioexp_out_shadow &= (uint16_t)(~mask);
    }
    s_ioexp_out_shadow |= BJQ_PCF8575_INPUT_MASK;

    xSemaphoreGive(s_ioexp_mutex);
    return ESP_OK;
}

static esp_err_t hal_ioexp_write_masked(uint16_t mask, uint16_t value)
{
    if (!s_initialized || s_ioexp_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t safe_mask = (uint16_t)(mask & (~BJQ_PCF8575_INPUT_MASK));
    if (s_ioexp_present && s_ioexp_handle != NULL) {
        esp_err_t err = bjq_pcf8575_write_masked(s_ioexp_handle, safe_mask, value);
        if (err == ESP_OK) {
            (void)bjq_pcf8575_get_shadow(s_ioexp_handle, &s_ioexp_out_shadow, NULL);
        }
        return err;
    }

    if (xSemaphoreTake(s_ioexp_mutex, pdMS_TO_TICKS(CONFIG_BJQ_HAL_I2C_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_ioexp_out_shadow =
        (uint16_t)(((s_ioexp_out_shadow & (~safe_mask)) | (value & safe_mask)) | BJQ_PCF8575_INPUT_MASK);
    xSemaphoreGive(s_ioexp_mutex);
    return ESP_OK;
}

static esp_err_t hal_init_actuator(void)
{
    /* Force output latch LOW before enabling GPIO21 output driver. */
    (void)gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
    gpio_config_t lock_cfg = {
        .pin_bit_mask = (1ULL << BJQ_HAL_PIN_LOCK_ACTUATOR),
        .mode = GPIO_MODE_OUTPUT,
        .pull_up_en = GPIO_PULLUP_DISABLE,
        .pull_down_en = GPIO_PULLDOWN_ENABLE,
        .intr_type = GPIO_INTR_DISABLE,
    };
    esp_err_t err = gpio_config(&lock_cfg);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
    if (err != ESP_OK) {
        return err;
    }
    s_actuator_energized = false;

    const esp_timer_create_args_t wdt_args = {
        .callback = hal_solenoid_wdt_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "hal_sol_wdt",
        .skip_unhandled_events = false,
    };
    return esp_timer_create(&wdt_args, &s_solenoid_wdt_timer);
}

static esp_err_t hal_init_i2c_and_ioexp(void)
{
    s_ioexp_mutex = xSemaphoreCreateMutex();
    if (s_ioexp_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    s_ioexp_out_shadow = (uint16_t)(BJQ_PCF8575_OUTPUT_INIT_MASK | BJQ_PCF8575_INPUT_MASK);
    s_ioexp_in_state = BJQ_IOEXP_IDLE_INPUTS;

    i2c_master_bus_config_t bus_cfg = {
        .i2c_port = BJQ_HAL_I2C0_PORT,
        .sda_io_num = BJQ_HAL_PIN_I2C0_SDA,
        .scl_io_num = BJQ_HAL_PIN_I2C0_SCL,
        .clk_source = I2C_CLK_SRC_DEFAULT,
        .glitch_ignore_cnt = 7,
        .intr_priority = 0,
        .trans_queue_depth = 0,
        .flags =
            {
                .enable_internal_pullup = true,
            },
    };

    esp_err_t err = i2c_new_master_bus(&bus_cfg, &s_i2c_bus);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "i2c_new_master_bus failed: %s", esp_err_to_name(err));
        return err;
    }

    bjq_pcf8575_config_t ioexp_cfg = {
        .i2c_bus = s_i2c_bus,
        .dev_addr = BJQ_HAL_I2C_ADDR_PCF8575,
        .scl_speed_hz = CONFIG_BJQ_HAL_I2C_FREQ_HZ,
        .timeout_ms = CONFIG_BJQ_HAL_I2C_TIMEOUT_MS,
        .input_mask = BJQ_PCF8575_INPUT_MASK,
        .initial_output_mask = BJQ_PCF8575_OUTPUT_INIT_MASK,
        .int_io_num = BJQ_HAL_PIN_IOEXP_INT,
        .int_pullup_enable = true,
        .int_cb = hal_pcf8575_isr_handler,
        .int_user_ctx = NULL,
    };

    err = bjq_pcf8575_init(&ioexp_cfg, &s_ioexp_handle);
    if (err == ESP_OK) {
        s_ioexp_present = true;
        (void)bjq_pcf8575_get_shadow(s_ioexp_handle, &s_ioexp_out_shadow, NULL);
        esp_err_t read_err = bjq_pcf8575_read_port(s_ioexp_handle, &s_ioexp_in_state);
        if (read_err != ESP_OK) {
            ESP_LOGW(TAG, "Initial PCF8575 port read failed (%s); keeping fail-safe idle inputs",
                     esp_err_to_name(read_err));
            s_ioexp_in_state = BJQ_IOEXP_IDLE_INPUTS;
        }
        ESP_LOGI(TAG, "PCF8575 initialized via bjq_pcf8575 at 0x%02X (INT=GPIO%d, port=0x%04X)",
                 BJQ_HAL_I2C_ADDR_PCF8575, (int)BJQ_HAL_PIN_IOEXP_INT, s_ioexp_in_state);
    } else {
        s_ioexp_handle = NULL;
        s_ioexp_present = false;
        ESP_LOGW(TAG, "PCF8575 not detected at 0x%02X (%s); using fail-safe stubbed I/O", BJQ_HAL_I2C_ADDR_PCF8575,
                 esp_err_to_name(err));
    }

    return ESP_OK;
}

static esp_err_t hal_init_spi_and_rfid(void)
{
    spi_bus_config_t bus_cfg = {
        .mosi_io_num = BJQ_HAL_PIN_RFID_MOSI,
        .miso_io_num = BJQ_HAL_PIN_RFID_MISO,
        .sclk_io_num = BJQ_HAL_PIN_RFID_SCLK,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
    };

    esp_err_t err = spi_bus_initialize(BJQ_HAL_SPI_HOST, &bus_cfg, SPI_DMA_CH_AUTO);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "spi_bus_initialize(SPI2_HOST) failed: %s", esp_err_to_name(err));
        return err;
    }
    s_spi_bus_initialized = true;

    bjq_mfrc522_config_t rfid_cfg = {
        .spi_host = BJQ_HAL_SPI_HOST,
        .cs_io_num = BJQ_HAL_PIN_RFID_CS,
        .rst_io_num = GPIO_NUM_NC,
        .spi_clock_hz = CONFIG_BJQ_HAL_RFID_SPI_CLOCK_HZ,
        .timeout_ms = 0,
        .hw_reset_cb = (s_ioexp_present && s_ioexp_handle != NULL) ? hal_rfid_hw_reset_cb : NULL,
        .hw_reset_user_ctx = NULL,
    };

    err = bjq_mfrc522_init(&rfid_cfg, &s_rfid_handle);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "bjq_mfrc522_init failed (%s); continuing without RFID handle", esp_err_to_name(err));
        s_rfid_handle = NULL;
        return ESP_OK;
    }

    uint8_t version = 0;
    if (bjq_mfrc522_read_version(s_rfid_handle, &version) == ESP_OK) {
        ESP_LOGI(TAG, "MFRC522 initialized on SPI2_HOST (VersionReg=0x%02X, hw_rst=%s)", version,
                 (rfid_cfg.hw_reset_cb != NULL) ? "PCF8575" : "soft");
    }
    return ESP_OK;
}

esp_err_t bjq_lock_hal_init(void)
{
    if (s_initialized) {
        return ESP_OK;
    }

    esp_err_t err = hal_init_actuator();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "Actuator init failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = hal_init_i2c_and_ioexp();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2C/IOEXP init failed: %s", esp_err_to_name(err));
        goto fail;
    }

    err = hal_init_spi_and_rfid();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "SPI/RFID init failed: %s", esp_err_to_name(err));
        goto fail;
    }

    s_initialized = true;
    ESP_LOGI(TAG, "HAL ready (GPIO21=LOW, I2C0=%dHz, PCF8575=%s, SPI2=%dHz)", CONFIG_BJQ_HAL_I2C_FREQ_HZ,
             s_ioexp_present ? "online" : "stub", CONFIG_BJQ_HAL_RFID_SPI_CLOCK_HZ);
    return ESP_OK;

fail:
    (void)bjq_lock_hal_deinit();
    return err;
}

esp_err_t bjq_lock_hal_deinit(void)
{
    (void)gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
    s_actuator_energized = false;

    if (s_solenoid_wdt_timer != NULL) {
        (void)esp_timer_stop(s_solenoid_wdt_timer);
        (void)esp_timer_delete(s_solenoid_wdt_timer);
        s_solenoid_wdt_timer = NULL;
    }

    if (s_rfid_handle != NULL) {
        (void)bjq_mfrc522_deinit(s_rfid_handle);
        s_rfid_handle = NULL;
    }

    if (s_spi_bus_initialized) {
        (void)spi_bus_free(BJQ_HAL_SPI_HOST);
        s_spi_bus_initialized = false;
    }

    if (s_ioexp_handle != NULL) {
        (void)bjq_pcf8575_deinit(s_ioexp_handle);
        s_ioexp_handle = NULL;
    }

    if (s_i2c_bus != NULL) {
        (void)i2c_del_master_bus(s_i2c_bus);
        s_i2c_bus = NULL;
    }

    if (s_ioexp_mutex != NULL) {
        vSemaphoreDelete(s_ioexp_mutex);
        s_ioexp_mutex = NULL;
    }

    s_ioexp_present = false;
    s_initialized = false;
    return ESP_OK;
}

esp_err_t bjq_lock_hal_set_actuator(bool unlock)
{
    if (!s_initialized || s_solenoid_wdt_timer == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    if (unlock) {
        (void)esp_timer_stop(s_solenoid_wdt_timer);
        esp_err_t err = gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 1);
        if (err != ESP_OK) {
            (void)gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
            s_actuator_energized = false;
            return err;
        }
        s_actuator_energized = true;
        uint64_t timeout_us = (uint64_t)hal_get_solenoid_max_ms() * 1000ULL;
        err = esp_timer_start_once(s_solenoid_wdt_timer, timeout_us);
        if (err != ESP_OK) {
            (void)gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
            s_actuator_energized = false;
            return err;
        }
        return ESP_OK;
    }

    (void)esp_timer_stop(s_solenoid_wdt_timer);
    s_actuator_energized = false;
    return gpio_set_level(BJQ_HAL_PIN_LOCK_ACTUATOR, 0);
}

bool bjq_lock_hal_is_actuator_energized(void)
{
    return s_actuator_energized;
}

esp_err_t bjq_lock_hal_register_actuator_watchdog_cb(bjq_hal_watchdog_cb_t cb, void *user_ctx)
{
    s_wdt_cb = cb;
    s_wdt_ctx = user_ctx;
    return ESP_OK;
}

esp_err_t bjq_lock_hal_get_i2c_bus(i2c_master_bus_handle_t *out_bus)
{
    if (out_bus == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_initialized || s_i2c_bus == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    *out_bus = s_i2c_bus;
    return ESP_OK;
}

bjq_mfrc522_handle_t bjq_lock_hal_get_rfid_handle(void)
{
    return s_rfid_handle;
}

esp_err_t bjq_lock_hal_get_i2s_pins(i2s_std_gpio_config_t *out_gpio_cfg)
{
    if (out_gpio_cfg == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    *out_gpio_cfg = (i2s_std_gpio_config_t){
        .mclk = BJQ_HAL_PIN_I2S0_MCLK,
        .bclk = BJQ_HAL_PIN_I2S0_SCLK,
        .ws = BJQ_HAL_PIN_I2S0_LRCK,
        .dout = BJQ_HAL_PIN_I2S0_DOUT,
        .din = BJQ_HAL_PIN_I2S0_DIN,
        .invert_flags =
            {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
    };
    return ESP_OK;
}

esp_err_t bjq_lock_hal_init_i2s_full_duplex(uint32_t sample_rate_hz, i2s_chan_handle_t *out_tx_chan,
                                            i2s_chan_handle_t *out_rx_chan)
{
    if (out_tx_chan == NULL && out_rx_chan == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    uint32_t rate = (sample_rate_hz == 0U) ? 16000U : sample_rate_hz;
    i2s_chan_config_t chan_cfg = I2S_CHANNEL_DEFAULT_CONFIG(BJQ_HAL_I2S_PORT, I2S_ROLE_MASTER);

    i2s_chan_handle_t tx_handle = NULL;
    i2s_chan_handle_t rx_handle = NULL;
    esp_err_t err = i2s_new_channel(&chan_cfg, (out_tx_chan != NULL) ? &tx_handle : NULL,
                                    (out_rx_chan != NULL) ? &rx_handle : NULL);
    if (err != ESP_OK) {
        return err;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(rate),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
    };
    (void)bjq_lock_hal_get_i2s_pins(&std_cfg.gpio_cfg);

    if (tx_handle != NULL) {
        err = i2s_channel_init_std_mode(tx_handle, &std_cfg);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    if (rx_handle != NULL) {
        err = i2s_channel_init_std_mode(rx_handle, &std_cfg);
        if (err != ESP_OK) {
            goto fail;
        }
    }

    if (out_tx_chan != NULL) {
        *out_tx_chan = tx_handle;
    }
    if (out_rx_chan != NULL) {
        *out_rx_chan = rx_handle;
    }
    return ESP_OK;

fail:
    if (tx_handle != NULL) {
        (void)i2s_del_channel(tx_handle);
    }
    if (rx_handle != NULL) {
        (void)i2s_del_channel(rx_handle);
    }
    return err;
}

bool bjq_lock_hal_is_ioexp_present(void)
{
    return s_ioexp_present;
}

esp_err_t bjq_lock_hal_register_ioexp_isr_cb(bjq_hal_ioexp_isr_cb_t cb, void *user_ctx)
{
    s_ioexp_isr_cb = cb;
    s_ioexp_isr_ctx = user_ctx;
    return ESP_OK;
}

esp_err_t bjq_lock_hal_ioexp_sync_inputs(void)
{
    if (!s_initialized || s_ioexp_mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (!s_ioexp_present || s_ioexp_handle == NULL) {
        return ESP_OK;
    }

    uint16_t port_val = 0U;
    esp_err_t err = bjq_pcf8575_read_port(s_ioexp_handle, &port_val);
    if (err == ESP_OK) {
        if (xSemaphoreTake(s_ioexp_mutex, pdMS_TO_TICKS(CONFIG_BJQ_HAL_I2C_TIMEOUT_MS)) == pdTRUE) {
            s_ioexp_in_state = port_val;
            xSemaphoreGive(s_ioexp_mutex);
        }
    }
    return err;
}

esp_err_t bjq_lock_hal_get_ioexp_shadow(uint16_t *out_output_shadow, uint16_t *out_input_mask)
{
    if (s_ioexp_present && s_ioexp_handle != NULL && (out_output_shadow != NULL || out_input_mask != NULL)) {
        return bjq_pcf8575_get_shadow(s_ioexp_handle, out_output_shadow, out_input_mask);
    }

    if (out_output_shadow != NULL) {
        *out_output_shadow = s_ioexp_out_shadow;
    }
    if (out_input_mask != NULL) {
        *out_input_mask = BJQ_PCF8575_INPUT_MASK;
    }
    return ESP_OK;
}

esp_err_t bjq_lock_hal_set_audio_pa_enable(bool enable)
{
    /* Active-LOW: 0 = unmuted, 1 = muted. */
    return hal_ioexp_set_bit(BJQ_IOEXP_BIT_AUDIO_PA_EN_N, !enable);
}

esp_err_t bjq_lock_hal_set_camera_power(bool power_on)
{
    /* Active-HIGH PWDN: 0 = powered on, 1 = powered down. */
    return hal_ioexp_set_bit(BJQ_IOEXP_BIT_CAM_PWDN, !power_on);
}

esp_err_t bjq_lock_hal_pulse_camera_reset(uint32_t low_ms)
{
    uint32_t delay_ms = (low_ms == 0U) ? 15U : low_ms;
    esp_err_t err = hal_ioexp_set_bit(BJQ_IOEXP_BIT_CAM_RST_N, false);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    return hal_ioexp_set_bit(BJQ_IOEXP_BIT_CAM_RST_N, true);
}

esp_err_t bjq_lock_hal_pulse_rfid_reset(uint32_t low_ms)
{
    uint32_t delay_ms = (low_ms == 0U) ? 10U : low_ms;
    esp_err_t err = hal_ioexp_set_bit(BJQ_IOEXP_BIT_RFID_RST_N, false);
    if (err != ESP_OK) {
        return err;
    }
    vTaskDelay(pdMS_TO_TICKS(delay_ms));
    return hal_ioexp_set_bit(BJQ_IOEXP_BIT_RFID_RST_N, true);
}

esp_err_t bjq_lock_hal_set_status_led(bjq_hal_status_led_t pattern)
{
    const uint16_t led_mask =
        (uint16_t)((1U << BJQ_IOEXP_BIT_LED_R_N) | (1U << BJQ_IOEXP_BIT_LED_G_N) | (1U << BJQ_IOEXP_BIT_LED_B_N));
    uint16_t led_val = led_mask; /* Active-LOW: all 1s = OFF. */

    switch (pattern) {
    case BJQ_LED_IDLE_GREEN:
    case BJQ_LED_UNLOCKED_GREEN:
        led_val = (uint16_t)(led_mask & (~(1U << BJQ_IOEXP_BIT_LED_G_N)));
        break;
    case BJQ_LED_DENIED_RED:
    case BJQ_LED_ALARM_RED_BLINK:
        led_val = (uint16_t)(led_mask & (~(1U << BJQ_IOEXP_BIT_LED_R_N)));
        break;
    case BJQ_LED_BLE_PROV_BLUE:
    case BJQ_LED_OTA_BLUE:
        led_val = (uint16_t)(led_mask & (~(1U << BJQ_IOEXP_BIT_LED_B_N)));
        break;
    case BJQ_LED_OFF:
    default:
        break;
    }
    return hal_ioexp_write_masked(led_mask, led_val);
}

esp_err_t bjq_lock_hal_set_camera_flash(bool enable)
{
    /* Active-LOW: 0 = flash ON, 1 = flash OFF. */
    return hal_ioexp_set_bit(BJQ_IOEXP_BIT_CAM_FLASH_LED_N, !enable);
}

esp_err_t bjq_lock_hal_get_door_open(bool *out_open)
{
    if (out_open == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* DOOR_REED_SW is active-LOW when closed, HIGH when open. */
    *out_open = ((s_ioexp_in_state & (1U << BJQ_IOEXP_BIT_DOOR_REED_SW)) != 0U);
    return ESP_OK;
}

esp_err_t bjq_lock_hal_get_doorbell_pressed(bool *out_pressed)
{
    if (out_pressed == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* BTN_DOORBELL is active-LOW when pressed. */
    *out_pressed = ((s_ioexp_in_state & (1U << BJQ_IOEXP_BIT_BTN_DOORBELL)) == 0U);
    return ESP_OK;
}

esp_err_t bjq_lock_hal_get_exit_button_pressed(bool *out_pressed)
{
    if (out_pressed == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* BTN_EXIT is active-LOW when pressed. */
    *out_pressed = ((s_ioexp_in_state & (1U << BJQ_IOEXP_BIT_BTN_EXIT)) == 0U);
    return ESP_OK;
}

esp_err_t bjq_lock_hal_get_tamper_active(bool *out_tamper)
{
    if (out_tamper == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    /* TAMPER_SW is NC held LOW when closed; HIGH when opened on tamper. */
    *out_tamper = ((s_ioexp_in_state & (1U << BJQ_IOEXP_BIT_TAMPER_SW)) != 0U);
    return ESP_OK;
}

#if CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS
esp_err_t bjq_lock_hal_test_set_inputs(bool door_open, bool doorbell_pressed, bool exit_pressed, bool tamper_active)
{
    if (!s_initialized || s_ioexp_mutex == NULL || s_ioexp_present) {
        return ESP_ERR_INVALID_STATE;
    }

    uint16_t raw = BJQ_IOEXP_IDLE_INPUTS;
    if (door_open) {
        raw |= (uint16_t)(1U << BJQ_IOEXP_BIT_DOOR_REED_SW);
    } else {
        raw &= (uint16_t)(~(1U << BJQ_IOEXP_BIT_DOOR_REED_SW));
    }

    if (doorbell_pressed) {
        raw &= (uint16_t)(~(1U << BJQ_IOEXP_BIT_BTN_DOORBELL));
    } else {
        raw |= (uint16_t)(1U << BJQ_IOEXP_BIT_BTN_DOORBELL);
    }

    if (exit_pressed) {
        raw &= (uint16_t)(~(1U << BJQ_IOEXP_BIT_BTN_EXIT));
    } else {
        raw |= (uint16_t)(1U << BJQ_IOEXP_BIT_BTN_EXIT);
    }

    if (tamper_active) {
        raw |= (uint16_t)(1U << BJQ_IOEXP_BIT_TAMPER_SW);
    } else {
        raw &= (uint16_t)(~(1U << BJQ_IOEXP_BIT_TAMPER_SW));
    }

    if (xSemaphoreTake(s_ioexp_mutex, pdMS_TO_TICKS(CONFIG_BJQ_HAL_I2C_TIMEOUT_MS)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ioexp_in_state = raw;
    xSemaphoreGive(s_ioexp_mutex);

    if (s_ioexp_isr_cb != NULL) {
        s_ioexp_isr_cb(s_ioexp_isr_ctx);
    }
    return ESP_OK;
}

uint32_t bjq_lock_hal_test_set_solenoid_max_ms(uint32_t max_ms)
{
    if (max_ms > BJQ_HAL_SOLENOID_HARD_MAX_MS) {
        s_test_solenoid_max_ms = BJQ_HAL_SOLENOID_HARD_MAX_MS;
    } else {
        s_test_solenoid_max_ms = max_ms;
    }
    return hal_get_solenoid_max_ms();
}

uint32_t bjq_lock_hal_test_get_solenoid_max_ms(void)
{
    return hal_get_solenoid_max_ms();
}
#endif
