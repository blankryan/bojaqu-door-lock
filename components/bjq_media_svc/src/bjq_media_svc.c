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
#include "mbedtls/platform_util.h"

#include "cJSON.h"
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
#define BJQ_MEDIA_VIDEO_TASK_STACK 4096U
#define BJQ_MEDIA_VIDEO_TASK_PRIO 7U
#define BJQ_MEDIA_VIDEO_TASK_CORE 1
#define BJQ_MEDIA_AUDIO_TASK_STACK 4096U
#define BJQ_MEDIA_AUDIO_TASK_PRIO 11U
#define BJQ_MEDIA_AUDIO_TASK_CORE 1
#define BJQ_MEDIA_WEBRTC_LOOP_DELAY_MS 20U
#define BJQ_MEDIA_VIDEO_FRAME_PERIOD_MS 100U
#define BJQ_MEDIA_G711_FRAME_SAMPLES 160U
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
    volatile bool peer_connected;
    volatile bool webrtc_stop_requested;
    volatile bool webrtc_idle_expired;
    volatile bool video_task_running;
    volatile bool audio_task_running;

    bjq_media_config_t config;
    char snapshot_url[BJQ_MEDIA_SNAPSHOT_URL_MAX_LEN];
    char active_session_id[BJQ_MEDIA_SESSION_ID_MAX_LEN];
    bjq_media_webrtc_state_t webrtc_state;
    esp_peer_role_t peer_role;
    uint32_t snapshots_captured;
    uint32_t snapshots_uploaded;
    uint32_t video_frames_sent;
    uint32_t audio_frames_sent;
    uint32_t audio_frames_recv;

    bjq_media_ice_server_t ice_servers_storage[BJQ_MEDIA_MAX_ICE_SERVERS];
    esp_peer_ice_server_cfg_t ice_servers_peer[BJQ_MEDIA_MAX_ICE_SERVERS];
    uint8_t ice_server_count;

    SemaphoreHandle_t lock;
    esp_timer_handle_t webrtc_idle_timer;
    TaskHandle_t webrtc_task;
    TaskHandle_t video_task;
    TaskHandle_t audio_task;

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

static uint8_t media_pcm16_to_alaw(int16_t pcm_val)
{
    uint8_t mask = 0xD5U;
    int32_t val = pcm_val;
    if (val < 0) {
        val = -val - 1;
        mask = 0x55U;
    }
    if (val > 32767) {
        val = 32767;
    }

    uint8_t aval = 0U;
    if (val >= 256) {
        uint8_t seg = 1U;
        int32_t shifted = val >> 4;
        while (seg < 7U && shifted >= 32) {
            shifted >>= 1;
            seg++;
        }
        aval = (uint8_t)((seg << 4) | ((val >> (seg + 3U)) & 0x0FU));
    } else {
        aval = (uint8_t)(val >> 4);
    }
    return (uint8_t)(aval ^ mask);
}

static int16_t media_alaw_to_pcm16(uint8_t alaw_val)
{
    uint8_t a = (uint8_t)(alaw_val ^ 0x55U);
    int32_t t = (int32_t)((a & 0x0FU) << 4);
    uint8_t seg = (uint8_t)((a & 0x70U) >> 4);

    if (seg == 0U) {
        t += 8;
    } else if (seg == 1U) {
        t += 0x108;
    } else {
        t += 0x108;
        t <<= (seg - 1U);
    }
    return (int16_t)(((a & 0x80U) != 0U) ? t : -t);
}

static const char *media_normalize_candidate(const char *raw)
{
    if (raw == NULL) {
        return NULL;
    }
    while (*raw == ' ' || *raw == '\t') {
        raw++;
    }
    if (strncmp(raw, "a=candidate:", 12) == 0) {
        return raw + 2;
    }
    return raw;
}

static void media_clear_ice_servers_locked(void)
{
    mbedtls_platform_zeroize(s_ctx.ice_servers_storage, sizeof(s_ctx.ice_servers_storage));
    memset(s_ctx.ice_servers_peer, 0, sizeof(s_ctx.ice_servers_peer));
    s_ctx.ice_server_count = 0U;
}

