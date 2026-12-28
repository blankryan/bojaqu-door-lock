/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"

#include "driver/i2c_master.h"
#include "driver/i2s_std.h"
#include "driver/ledc.h"
#include "esp_crt_bundle.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_timer.h"

#include "esp_camera.h"
#include "esp_codec_dev.h"
#include "esp_codec_dev_defaults.h"
#include "es8311_codec.h"
#include "esp_peer.h"
#include "esp_peer_default.h"

#include "bjq_lock_hal.h"
#include "bjq_lock_types.h"
#include "bjq_media_svc.h"

static const char *TAG = "bjq_media_svc";

#define BJQ_MEDIA_I2C_PROBE_TIMEOUT_MS 50
#define BJQ_MEDIA_WEBRTC_TASK_STACK 8192U
#define BJQ_MEDIA_WEBRTC_TASK_PRIO 6U
#define BJQ_MEDIA_WEBRTC_TASK_CORE 0
#define BJQ_MEDIA_WEBRTC_LOOP_DELAY_MS 20U
#define BJQ_MEDIA_HTTP_TIMEOUT_MS 10000
#define BJQ_MEDIA_PROMPT_PCM_SAMPLES 160U

typedef struct {
    bool initialized;
    bool camera_ready;
    bool camera_streaming;
    bool audio_ready;
    bool pa_enabled;
    bool event_handler_registered;
    bool webrtc_running;
    volatile bool webrtc_stop_requested;
    volatile bool webrtc_idle_expired;

    bjq_media_config_t config;
    char snapshot_url[BJQ_MEDIA_SNAPSHOT_URL_MAX_LEN];
    char active_session_id[BJQ_MEDIA_SESSION_ID_MAX_LEN];
    bjq_media_webrtc_state_t webrtc_state;
    uint32_t snapshots_captured;
    uint32_t snapshots_uploaded;

    SemaphoreHandle_t lock;
    esp_timer_handle_t webrtc_idle_timer;
    TaskHandle_t webrtc_task;

    i2s_chan_handle_t i2s_tx_chan;
    i2s_chan_handle_t i2s_rx_chan;
    const audio_codec_ctrl_if_t *i2c_ctrl_if;
    const audio_codec_data_if_t *i2s_data_if;
    const audio_codec_if_t *codec_if;
    esp_codec_dev_handle_t codec_dev;

    esp_peer_handle_t peer_handle;
    bjq_media_webrtc_send_cb_t webrtc_send_cb;
    void *webrtc_send_ctx;
} bjq_media_ctx_t;

static bjq_media_ctx_t s_ctx;

static const char *media_prompt_name(bjq_media_prompt_id_t prompt_id)
{
    switch (prompt_id) {
    case BJQ_MEDIA_PROMPT_ACCESS_GRANTED:
        return "ACCESS_GRANTED";
    case BJQ_MEDIA_PROMPT_ACCESS_DENIED:
        return "ACCESS_DENIED";
    case BJQ_MEDIA_PROMPT_DOOR_UNLOCKED:
        return "DOOR_UNLOCKED";
    case BJQ_MEDIA_PROMPT_DOOR_LOCKED:
        return "DOOR_LOCKED";
    case BJQ_MEDIA_PROMPT_DOORBELL_CHIME:
        return "DOORBELL_CHIME";
    case BJQ_MEDIA_PROMPT_ALARM_WARNING:
        return "ALARM_WARNING";
    case BJQ_MEDIA_PROMPT_BLE_PAIRING:
        return "BLE_PAIRING";
    case BJQ_MEDIA_PROMPT_NONE:
    default:
        return "NONE";
    }
}

static bool media_is_state_active(bjq_media_webrtc_state_t state)
{
    return (state == BJQ_MEDIA_WEBRTC_STARTING) || (state == BJQ_MEDIA_WEBRTC_CONNECTING) ||
           (state == BJQ_MEDIA_WEBRTC_ACTIVE);
}

static void media_rearm_idle_timer_locked(void)
{
    if (s_ctx.webrtc_idle_timer == NULL) {
        return;
    }

    (void)esp_timer_stop(s_ctx.webrtc_idle_timer);
    s_ctx.webrtc_idle_expired = false;
    uint64_t timeout_us = (uint64_t)s_ctx.config.webrtc_idle_timeout_s * 1000000ULL;
    esp_err_t err = esp_timer_start_once(s_ctx.webrtc_idle_timer, timeout_us);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to arm WebRTC idle timer: %s", esp_err_to_name(err));
    }
}

static void media_webrtc_idle_timer_cb(void *arg)
{
    (void)arg;
    s_ctx.webrtc_idle_expired = true;
    ESP_LOGW(TAG, "WebRTC intercom idle timeout reached; scheduling teardown");
}