static size_t media_parse_ice_servers_json(const cJSON *root,
                                           bjq_media_ice_server_t out_servers[BJQ_MEDIA_MAX_ICE_SERVERS])
{
    memset(out_servers, 0, BJQ_MEDIA_MAX_ICE_SERVERS * sizeof(bjq_media_ice_server_t));
    const cJSON *arr = cJSON_GetObjectItemCaseSensitive(root, "ice_servers");
    if (!cJSON_IsArray(arr)) {
        return 0U;
    }

    size_t count = 0U;
    int arr_len = cJSON_GetArraySize(arr);
    for (int i = 0; i < arr_len && count < BJQ_MEDIA_MAX_ICE_SERVERS; ++i) {
        const cJSON *item = cJSON_GetArrayItem(arr, i);
        if (!cJSON_IsObject(item)) {
            continue;
        }

        const char *url_str = NULL;
        const cJSON *urls = cJSON_GetObjectItemCaseSensitive(item, "urls");
        if (cJSON_IsString(urls) && urls->valuestring != NULL && urls->valuestring[0] != '\0') {
            url_str = urls->valuestring;
        } else if (cJSON_IsArray(urls) && cJSON_GetArraySize(urls) > 0) {
            const cJSON *first = cJSON_GetArrayItem(urls, 0);
            if (cJSON_IsString(first) && first->valuestring != NULL && first->valuestring[0] != '\0') {
                url_str = first->valuestring;
            }
        } else {
            const cJSON *url = cJSON_GetObjectItemCaseSensitive(item, "url");
            if (cJSON_IsString(url) && url->valuestring != NULL && url->valuestring[0] != '\0') {
                url_str = url->valuestring;
            }
        }

        if (url_str == NULL) {
            continue;
        }

        (void)snprintf(out_servers[count].url, sizeof(out_servers[count].url), "%s", url_str);
        const cJSON *user = cJSON_GetObjectItemCaseSensitive(item, "username");
        if (cJSON_IsString(user) && user->valuestring != NULL) {
            (void)snprintf(out_servers[count].username, sizeof(out_servers[count].username), "%s", user->valuestring);
        }
        const cJSON *cred = cJSON_GetObjectItemCaseSensitive(item, "credential");
        if (cJSON_IsString(cred) && cred->valuestring != NULL) {
            (void)snprintf(out_servers[count].credential, sizeof(out_servers[count].credential), "%s",
                           cred->valuestring);
        }
        count++;
    }
    return count;
}

static int media_webrtc_on_state(esp_peer_state_t state, void *ctx)
{
    (void)ctx;

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        if (state == ESP_PEER_STATE_CONNECTED) {
            s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ACTIVE;
            s_ctx.peer_connected = true;
            media_rearm_idle_timer_locked();
            ESP_LOGI(TAG, "WebRTC peer connected (session=%s)", s_ctx.active_session_id);
        } else if ((state == ESP_PEER_STATE_DISCONNECTED) || (state == ESP_PEER_STATE_CLOSED) ||
                   (state == ESP_PEER_STATE_CONNECT_FAILED)) {
            s_ctx.peer_connected = false;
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
    char session_id[BJQ_MEDIA_SESSION_ID_MAX_LEN] = {0};
    esp_peer_role_t role = ESP_PEER_ROLE_CONTROLLING;

    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(100)) == pdTRUE) {
        send_cb = s_ctx.webrtc_send_cb;
        send_ctx = s_ctx.webrtc_send_ctx;
        role = s_ctx.peer_role;
        (void)snprintf(session_id, sizeof(session_id), "%s", s_ctx.active_session_id);
        xSemaphoreGive(s_ctx.lock);
    }

    if (send_cb == NULL) {
        ESP_LOGD(TAG, "Dropping outbound WebRTC signal (%d bytes): no transport callback registered", msg->size);
        return 0;
    }

    char *raw_text = (char *)malloc((size_t)msg->size + 1U);
    if (raw_text == NULL) {
        return 0;
    }
    memcpy(raw_text, msg->data, (size_t)msg->size);
    raw_text[msg->size] = '\0';

    cJSON *root = cJSON_CreateObject();
    if (root != NULL) {
        if (msg->type == ESP_PEER_MSG_TYPE_CANDIDATE) {
            (void)cJSON_AddStringToObject(root, "type", "candidate");
            (void)cJSON_AddStringToObject(root, "session_id", session_id);
            (void)cJSON_AddStringToObject(root, "candidate", media_normalize_candidate(raw_text));
        } else {
            (void)cJSON_AddStringToObject(root, "type", (role == ESP_PEER_ROLE_CONTROLLING) ? "offer" : "answer");
            (void)cJSON_AddStringToObject(root, "session_id", session_id);
            (void)cJSON_AddStringToObject(root, "sdp", raw_text);
        }

        char *json_str = cJSON_PrintUnformatted(root);
        if (json_str != NULL) {
            esp_err_t err = send_cb(json_str, strlen(json_str), send_ctx);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "Outbound WebRTC signaling send failed: %s", esp_err_to_name(err));
            }
            cJSON_free(json_str);
        }
        cJSON_Delete(root);
    }

    free(raw_text);
    return 0;
}

static int media_webrtc_on_audio_data(esp_peer_audio_frame_t *frame, void *ctx)
{
    (void)ctx;
    if ((frame == NULL) || (frame->data == NULL) || (frame->size <= 0)) {
        return 0;
    }

    if (!s_ctx.audio_ready || (s_ctx.codec_dev == NULL)) {
        s_ctx.audio_frames_recv++;
        return 0;
    }

    uint32_t sample_rate = s_ctx.config.audio_sample_rate_hz;
    size_t repeat = (sample_rate >= 16000U) ? 2U : 1U;
    int16_t pcm_chunk[BJQ_MEDIA_G711_FRAME_SAMPLES * 2U];

    int offset = 0;
    while (offset < frame->size && !s_ctx.webrtc_stop_requested) {
        size_t chunk_in = (size_t)(frame->size - offset);
        if (chunk_in > BJQ_MEDIA_G711_FRAME_SAMPLES) {
            chunk_in = BJQ_MEDIA_G711_FRAME_SAMPLES;
        }
        size_t out_samples = 0U;
        for (size_t i = 0U; i < chunk_in; ++i) {
            int16_t sample = media_alaw_to_pcm16(frame->data[offset + (int)i]);
            for (size_t r = 0U; r < repeat; ++r) {
                pcm_chunk[out_samples++] = sample;
            }
        }
        (void)esp_codec_dev_write(s_ctx.codec_dev, pcm_chunk, (int)(out_samples * sizeof(int16_t)));
        offset += (int)chunk_in;
    }

    s_ctx.audio_frames_recv++;
    return 0;
}

static void media_webrtc_video_task(void *arg)
{
    (void)arg;
    uint32_t pts_ms = 0U;

    while (!s_ctx.webrtc_stop_requested && !s_ctx.webrtc_idle_expired) {
        if (!s_ctx.peer_connected || !s_ctx.camera_ready) {
            vTaskDelay(pdMS_TO_TICKS(50));
            continue;
        }

        esp_peer_handle_t peer = NULL;
        if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            peer = s_ctx.peer_handle;
            xSemaphoreGive(s_ctx.lock);
        }
        if (peer == NULL) {
            break;
        }

        camera_fb_t *fb = esp_camera_fb_get();
        if ((fb != NULL) && (fb->buf != NULL) && (fb->len > 0U)) {
            esp_peer_video_frame_t vframe = {
                .pts = pts_ms,
                .data = fb->buf,
                .size = (int)fb->len,
            };
            if (esp_peer_send_video(peer, &vframe) == ESP_PEER_ERR_NONE) {
                s_ctx.video_frames_sent++;
            }
            esp_camera_fb_return(fb);
            pts_ms += BJQ_MEDIA_VIDEO_FRAME_PERIOD_MS;
        } else if (fb != NULL) {
            esp_camera_fb_return(fb);
        }

        vTaskDelay(pdMS_TO_TICKS(BJQ_MEDIA_VIDEO_FRAME_PERIOD_MS));
    }

    s_ctx.video_task_running = false;
    s_ctx.video_task = NULL;
    vTaskDelete(NULL);
}