static esp_err_t media_audio_init_locked(void)
{
    i2c_master_bus_handle_t i2c_bus = NULL;
    esp_err_t err = bjq_lock_hal_get_i2c_bus(&i2c_bus);
    if ((err != ESP_OK) || (i2c_bus == NULL)) {
        ESP_LOGW(TAG, "Shared I2C0 bus unavailable; ES8311 running in stub mode");
        return ESP_ERR_NOT_FOUND;
    }

    err = i2c_master_probe(i2c_bus, BJQ_HAL_I2C_ADDR_ES8311, BJQ_MEDIA_I2C_PROBE_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ES8311 not detected at I2C0 0x%02X (%s); audio running in stub mode",
                 (unsigned)BJQ_HAL_I2C_ADDR_ES8311, esp_err_to_name(err));
        return ESP_ERR_NOT_FOUND;
    }

    err = bjq_lock_hal_init_i2s_full_duplex(s_ctx.config.audio_sample_rate_hz, &s_ctx.i2s_tx_chan, &s_ctx.i2s_rx_chan);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "I2S0 full-duplex init failed: %s", esp_err_to_name(err));
        return err;
    }

    audio_codec_i2c_cfg_t i2c_cfg = {
        .addr = ES8311_CODEC_DEFAULT_ADDR,
        .bus_handle = i2c_bus,
    };
    s_ctx.i2c_ctrl_if = audio_codec_new_i2c_ctrl(&i2c_cfg);
    if (s_ctx.i2c_ctrl_if == NULL) {
        ESP_LOGE(TAG, "Failed to create ES8311 I2C control interface");
        return ESP_ERR_NO_MEM;
    }

    audio_codec_i2s_cfg_t i2s_cfg = {
        .rx_handle = s_ctx.i2s_rx_chan,
        .tx_handle = s_ctx.i2s_tx_chan,
    };
    s_ctx.i2s_data_if = audio_codec_new_i2s_data(&i2s_cfg);
    if (s_ctx.i2s_data_if == NULL) {
        ESP_LOGE(TAG, "Failed to create ES8311 I2S data interface");
        return ESP_ERR_NO_MEM;
    }

    /* NS4150B PA is routed via PCF8575 P00 (AUDIO_PA_EN_N), not a native GPIO. */
    es8311_codec_cfg_t es8311_cfg = {
        .ctrl_if = s_ctx.i2c_ctrl_if,
        .gpio_if = NULL,
        .codec_mode = ESP_CODEC_DEV_WORK_MODE_BOTH,
        .pa_pin = -1,
        .use_mclk = true,
        .digital_mic = false,
        .mclk_div = 256,
    };
    s_ctx.codec_if = es8311_codec_new(&es8311_cfg);
    if (s_ctx.codec_if == NULL) {
        ESP_LOGE(TAG, "Failed to create ES8311 codec driver interface");
        return ESP_ERR_NO_MEM;
    }

    esp_codec_dev_cfg_t dev_cfg = {
        .dev_type = ESP_CODEC_DEV_TYPE_IN_OUT,
        .codec_if = s_ctx.codec_if,
        .data_if = s_ctx.i2s_data_if,
    };
    s_ctx.codec_dev = esp_codec_dev_new(&dev_cfg);
    if (s_ctx.codec_dev == NULL) {
        ESP_LOGE(TAG, "Failed to create esp_codec_dev handle");
        return ESP_ERR_NO_MEM;
    }

    esp_codec_dev_sample_info_t fs = {
        .bits_per_sample = 16,
        .channel = 1,
        .sample_rate = s_ctx.config.audio_sample_rate_hz,
    };
    if (esp_codec_dev_open(s_ctx.codec_dev, &fs) != ESP_CODEC_DEV_OK) {
        ESP_LOGE(TAG, "Failed to open ES8311 codec stream");
        return ESP_FAIL;
    }

    (void)esp_codec_dev_set_out_vol(s_ctx.codec_dev, s_ctx.config.audio_default_volume);
    (void)bjq_lock_hal_set_audio_pa_enable(false);
    s_ctx.pa_enabled = false;
    s_ctx.audio_ready = true;

    ESP_LOGI(TAG, "ES8311 + NS4150B audio ready (%" PRIu32 " Hz, 16-bit mono, vol=%d%%)",
             s_ctx.config.audio_sample_rate_hz, s_ctx.config.audio_default_volume);
    return ESP_OK;
}

static void media_audio_deinit_locked(void)
{
    (void)bjq_lock_hal_set_audio_pa_enable(false);
    s_ctx.pa_enabled = false;

    if (s_ctx.codec_dev != NULL) {
        (void)esp_codec_dev_close(s_ctx.codec_dev);
        esp_codec_dev_delete(s_ctx.codec_dev);
        s_ctx.codec_dev = NULL;
    }
    if (s_ctx.codec_if != NULL) {
        audio_codec_delete_codec_if(s_ctx.codec_if);
        s_ctx.codec_if = NULL;
    }
    if (s_ctx.i2s_data_if != NULL) {
        audio_codec_delete_data_if(s_ctx.i2s_data_if);
        s_ctx.i2s_data_if = NULL;
    }
    if (s_ctx.i2c_ctrl_if != NULL) {
        audio_codec_delete_ctrl_if(s_ctx.i2c_ctrl_if);
        s_ctx.i2c_ctrl_if = NULL;
    }
    if (s_ctx.i2s_tx_chan != NULL) {
        (void)i2s_channel_disable(s_ctx.i2s_tx_chan);
        (void)i2s_del_channel(s_ctx.i2s_tx_chan);
        s_ctx.i2s_tx_chan = NULL;
    }
    if (s_ctx.i2s_rx_chan != NULL) {
        (void)i2s_channel_disable(s_ctx.i2s_rx_chan);
        (void)i2s_del_channel(s_ctx.i2s_rx_chan);
        s_ctx.i2s_rx_chan = NULL;
    }

    s_ctx.audio_ready = false;
}

static esp_err_t media_camera_start_locked(void)
{
    if (s_ctx.camera_ready) {
        s_ctx.camera_streaming = true;
        return ESP_OK;
    }

    i2c_master_bus_handle_t i2c_bus = NULL;
    esp_err_t err = bjq_lock_hal_get_i2c_bus(&i2c_bus);
    if ((err != ESP_OK) || (i2c_bus == NULL)) {
        ESP_LOGW(TAG, "Shared I2C0 bus unavailable; camera capture stubbed");
        return ESP_ERR_NOT_FOUND;
    }

    /* Power up OV5640 and pulse reset through PCF8575 before probing SCCB address 0x3C. */
    (void)bjq_lock_hal_set_camera_power(true);
    (void)bjq_lock_hal_pulse_camera_reset(15U);

    err = i2c_master_probe(i2c_bus, BJQ_HAL_I2C_ADDR_OV5640, BJQ_MEDIA_I2C_PROBE_TIMEOUT_MS);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "OV5640 not detected at I2C0 0x%02X (%s); bench/Wokwi stub mode",
                 (unsigned)BJQ_HAL_I2C_ADDR_OV5640, esp_err_to_name(err));
        (void)bjq_lock_hal_set_camera_power(false);
        return ESP_ERR_NOT_FOUND;
    }

    camera_config_t cam_cfg = {
        .pin_pwdn = -1,
        .pin_reset = -1,
        .pin_xclk = (int)BJQ_HAL_PIN_CAM_XCLK,
        .pin_sccb_sda = -1,
        .pin_sccb_scl = -1,
        .pin_d7 = (int)BJQ_HAL_PIN_CAM_D7,
        .pin_d6 = (int)BJQ_HAL_PIN_CAM_D6,
        .pin_d5 = (int)BJQ_HAL_PIN_CAM_D5,
        .pin_d4 = (int)BJQ_HAL_PIN_CAM_D4,
        .pin_d3 = (int)BJQ_HAL_PIN_CAM_D3,
        .pin_d2 = (int)BJQ_HAL_PIN_CAM_D2,
        .pin_d1 = (int)BJQ_HAL_PIN_CAM_D1,
        .pin_d0 = (int)BJQ_HAL_PIN_CAM_D0,
        .pin_vsync = (int)BJQ_HAL_PIN_CAM_VSYNC,
        .pin_href = (int)BJQ_HAL_PIN_CAM_HREF,
        .pin_pclk = (int)BJQ_HAL_PIN_CAM_PCLK,
        .xclk_freq_hz = CONFIG_BJQ_MEDIA_CAM_XCLK_FREQ_HZ,
        .ledc_timer = LEDC_TIMER_0,
        .ledc_channel = LEDC_CHANNEL_0,
        .pixel_format = PIXFORMAT_JPEG,
        .frame_size = FRAMESIZE_VGA,
        .jpeg_quality = CONFIG_BJQ_MEDIA_CAM_JPEG_QUALITY,
        .fb_count = CONFIG_BJQ_MEDIA_CAM_FB_COUNT,
        .fb_location = CAMERA_FB_IN_PSRAM,
        .grab_mode = CAMERA_GRAB_LATEST,
        .sccb_i2c_port = (int)BJQ_HAL_I2C0_PORT,
    };

    err = esp_camera_init(&cam_cfg);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "esp_camera_init failed (%s); powering camera down", esp_err_to_name(err));
        (void)bjq_lock_hal_set_camera_power(false);
        return err;
    }

    s_ctx.camera_ready = true;
    s_ctx.camera_streaming = true;
    ESP_LOGI(TAG, "OV5640 hardware JPEG camera initialized (VGA, PSRAM, fb_count=%d)", CONFIG_BJQ_MEDIA_CAM_FB_COUNT);
    return ESP_OK;
}

static esp_err_t media_camera_stop_locked(void)
{
    esp_err_t err = ESP_OK;
    if (s_ctx.camera_ready) {
        err = esp_camera_deinit();
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "esp_camera_deinit returned %s", esp_err_to_name(err));
        }
    }

    s_ctx.camera_ready = false;
    s_ctx.camera_streaming = false;
    (void)bjq_lock_hal_set_camera_flash(false);
    (void)bjq_lock_hal_set_camera_power(false);
    return err;
}