static void media_webrtc_audio_task(void *arg)
{
    (void)arg;
    uint32_t pts_ms = 0U;
    uint32_t sample_rate = s_ctx.config.audio_sample_rate_hz;
    size_t decimate = (sample_rate >= 16000U) ? 2U : 1U;
    int16_t pcm_in[BJQ_MEDIA_G711_FRAME_SAMPLES * 2U];
    uint8_t alaw_out[BJQ_MEDIA_G711_FRAME_SAMPLES];

    while (!s_ctx.webrtc_stop_requested && !s_ctx.webrtc_idle_expired) {
        if (!s_ctx.peer_connected || !s_ctx.audio_ready || (s_ctx.codec_dev == NULL)) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }

        esp_peer_handle_t peer = NULL;
        if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(50)) == pdTRUE) {
            peer = s_ctx.peer_handle;
            xSemaphoreGive(s_ctx.lock);
        }
        if (peer == NULL) {
            break;
        }

        size_t samples_to_read = BJQ_MEDIA_G711_FRAME_SAMPLES * decimate;
        int ret = esp_codec_dev_read(s_ctx.codec_dev, pcm_in, (int)(samples_to_read * sizeof(int16_t)));
        if (ret == ESP_CODEC_DEV_OK) {
            for (size_t i = 0U; i < BJQ_MEDIA_G711_FRAME_SAMPLES; ++i) {
                alaw_out[i] = media_pcm16_to_alaw(pcm_in[i * decimate]);
            }
            esp_peer_audio_frame_t aframe = {
                .pts = pts_ms,
                .data = alaw_out,
                .size = (int)sizeof(alaw_out),
            };
            if (esp_peer_send_audio(peer, &aframe) == ESP_PEER_ERR_NONE) {
                s_ctx.audio_frames_sent++;
            }
            pts_ms += 20U;
        } else {
            vTaskDelay(pdMS_TO_TICKS(20));
        }
    }

    s_ctx.audio_task_running = false;
    s_ctx.audio_task = NULL;
    vTaskDelete(NULL);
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

    s_ctx.peer_connected = false;
    s_ctx.webrtc_stop_requested = true;

    /* Wait for Core 1 media capture tasks to release camera/codec/peer handles cleanly. */
    for (int i = 0; i < 50 && (s_ctx.video_task_running || s_ctx.audio_task_running); ++i) {
        vTaskDelay(pdMS_TO_TICKS(20));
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
        media_clear_ice_servers_locked();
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
        media_clear_ice_servers_locked();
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
    out_status->video_frames_sent = s_ctx.video_frames_sent;
    out_status->audio_frames_sent = s_ctx.audio_frames_sent;
    out_status->audio_frames_recv = s_ctx.audio_frames_recv;
    out_status->ice_server_count = s_ctx.ice_server_count;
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

esp_err_t bjq_media_svc_start_webrtc_with_ice(const char *session_id, const bjq_media_ice_server_t *ice_servers,
                                              size_t ice_server_count, bool controlling)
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
    s_ctx.peer_connected = false;
    s_ctx.webrtc_stop_requested = false;
    s_ctx.webrtc_idle_expired = false;
    s_ctx.peer_role = controlling ? ESP_PEER_ROLE_CONTROLLING : ESP_PEER_ROLE_CONTROLLED;
    (void)snprintf(s_ctx.active_session_id, sizeof(s_ctx.active_session_id), "%s",
                   (session_id != NULL && session_id[0] != '\0') ? session_id : "intercom");

    media_clear_ice_servers_locked();
    if (ice_servers != NULL && ice_server_count > 0U) {
        size_t count = (ice_server_count > BJQ_MEDIA_MAX_ICE_SERVERS) ? BJQ_MEDIA_MAX_ICE_SERVERS : ice_server_count;
        for (size_t i = 0U; i < count; ++i) {
            if (ice_servers[i].url[0] == '\0') {
                continue;
            }
            uint8_t idx = s_ctx.ice_server_count;
            s_ctx.ice_servers_storage[idx] = ice_servers[i];
            s_ctx.ice_servers_storage[idx].url[BJQ_MEDIA_ICE_URL_MAX_LEN - 1U] = '\0';
            s_ctx.ice_servers_storage[idx].username[BJQ_MEDIA_ICE_CRED_MAX_LEN - 1U] = '\0';
            s_ctx.ice_servers_storage[idx].credential[BJQ_MEDIA_ICE_CRED_MAX_LEN - 1U] = '\0';
            s_ctx.ice_servers_peer[idx].stun_url = s_ctx.ice_servers_storage[idx].url;
            s_ctx.ice_servers_peer[idx].user =
                (s_ctx.ice_servers_storage[idx].username[0] != '\0') ? s_ctx.ice_servers_storage[idx].username : NULL;
            s_ctx.ice_servers_peer[idx].psw = (s_ctx.ice_servers_storage[idx].credential[0] != '\0')
                                                  ? s_ctx.ice_servers_storage[idx].credential
                                                  : NULL;
            s_ctx.ice_server_count++;
        }
    }

    /* Attempt camera power-up; continue audio/data session even if camera absent on bench. */
    (void)media_camera_start_locked();

    esp_peer_cfg_t peer_cfg = {
        .server_lists = (s_ctx.ice_server_count > 0U) ? s_ctx.ice_servers_peer : NULL,
        .server_num = s_ctx.ice_server_count,
        .role = s_ctx.peer_role,
        .audio_dir = ESP_PEER_MEDIA_DIR_SEND_RECV,
        .audio_info =
            {
                .codec = ESP_PEER_AUDIO_CODEC_G711A,
                .sample_rate = 8000,
                .channel = 1,
            },
        .video_dir = ESP_PEER_MEDIA_DIR_SEND_ONLY,
        .video_info =
            {
                .codec = ESP_PEER_VIDEO_CODEC_MJPEG,
                .width = 640,
                .height = 480,
                .fps = 10,
            },
        .enable_data_channel = true,
        .on_state = media_webrtc_on_state,
        .on_msg = media_webrtc_on_msg,
        .on_audio_data = media_webrtc_on_audio_data,
        .ctx = &s_ctx,
    };

    int peer_ret = esp_peer_open(&peer_cfg, esp_peer_get_default_impl(), &s_ctx.peer_handle);
    if ((peer_ret != ESP_PEER_ERR_NONE) || (s_ctx.peer_handle == NULL)) {
        ESP_LOGE(TAG, "esp_peer_open failed (ret=%d)", peer_ret);
        media_clear_ice_servers_locked();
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
        media_clear_ice_servers_locked();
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
        media_clear_ice_servers_locked();
        (void)bjq_lock_hal_set_audio_pa_enable(false);
        s_ctx.pa_enabled = false;
        (void)media_camera_stop_locked();
        s_ctx.webrtc_running = false;
        s_ctx.webrtc_state = BJQ_MEDIA_WEBRTC_ERROR;
        s_ctx.active_session_id[0] = '\0';
        xSemaphoreGive(s_ctx.lock);
        return ESP_ERR_NO_MEM;
    }

    if (s_ctx.camera_ready) {
        s_ctx.video_task_running = true;
        if (xTaskCreatePinnedToCore(media_webrtc_video_task, "cam_capture_task", BJQ_MEDIA_VIDEO_TASK_STACK, NULL,
                                    BJQ_MEDIA_VIDEO_TASK_PRIO, &s_ctx.video_task,
                                    BJQ_MEDIA_VIDEO_TASK_CORE) != pdPASS) {
            s_ctx.video_task_running = false;
            s_ctx.video_task = NULL;
            ESP_LOGW(TAG, "Failed to spawn cam_capture_task; continuing audio-only");
        }
    }

    if (s_ctx.audio_ready && (s_ctx.codec_dev != NULL)) {
        s_ctx.audio_task_running = true;
        if (xTaskCreatePinnedToCore(media_webrtc_audio_task, "audio_io_task", BJQ_MEDIA_AUDIO_TASK_STACK, NULL,
                                    BJQ_MEDIA_AUDIO_TASK_PRIO, &s_ctx.audio_task,
                                    BJQ_MEDIA_AUDIO_TASK_CORE) != pdPASS) {
            s_ctx.audio_task_running = false;
            s_ctx.audio_task = NULL;
            ESP_LOGW(TAG, "Failed to spawn audio_io_task; microphone uplink disabled");
        }
    }

    ESP_LOGI(TAG, "WebRTC intercom session started (session=%s, role=%s, ice=%u, cam=%s, audio=%s)",
             s_ctx.active_session_id, controlling ? "controlling" : "controlled", (unsigned)s_ctx.ice_server_count,
             s_ctx.camera_ready ? "on" : "stub", s_ctx.audio_ready ? "on" : "stub");
    xSemaphoreGive(s_ctx.lock);
    return ESP_OK;
}