static int media_webrtc_on_state(esp_peer_state_t state, void *ctx)
{
    (void)ctx;

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (state == ESP_PEER_STATE_CONNECTED) {
            s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ACTIVE;
            media_rearm_idle_timer_locked();
            ESP_LOGI(TAG, "WebRTC peer connected (session=%s)", s_ctx.active_session_id);
        } else if ((state == ESP_PEER_STATE_DISCONNECTED) || (state == ESP_PEER_STATE_CLOSED)) {
            s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_STOPPING;
            s_ctx.webrtc_stop_requested = true;
            ESP_LOGI(TAG, "WebRTC peer state=%d; closing session", (int)state);
        } else {
            ESP_LOGD(TAG, "WebRTC peer state transition=%d", (int)state);
        }
        xSemaphoreGive(s_ctx.lock);
    }

    return 0;
}

static int media_webrtc_on_msg(esp_peer_msg_t *msg, void *ctx)
{
    (void)ctx;

    if ((msg == NULL) || (msg->data == NULL) || (msg->size <= 0)) {
        return 0;
    }

    bjq_media_webrtc_send_cb_t send_cb = NULL;
    void *send_ctx = NULL;

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        send_cb = s_ctx.webrtc_send_cb;
        send_ctx = s_ctx.webrtc_send_ctx;
        xSemaphoreGive(s_ctx.lock);
    }

    if (send_cb != NULL) {
        esp_err_t err = send_cb((const char *)msg->data, (size_t)msg->size, send_ctx);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "Outbound WebRTC signaling send failed: %s", esp_err_to_name(err));
        }
    } else {
        ESP_LOGD(TAG, "Dropping outbound WebRTC signal (%d bytes): no transport callback registered", msg->size);
    }

    return 0;
}

static void media_webrtc_peer_task(void *arg)
{
    (void)arg;
    ESP_LOGI(TAG, "WebRTC peer loop started on Core %d (session=%s)", xPortGetCoreID(), s_ctx.active_session_id);

    while (!s_ctx.webrtc_stop_requested && !s_ctx.webrtc_idle_expired) {
        esp_peer_handle_t peer = NULL;
        if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            peer = s_ctx.peer_handle;
            xSemaphoreGive(s_ctx.lock);
        }

        if (peer == NULL) {
            break;
        }

        (void)esp_peer_main_loop(peer);
        vTaskDelay(pdMS_TO_TICKS(BJQ_MEDIA_WEBRTC_LOOP_DELAY_MS));
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) == pdTRUE) {
        if (s_ctx.webrtc_idle_timer != NULL) {
            (void)esp_timer_stop(s_ctx.webrtc_idle_timer);
        }
        if (s_ctx.peer_handle != NULL) {
            (void)esp_peer_disconnect(s_ctx.peer_handle);
            (void)esp_peer_close(s_ctx.peer_handle);
            s_ctx.peer_handle = NULL;
        }
        (void)bjq_lock_hal_set_audio_pa_enable(false);
        s_ctx.pa_enabled = false;
        (void)media_camera_stop_locked();
        s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_IDLE;
        s_ctx.webrtc_running = false;
        s_ctx.webrtc_stop_requested = false;
        s_ctx.webrtc_idle_expired = false;
        s_ctx.active_session_id[0] = '\0';
        s_ctx.webrtc_task = NULL;
        xSemaphoreGive(s_ctx.lock);
    }

    ESP_LOGI(TAG, "WebRTC peer loop exited cleanly");
    vTaskDelete(NULL);
}

static void media_lock_event_handler(void *handler_arg, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_arg;
    if (base != BJQ_LOCK_EVENT) {
        return;
    }

    switch (event_id) {
    case BJQ_LOCK_EVENT_DOORBELL_PRESSED:
        ESP_LOGI(TAG, "Doorbell event received; triggering local chime");
        (void)bjq_media_svc_play_prompt(BJQ_MEDIA_PROMPT_DOORBELL_CHIME);
        break;

    case BJQ_LOCK_EVENT_ACCESS_RESULT:
        if (event_data != NULL) {
            const bjq_lock_access_result_evt_t *evt = (const bjq_lock_access_result_evt_t *)event_data;
            (void)bjq_media_svc_play_prompt(evt->granted ? BJQ_MEDIA_PROMPT_ACCESS_GRANTED
                                                         : BJQ_MEDIA_PROMPT_ACCESS_DENIED);
        }
        break;

    case BJQ_LOCK_EVENT_STATE_CHANGED:
        if (event_data != NULL) {
            const bjq_lock_state_evt_t *evt = (const bjq_lock_state_evt_t *)event_data;
            if ((evt->new_state == BJQ_LOCK_STATE_DOOR_AJAR_ALARM) ||
                (evt->new_state == BJQ_LOCK_STATE_FORCED_OPEN_ALARM)) {
                (void)bjq_media_svc_play_prompt(BJQ_MEDIA_PROMPT_ALARM_WARNING);
            }
        }
        break;

    case BJQ_LOCK_EVENT_OTA_STATUS:
        if (event_data != NULL) {
            const bjq_lock_ota_status_evt_t *evt = (const bjq_lock_ota_status_evt_t *)event_data;
            if ((evt->state == BJQ_OTA_STATE_DOWNLOADING) || (evt->state == BJQ_OTA_STATE_REBOOTING)) {
                (void)bjq_media_svc_pause_for_ota();
            }
        }
        break;

    default:
        break;
    }
}

esp_err_t bjq_media_svc_init(const bjq_media_config_t *config)
{
    if (s_ctx.initialized) {
        return ESP_OK;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));

    s_ctx.config.webrtc_idle_timeout_s = ((config != NULL) && (config->webrtc_idle_timeout_s > 0U))
                                             ? config->webrtc_idle_timeout_s
                                             : (uint32_t)CONFIG_BJQ_MEDIA_WEBRTC_IDLE_TIMEOUT_S;
    s_ctx.config.audio_sample_rate_hz = ((config != NULL) && (config->audio_sample_rate_hz > 0U))
                                            ? config->audio_sample_rate_hz
                                            : (uint32_t)CONFIG_BJQ_MEDIA_AUDIO_SAMPLE_RATE_HZ;
    s_ctx.config.audio_default_volume = ((config != NULL) && (config->audio_default_volume > 0))
                                            ? config->audio_default_volume
                                            : CONFIG_BJQ_MEDIA_AUDIO_DEFAULT_VOLUME;
    if (s_ctx.config.audio_default_volume > 100) {
        s_ctx.config.audio_default_volume = 100;
    }
    s_ctx.config.enable_event_hooks =
        (config != NULL) ? config->enable_event_hooks : (bool)CONFIG_BJQ_MEDIA_ENABLE_EVENT_HOOKS;

    const char *url = ((config != NULL) && (config->snapshot_upload_url != NULL))
                          ? config->snapshot_upload_url
                          : CONFIG_BJQ_MEDIA_SNAPSHOT_UPLOAD_URL;
    (void)snprintf(s_ctx.snapshot_url, sizeof(s_ctx.snapshot_url), "%s", url);
    s_ctx.config.snapshot_upload_url = s_ctx.snapshot_url;

    s_ctx.lock = xSemaphoreCreateMutex();
    if (s_ctx.lock == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const esp_timer_create_args_t idle_timer_args = {
        .callback = media_webrtc_idle_timer_cb,
        .arg = NULL,
        .dispatch_method = ESP_TIMER_TASK,
        .name = "bjq_webrtc_idle",
    };
    esp_err_t err = esp_timer_create(&idle_timer_args, &s_ctx.webrtc_idle_timer);
    if (err != ESP_OK) {
        vSemaphoreDelete(s_ctx.lock);
        s_ctx.lock = NULL;
        return err;
    }

    /* Keep camera powered down and PA muted until needed (pin-mapping.md fail-safe invariant). */
    (void)bjq_lock_hal_set_camera_power(false);
    (void)bjq_lock_hal_set_camera_flash(false);
    (void)bjq_lock_hal_set_audio_pa_enable(false);

    /* Probe and initialize ES8311 audio codec if present; non-fatal on bench/Wokwi. */
    err = media_audio_init_locked();
    if ((err != ESP_OK) && (err != ESP_ERR_NOT_FOUND)) {
        ESP_LOGW(TAG, "ES8311 init deferred/stubbed due to error: %s", esp_err_to_name(err));
        media_audio_deinit_locked();
    }

    if (s_ctx.config.enable_event_hooks) {
        err = esp_event_handler_register(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, media_lock_event_handler, NULL);
        if (err == ESP_OK) {
            s_ctx.event_handler_registered = true;
        } else {
            ESP_LOGW(TAG, "Could not subscribe to BJQ_LOCK_EVENT (%s); continuing without hooks", esp_err_to_name(err));
        }
    }

    s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_IDLE;
    s_ctx.initialized = true;
    ESP_LOGI(TAG, "Media service initialized (audio_ready=%s, camera=on-demand, idle_timeout=%" PRIu32 "s)",
             s_ctx.audio_ready ? "yes" : "no", s_ctx.config.webrtc_idle_timeout_s);
    return ESP_OK;
}

esp_err_t bjq_media_svc_deinit(void)
{
    if (!s_ctx.initialized) {
        return ESP_OK;
    }

    (void)bjq_media_svc_stop_webrtc();

    if (s_ctx.event_handler_registered) {
        (void)esp_event_handler_unregister(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, media_lock_event_handler);
        s_ctx.event_handler_registered = false;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) == pdTRUE) {
        (void)media_camera_stop_locked();
        media_audio_deinit_locked();
        if (s_ctx.webrtc_idle_timer != NULL) {
            (void)esp_timer_stop(s_ctx.webrtc_idle_timer);
            (void)esp_timer_delete(s_ctx.webrtc_idle_timer);
            s_ctx.webrtc_idle_timer = NULL;
        }
        s_ctx.initialized = false;
        xSemaphoreGive(s_ctx.lock);
    }

    vSemaphoreDelete(s_ctx.lock);
    s_ctx.lock = NULL;
    return ESP_OK;
}