esp_err_t bjq_media_svc_start_webrtc(const char *session_id)
{
    return bjq_media_svc_start_webrtc_with_ice(session_id, NULL, 0U, true);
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

static esp_err_t media_feed_peer_msg(esp_peer_msg_type_t msg_type, const char *text)
{
    if ((text == NULL) || (text[0] == '\0')) {
        return ESP_ERR_INVALID_ARG;
    }

    size_t text_len = strlen(text);
    char *copy = (char *)malloc(text_len + 1U);
    if (copy == NULL) {
        return ESP_ERR_NO_MEM;
    }
    memcpy(copy, text, text_len + 1U);

    esp_err_t err = ESP_OK;
    if (xSemaphoreTake(s_ctx.lock, pdMS_TO_TICKS(200)) == pdTRUE) {
        if (s_ctx.peer_handle == NULL) {
            err = ESP_ERR_INVALID_STATE;
        } else {
            esp_peer_msg_t peer_msg = {
                .type = msg_type,
                .data = (uint8_t *)copy,
                .size = (int)text_len,
            };
            int peer_ret = esp_peer_send_msg(s_ctx.peer_handle, &peer_msg);
            if (peer_ret != ESP_PEER_ERR_NONE) {
                ESP_LOGW(TAG, "esp_peer_send_msg(type=%d) failed (ret=%d)", (int)msg_type, peer_ret);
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

static esp_err_t media_feed_candidates_array(const cJSON *root)
{
    const cJSON *cands = cJSON_GetObjectItemCaseSensitive(root, "candidates");
    if (!cJSON_IsArray(cands)) {
        return ESP_OK;
    }

    esp_err_t last_err = ESP_OK;
    int arr_len = cJSON_GetArraySize(cands);
    for (int i = 0; i < arr_len; ++i) {
        const cJSON *item = cJSON_GetArrayItem(cands, i);
        const char *cand_str = NULL;
        if (cJSON_IsString(item) && item->valuestring != NULL) {
            cand_str = item->valuestring;
        } else if (cJSON_IsObject(item)) {
            const cJSON *inner = cJSON_GetObjectItemCaseSensitive(item, "candidate");
            if (cJSON_IsString(inner) && inner->valuestring != NULL) {
                cand_str = inner->valuestring;
            }
        }

        const char *norm = media_normalize_candidate(cand_str);
        if ((norm != NULL) && (norm[0] != '\0')) {
            esp_err_t err = media_feed_peer_msg(ESP_PEER_MSG_TYPE_CANDIDATE, norm);
            if (err != ESP_OK) {
                last_err = err;
            }
        }
    }
    return last_err;
}

esp_err_t bjq_media_svc_handle_webrtc_signal(const char *payload, size_t payload_len)
{
    if ((payload == NULL) || (payload_len == 0U)) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    /* Skip leading whitespace to detect Bojaqu JSON signaling envelope vs legacy raw SDP/ICE. */
    size_t start_idx = 0U;
    while (start_idx < payload_len && (payload[start_idx] == ' ' || payload[start_idx] == '\t' ||
                                       payload[start_idx] == '\r' || payload[start_idx] == '\n')) {
        start_idx++;
    }
    if (start_idx >= payload_len) {
        return ESP_ERR_INVALID_ARG;
    }

    if (payload[start_idx] != '{') {
        char *raw = (char *)malloc((payload_len - start_idx) + 1U);
        if (raw == NULL) {
            return ESP_ERR_NO_MEM;
        }
        memcpy(raw, payload + start_idx, payload_len - start_idx);
        raw[payload_len - start_idx] = '\0';

        esp_peer_msg_type_t msg_type = ESP_PEER_MSG_TYPE_SDP;
        const char *text = raw;
        if ((strstr(raw, "candidate:") != NULL) && (strstr(raw, "v=0") == NULL)) {
            msg_type = ESP_PEER_MSG_TYPE_CANDIDATE;
            text = media_normalize_candidate(raw);
        }
        esp_err_t raw_err = media_feed_peer_msg(msg_type, text);
        free(raw);
        return raw_err;
    }

    cJSON *root = cJSON_ParseWithLength(payload + start_idx, payload_len - start_idx);
    if (!cJSON_IsObject(root)) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    const cJSON *type_item = cJSON_GetObjectItemCaseSensitive(root, "type");
    if (!cJSON_IsString(type_item) || (type_item->valuestring == NULL) || (type_item->valuestring[0] == '\0')) {
        cJSON_Delete(root);
        return ESP_ERR_INVALID_ARG;
    }

    const cJSON *sess_item = cJSON_GetObjectItemCaseSensitive(root, "session_id");
    const char *session_id =
        (cJSON_IsString(sess_item) && sess_item->valuestring != NULL) ? sess_item->valuestring : NULL;
    esp_err_t err = ESP_OK;

    if (strcmp(type_item->valuestring, "start") == 0) {
        bjq_media_ice_server_t ice_servers[BJQ_MEDIA_MAX_ICE_SERVERS];
        size_t ice_count = media_parse_ice_servers_json(root, ice_servers);
        const cJSON *role_item = cJSON_GetObjectItemCaseSensitive(root, "role");
        bool controlling = true;
        if (cJSON_IsString(role_item) && role_item->valuestring != NULL &&
            strcmp(role_item->valuestring, "controlled") == 0) {
            controlling = false;
        }
        err = bjq_media_svc_start_webrtc_with_ice(session_id, ice_servers, ice_count, controlling);
        mbedtls_platform_zeroize(ice_servers, sizeof(ice_servers));
    } else if ((strcmp(type_item->valuestring, "hangup") == 0) || (strcmp(type_item->valuestring, "stop") == 0)) {
        err = bjq_media_svc_stop_webrtc();
    } else if (strcmp(type_item->valuestring, "offer") == 0) {
        const cJSON *sdp = cJSON_GetObjectItemCaseSensitive(root, "sdp");
        if (!cJSON_IsString(sdp) || (sdp->valuestring == NULL) || (sdp->valuestring[0] == '\0')) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            if (!bjq_media_svc_is_intercom_active()) {
                bjq_media_ice_server_t ice_servers[BJQ_MEDIA_MAX_ICE_SERVERS];
                size_t ice_count = media_parse_ice_servers_json(root, ice_servers);
                err = bjq_media_svc_start_webrtc_with_ice(session_id, ice_servers, ice_count, false);
                mbedtls_platform_zeroize(ice_servers, sizeof(ice_servers));
            }
            if (err == ESP_OK) {
                err = media_feed_peer_msg(ESP_PEER_MSG_TYPE_SDP, sdp->valuestring);
            }
            if (err == ESP_OK) {
                err = media_feed_candidates_array(root);
            }
        }
    } else if (strcmp(type_item->valuestring, "answer") == 0) {
        const cJSON *sdp = cJSON_GetObjectItemCaseSensitive(root, "sdp");
        if (!cJSON_IsString(sdp) || (sdp->valuestring == NULL) || (sdp->valuestring[0] == '\0')) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            err = media_feed_peer_msg(ESP_PEER_MSG_TYPE_SDP, sdp->valuestring);
            if (err == ESP_OK) {
                err = media_feed_candidates_array(root);
            }
        }
    } else if (strcmp(type_item->valuestring, "candidate") == 0) {
        const cJSON *cand_item = cJSON_GetObjectItemCaseSensitive(root, "candidate");
        const char *cand_str = NULL;
        if (cJSON_IsString(cand_item) && cand_item->valuestring != NULL) {
            cand_str = cand_item->valuestring;
        } else if (cJSON_IsObject(cand_item)) {
            const cJSON *inner = cJSON_GetObjectItemCaseSensitive(cand_item, "candidate");
            if (cJSON_IsString(inner) && inner->valuestring != NULL) {
                cand_str = inner->valuestring;
            }
        }
        const char *norm = media_normalize_candidate(cand_str);
        if ((norm == NULL) || (norm[0] == '\0')) {
            err = ESP_ERR_INVALID_ARG;
        } else {
            err = media_feed_peer_msg(ESP_PEER_MSG_TYPE_CANDIDATE, norm);
        }
    } else {
        err = ESP_ERR_NOT_SUPPORTED;
    }

    cJSON_Delete(root);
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