esp_err_t bjq_media_svc_get_status(bjq_media_status_t *out_status)
{
    if (out_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out_status, 0, sizeof(*out_status));
    if (!s_ctx.initialized || (s_ctx.lock == NULL)) {
        return ESP_OK;
    }

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    out_status->initialized = s_ctx.initialized;
    out_status->camera_ready = s_ctx.camera_ready;
    out_status->camera_streaming = s_ctx.camera_streaming;
    out_status->audio_ready = s_ctx.audio_ready;
    out_status->pa_enabled = s_ctx.pa_enabled;
    out_status->webrtc_state = s_ctx.webrtc_state;
    out_status->webrtc_active = media_is_state_active(s_ctx.webrtc_state);
    out_status->snapshots_captured = s_ctx.snapshots_captured;
    out_status->snapshots_uploaded = s_ctx.snapshots_uploaded;
    (void)snprintf(out_status->active_session_id, sizeof(out_status->active_session_id), "%s", s_ctx.active_session_id);

    xSemaphoreGive(s_ctx.lock);
    return ESP_OK;
}

bool bjq_media_svc_is_intercom_active(void)
{
    if (!s_ctx.initialized || (s_ctx.lock == NULL)) {
        return false;
    }

    bool active = false;
    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
        active = media_is_state_active(s_ctx.webrtc_state);
        xSemaphoreGive(s_ctx.lock);
    }
    return active;
}

esp_err_t bjq_media_svc_camera_start(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = media_camera_start_locked();
    xSemaphoreGive(s_ctx.lock);
    return err;
}

esp_err_t bjq_media_svc_camera_stop(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    esp_err_t err = media_camera_stop_locked();
    xSemaphoreGive(s_ctx.lock);
    return err;
}

esp_err_t bjq_media_svc_capture_snapshot(uint8_t **out_jpeg_buf, size_t *out_jpeg_len)
{
    if ((out_jpeg_buf == NULL) || (out_jpeg_len == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }
    *out_jpeg_buf = NULL;
    *out_jpeg_len = 0U;

    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    bool was_ready = s_ctx.camera_ready;
    esp_err_t err = media_camera_start_locked();
    if (err != ESP_OK) {
        xSemaphoreGive(s_ctx.lock);
        return err;
    }

    camera_fb_t *fb = esp_camera_fb_get();
    if ((fb == NULL) || (fb->buf == NULL) || (fb->len == 0U)) {
        if (fb != NULL) {
            esp_camera_fb_return(fb);
        }
        if (!was_ready && !media_is_state_active(s_ctx.webrtc_state)) {
            (void)media_camera_stop_locked();
        }
        xSemaphoreGive(s_ctx.lock);
        return ESP_FAIL;
    }

    uint8_t *copy_buf = (uint8_t *)heap_caps_malloc(fb->len, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT);
    if (copy_buf == NULL) {
        copy_buf = (uint8_t *)malloc(fb->len);
    }
    if (copy_buf == NULL) {
        esp_camera_fb_return(fb);
        if (!was_ready && !media_is_state_active(s_ctx.webrtc_state)) {
            (void)media_camera_stop_locked();
        }
        xSemaphoreGive(s_ctx.lock);
        return ESP_ERR_NO_MEM;
    }

    memcpy(copy_buf, fb->buf, fb->len);
    size_t copy_len = fb->len;
    esp_camera_fb_return(fb);

    s_ctx.snapshots_captured++;
    if (!was_ready && !media_is_state_active(s_ctx.webrtc_state)) {
        (void)media_camera_stop_locked();
    }

    xSemaphoreGive(s_ctx.lock);

    *out_jpeg_buf = copy_buf;
    *out_jpeg_len = copy_len;
    ESP_LOGI(TAG, "Captured OV5640 JPEG snapshot (%zu bytes)", copy_len);
    return ESP_OK;
}

void bjq_media_svc_free_snapshot(uint8_t *jpeg_buf)
{
    free(jpeg_buf);
}

esp_err_t bjq_media_svc_upload_snapshot(const char *upload_url, const uint8_t *jpeg_buf, size_t jpeg_len)
{
    if ((jpeg_buf == NULL) || (jpeg_len == 0U)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    const char *target_url = ((upload_url != NULL) && (upload_url[0] != '\0')) ? upload_url : s_ctx.snapshot_url;
    if ((target_url == NULL) || (target_url[0] == '\0')) {
        ESP_LOGW(TAG, "Snapshot upload skipped: no HTTPS endpoint URL configured");
        return ESP_ERR_INVALID_ARG;
    }

    esp_http_client_config_t http_cfg = {
        .url = target_url,
        .method = HTTP_METHOD_POST,
        .timeout_ms = BJQ_MEDIA_HTTP_TIMEOUT_MS,
        .crt_bundle_attach = esp_crt_bundle_attach,
    };

    esp_http_client_handle_t client = esp_http_client_init(&http_cfg);
    if (client == NULL) {
        return ESP_ERR_NO_MEM;
    }

    (void)esp_http_client_set_header(client, "Content-Type", "image/jpeg");
    esp_err_t err = esp_http_client_set_post_field(client, (const char *)jpeg_buf, (int)jpeg_len);
    if (err == ESP_OK) {
        err = esp_http_client_perform(client);
        if (err == ESP_OK) {
            int status_code = esp_http_client_get_status_code(client);
            if ((status_code >= 200) && (status_code < 300)) {
                if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
                    s_ctx.snapshots_uploaded++;
                    xSemaphoreGive(s_ctx.lock);
                }
                ESP_LOGI(TAG, "Uploaded JPEG snapshot (%zu bytes, HTTP %d)", jpeg_len, status_code);
            } else {
                ESP_LOGW(TAG, "Snapshot upload rejected with HTTP %d", status_code);
                err = ESP_FAIL;
            }
        } else {
            ESP_LOGW(TAG, "Snapshot HTTPS POST failed: %s", esp_err_to_name(err));
        }
    }

    (void)esp_http_client_cleanup(client);
    return err;
}

esp_err_t bjq_media_svc_capture_and_upload_snapshot(const char *reason_tag)
{
    uint8_t *jpeg_buf = NULL;
    size_t jpeg_len = 0U;

    ESP_LOGI(TAG, "Snapshot requested (reason=%s)", (reason_tag != NULL) ? reason_tag : "unspecified");
    esp_err_t err = bjq_media_svc_capture_snapshot(&jpeg_buf, &jpeg_len);
    if (err != ESP_OK) {
        return err;
    }

    err = bjq_media_svc_upload_snapshot(NULL, jpeg_buf, jpeg_len);
    bjq_media_svc_free_snapshot(jpeg_buf);
    return err;
}

esp_err_t bjq_media_svc_play_prompt(bjq_media_prompt_id_t prompt_id)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (prompt_id == BJQ_MEDIA_PROMPT_NONE) {
        return ESP_OK;
    }

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (media_is_state_active(s_ctx.webrtc_state)) {
        ESP_LOGD(TAG, "Skipping local prompt %s while WebRTC intercom is active", media_prompt_name(prompt_id));
        xSemaphoreGive(s_ctx.lock);
        return ESP_OK;
    }

    if (!s_ctx.audio_ready || (s_ctx.codec_dev == NULL)) {
        ESP_LOGI(TAG, "Audio prompt stub trigger: %s (ES8311 hardware absent)", media_prompt_name(prompt_id));
        xSemaphoreGive(s_ctx.lock);
        return ESP_OK;
    }

    /* Unmute NS4150B PA only for prompt duration; SPIFFS asset decoding hooks in here. */
    (void)bjq_lock_hal_set_audio_pa_enable(true);
    s_ctx.pa_enabled = true;

    int16_t silence_frame[BJQ_MEDIA_PROMPT_PCM_SAMPLES];
    memset(silence_frame, 0, sizeof(silence_frame));
    (void)esp_codec_dev_write(s_ctx.codec_dev, silence_frame, (int)sizeof(silence_frame));

    (void)bjq_lock_hal_set_audio_pa_enable(false);
    s_ctx.pa_enabled = false;
    xSemaphoreGive(s_ctx.lock);

    ESP_LOGI(TAG, "Played local audio prompt: %s", media_prompt_name(prompt_id));
    return ESP_OK;
}

esp_err_t bjq_media_svc_set_volume(int volume_pct)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    int clamped = volume_pct;
    if (clamped < 0) {
        clamped = 0;
    } else if (clamped > 100) {
        clamped = 100;
    }

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    s_ctx.config.audio_default_volume = clamped;
    esp_err_t err = ESP_OK;
    if (s_ctx.audio_ready && (s_ctx.codec_dev != NULL)) {
        if (esp_codec_dev_set_out_vol(s_ctx.codec_dev, clamped) != ESP_CODEC_DEV_OK) {
            err = ESP_FAIL;
        }
    }

    xSemaphoreGive(s_ctx.lock);
    return err;
}

esp_err_t bjq_media_svc_register_webrtc_send_cb(bjq_media_webrtc_send_cb_t cb, void *user_ctx)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ctx.webrtc_send_cb = cb;
    s_ctx.webrtc_send_ctx = user_ctx;
    xSemaphoreGive(s_ctx.lock);
    return ESP_OK;
}

esp_err_t bjq_media_svc_start_webrtc(const char *session_id)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (s_ctx.webrtc_running || (s_ctx.peer_handle != NULL)) {
        xSemaphoreGive(s_ctx.lock);
        return ESP_ERR_INVALID_STATE;
    }

    s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_STARTING;
    s_ctx.webrtc_stop_requested = false;
    s_ctx.webrtc_idle_expired = false;
    (void)snprintf(s_ctx.active_session_id, sizeof(s_ctx.active_session_id), "%s",
                   (session_id != NULL) ? session_id : "intercom");

    /* Attempt camera power-up; continue audio/data session even if camera absent on bench. */
    (void)media_camera_start_locked();

    esp_peer_cfg_t peer_cfg = {
        .role = ESP_PEER_ROLE_CONTROLLING,
        .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
        .audio_info =
            {
                .codec = ESP_PEER_AUDIO_CODEC_G711A,
                .sample_rate = 8000,
                .channel = 1,
            },
        .enable_data_channel = true,
        .on_state = media_webrtc_on_state,
        .on_msg = media_webrtc_on_msg,
        .ctx = &s_ctx,
    };

    int peer_ret = esp_peer_open(&peer_cfg, esp_peer_get_default_impl(), &s_ctx.peer_handle);
    if ((peer_ret != ESP_PEER_ERR_NONE) || (s_ctx.peer_handle == NULL)) {
        ESP_LOGE(TAG, "esp_peer_open failed (ret=%d)", peer_ret);
        (void)media_camera_stop_locked();
        s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ERROR;
        s_ctx.active_session_id[0] = '\0';
        xSemaphoreGive(s_ctx.lock);
        return ESP_FAIL;
    }

    peer_ret = esp_peer_new_connection(s_ctx.peer_handle);
    if (peer_ret != ESP_PEER_ERR_NONE) {
        ESP_LOGE(TAG, "esp_peer_new_connection failed (ret=%d)", peer_ret);
        (void)esp_peer_close(s_ctx.peer_handle);
        s_ctx.peer_handle = NULL;
        (void)media_camera_stop_locked();
        s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ERROR;
        s_ctx.active_session_id[0] = '\0';
        xSemaphoreGive(s_ctx.lock);
        return ESP_FAIL;
    }

    if (s_ctx.audio_ready) {
        (void)bjq_lock_hal_set_audio_pa_enable(true);
        s_ctx.pa_enabled = true;
    }

    s_ctx.webrtc_running = true;
    s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_CONNECTING;
    media_rearm_idle_timer_locked();

    BaseType_t created =
        xTaskCreatePinnedToCore(media_webrtc_peer_task, "webrtc_peer", BJQ_MEDIA_WEBRTC_TASK_STACK, NULL,
                                BJQ_MEDIA_WEBRTC_TASK_PRIO, &s_ctx.webrtc_task, BJQ_MEDIA_WEBRTC_TASK_CORE);
    if (created != pdPASS) {
        ESP_LOGE(TAG, "Failed to create webrtc_peer task on Core %d", BJQ_MEDIA_WEBRTC_TASK_CORE);
        (void)esp_timer_stop(s_ctx.webrtc_idle_timer);
        (void)esp_peer_disconnect(s_ctx.peer_handle);
        (void)esp_peer_close(s_ctx.peer_handle);
        s_ctx.peer_handle = NULL;
        (void)bjq_lock_hal_set_audio_pa_enable(false);
        s_ctx.pa_enabled = false;
        (void)media_camera_stop_locked();
        s_ctx.webrtc_running = false;
        s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ERROR;
        s_ctx.active_session_id[0] = '\0';
        xSemaphoreGive(s_ctx.lock);
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "WebRTC intercom session started (session=%s)", s_ctx.active_session_id);
    xSemaphoreGive(s_ctx.lock);
    return ESP_OK;
}

esp_err_t bjq_media_svc_stop_webrtc(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.lock, portMAX_DELAY) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    if (!s_ctx.webrtc_running && (s_ctx.peer_handle == NULL)) {
        xSemaphoreGive(s_ctx.lock);
        return ESP_OK;
    }

    s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_STOPPING;
    s_ctx.webrtc_stop_requested = true;
    if (s_ctx.webrtc_idle_timer != NULL) {
        (void)esp_timer_stop(s_ctx.webrtc_idle_timer);
    }

    bool has_task = (s_ctx.webrtc_task != NULL);
    xSemaphoreGive(s_ctx.lock);

    if (has_task) {
        /* Wait briefly for webrtc_peer task to drain and close esp_peer cleanly. */
        for (int i = 0; i < 50; i++) {
            if (!s_ctx.webrtc_running) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    return ESP_OK;
}

esp_err_t bjq_media_svc_handle_webrtc_signal(const char *payload, size_t payload_len)
{
    if ((payload == NULL) || (payload_len == 0U)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    char *copy = (char *)malloc(payload_len + 1U);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, payload, payload_len);
    copy[payload_len] = '\0';

    esp_peer_msg_type_t msg_type = ESP_PEER_MSG_TYPE_SDP;
    if ((strstr(copy, "candidate:") != NULL) && (strstr(copy, "v=0") == NULL)) {
        msg_type = ESP_PEER_MSG_TYPE_CANDIDATE;
    }

    esp_err_t err = ESP_OK;
    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_ctx.peer_handle == NULL) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            esp_peer_msg_t peer_msg = {
                .type = msg_type,
                .data = (uint8_t *)copy,
                .size = (int)payload_len,
            };
            int peer_ret = esp_peer_send_msg(s_ctx.peer_handle, &peer_msg);
            if (peer_ret != ESP_PEER_ERR_NONE) {
                ESP_LOGW(TAG, "esp_peer_send_msg failed (ret=%d)", peer_ret);
                err = ESP_FAIL;
            } else {
                media_rearm_idle_timer_locked();
            }
        }
        xSemaphoreGive(s_ctx.lock);
    } else {
        err = ESP_ERR_TIMEOUT;
    }

    free(copy);
    return err;
}

esp_err_t bjq_media_svc_pause_for_ota(void)
{
    if (!s_ctx.initialized) {
        return ESP_OK;
    }

    ESP_LOGI(TAG, "Pausing active media streams for OTA flash safety");
    (void)bjq_media_svc_stop_webrtc();
    (void)bjq_media_svc_camera_stop();
    return ESP_OK;
}
