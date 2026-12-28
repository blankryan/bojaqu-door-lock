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
#include <string.h>
#include <time.h>

#include "sdkconfig.h"

#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_netif_sntp.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
#include "esp_crt_bundle.h"
#endif
#include "mbedtls/platform_util.h"
#include "psa/crypto.h"

#include "mqtt_client.h"
#include "network_provisioning/manager.h"
#if CONFIG_BT_ENABLED
#include "network_provisioning/scheme_ble.h"
#endif

#include "bjq_lock_core.h"
#include "bjq_comms_mgr.h"

#define BJQ_COMMS_TOPIC_MAX_LEN (128U)
#define BJQ_COMMS_URI_MAX_LEN (160U)
#define BJQ_COMMS_BLE_NAME_MAX_LEN (32U)
#define BJQ_COMMS_JSON_BUF_LEN (256U)
#define BJQ_COMMS_LOCK_CMD_TIMEOUT_MS (250U)
#define BJQ_COMMS_MIN_VALID_EPOCH (1700000000LL)
#define BJQ_COMMS_SNTP_SERVER "pool.ntp.org"

static const char *TAG = "bjq_comms_mgr";

typedef struct {
    bool initialized;
    bool started;
    bool wifi_initialized;
    bool sntp_initialized;
    bool prov_mgr_initialized;
    bool events_registered;
    bool mqtt_started;

    SemaphoreHandle_t mutex;
    esp_netif_t *sta_netif;
    esp_mqtt_client_handle_t mqtt_client;

    bjq_comms_state_t state;
    bool wifi_provisioned;
    bool wifi_connected;
    bool mqtt_connected;
    bool ble_prov_active;
    bool ble_gatt_active;
    bool time_synced;

    char device_id[BJQ_COMMS_DEVICE_ID_MAX_LEN];
    char broker_uri[BJQ_COMMS_URI_MAX_LEN];
    char ble_service_name[BJQ_COMMS_BLE_NAME_MAX_LEN];
    const char *client_cert_pem;
    const char *client_key_pem;
    const char *broker_ca_pem;

    const uint8_t *ble_sec2_salt;
    size_t ble_sec2_salt_len;
    const uint8_t *ble_sec2_verifier;
    size_t ble_sec2_verifier_len;
#if CONFIG_BT_ENABLED && CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_2
    network_prov_security2_params_t sec2_params;
#endif

    uint32_t remote_unlock_max_ttl_s;
    uint32_t ble_nonce_ttl_s;

    char topic_status[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_state[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_events[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_ack[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_cmd_lock[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_cmd_rfid_sync[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_cmd_webrtc[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_evt_webrtc[BJQ_COMMS_TOPIC_MAX_LEN];
    char topic_cmd_ota[BJQ_COMMS_TOPIC_MAX_LEN];

    char replay_cache[BJQ_COMMS_REPLAY_CACHE_SIZE][BJQ_COMMS_REQUEST_ID_MAX_LEN];
    size_t replay_head;

    bool ble_key_configured;
    char ble_key_id[BJQ_COMMS_BLE_KEY_ID_MAX_LEN];
    uint8_t ble_offline_key[BJQ_COMMS_BLE_KEY_LEN];
    bool ble_nonce_valid;
    uint8_t ble_active_nonce[BJQ_COMMS_BLE_NONCE_LEN];
    int64_t ble_nonce_expiry_us;

    bjq_comms_webrtc_sig_cb_t webrtc_sig_cb;
    void *webrtc_sig_ctx;
    bjq_comms_rfid_sync_cb_t rfid_sync_cb;
    void *rfid_sync_ctx;
    bjq_comms_ota_cmd_cb_t ota_cmd_cb;
    void *ota_cmd_ctx;
    bjq_comms_sig_verify_cb_t sig_verify_cb;
    void *sig_verify_ctx;
} bjq_comms_ctx_t;

static bjq_comms_ctx_t s_ctx;

static void comms_copy_str(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    (void)snprintf(dst, dst_size, "%s", src);
}

static bool comms_topic_equals(const char *topic, int topic_len, const char *expected)
{
    if (topic == NULL || topic_len <= 0 || expected == NULL) {
        return false;
    }
    size_t expected_len = strlen(expected);
    if ((size_t)topic_len != expected_len) {
        return false;
    }
    return memcmp(topic, expected, expected_len) == 0;
}

static bool comms_replay_contains_locked(const char *request_id)
{
    for (size_t i = 0U; i < BJQ_COMMS_REPLAY_CACHE_SIZE; ++i) {
        if (s_ctx.replay_cache[i][0] != '\0' && strcmp(s_ctx.replay_cache[i], request_id) == 0) {
            return true;
        }
    }
    return false;
}

static void comms_replay_record_locked(const char *request_id)
{
    comms_copy_str(s_ctx.replay_cache[s_ctx.replay_head], sizeof(s_ctx.replay_cache[0]), request_id);
    s_ctx.replay_head = (s_ctx.replay_head + 1U) % BJQ_COMMS_REPLAY_CACHE_SIZE;
}

static void comms_sntp_sync_cb(struct timeval *tv)
{
    (void)tv;
    if (s_ctx.mutex != NULL && xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ctx.time_synced = true;
        xSemaphoreGive(s_ctx.mutex);
    }
    ESP_LOGI(TAG, "SNTP UTC time synchronized");
}

static esp_err_t comms_mqtt_publish_raw(const char *topic, const char *payload, size_t payload_len, int qos, int retain)
{
    if (topic == NULL || payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    esp_mqtt_client_handle_t client = NULL;
    bool connected = false;
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        client = s_ctx.mqtt_client;
        connected = s_ctx.mqtt_connected;
        xSemaphoreGive(s_ctx.mutex);
    }

    if (client == NULL || !connected) {
        return ESP_ERR_INVALID_STATE;
    }

    int msg_id = esp_mqtt_client_publish(client, topic, payload, (int)payload_len, qos, retain);
    if (msg_id < 0) {
        ESP_LOGW(TAG, "MQTT publish failed for topic %s", topic);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static void comms_mqtt_event_handler(void *handler_args, esp_event_base_t base, int32_t event_id, void *event_data)
{
    (void)handler_args;
    (void)base;

    esp_mqtt_event_handle_t event = (esp_mqtt_event_handle_t)event_data;
    if (event == NULL) {
        return;
    }

    switch ((esp_mqtt_event_id_t)event_id) {
    case MQTT_EVENT_CONNECTED: {
        if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_ctx.mqtt_connected = true;
            s_ctx.state = BJQ_COMMS_STATE_ONLINE;
            xSemaphoreGive(s_ctx.mutex);
        }
        ESP_LOGI(TAG, "MQTTS connected to broker");
        (void)esp_mqtt_client_subscribe(event->client, s_ctx.topic_cmd_lock, 1);
        (void)esp_mqtt_client_subscribe(event->client, s_ctx.topic_cmd_rfid_sync, 1);
        (void)esp_mqtt_client_subscribe(event->client, s_ctx.topic_cmd_webrtc, 1);
        (void)esp_mqtt_client_subscribe(event->client, s_ctx.topic_cmd_ota, 1);
        static const char online_msg[] = "{\"online\":true}";
        (void)esp_mqtt_client_publish(event->client, s_ctx.topic_status, online_msg, (int)(sizeof(online_msg) - 1U), 1,
                                      1);
        break;
    }

    case MQTT_EVENT_DISCONNECTED: {
        if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_ctx.mqtt_connected = false;
            if (!s_ctx.ble_prov_active) {
                s_ctx.state = s_ctx.wifi_connected ? BJQ_COMMS_STATE_CONNECTING : BJQ_COMMS_STATE_OFFLINE;
            }
            xSemaphoreGive(s_ctx.mutex);
        }
        ESP_LOGW(TAG, "MQTTS disconnected");
        break;
    }

    case MQTT_EVENT_DATA: {
        if (comms_topic_equals(event->topic, event->topic_len, s_ctx.topic_cmd_webrtc)) {
            bjq_comms_webrtc_sig_cb_t cb = NULL;
            void *cb_ctx = NULL;
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                cb = s_ctx.webrtc_sig_cb;
                cb_ctx = s_ctx.webrtc_sig_ctx;
                xSemaphoreGive(s_ctx.mutex);
            }
            if (cb != NULL && event->data != NULL && event->data_len > 0) {
                cb(event->data, (size_t)event->data_len, cb_ctx);
            }
        } else if (comms_topic_equals(event->topic, event->topic_len, s_ctx.topic_cmd_rfid_sync)) {
            bjq_comms_rfid_sync_cb_t cb = NULL;
            void *cb_ctx = NULL;
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                cb = s_ctx.rfid_sync_cb;
                cb_ctx = s_ctx.rfid_sync_ctx;
                xSemaphoreGive(s_ctx.mutex);
            }
            if (cb != NULL && event->data != NULL && event->data_len > 0) {
                cb(event->data, (size_t)event->data_len, cb_ctx);
            }
        } else if (comms_topic_equals(event->topic, event->topic_len, s_ctx.topic_cmd_ota)) {
            bjq_comms_ota_cmd_cb_t cb = NULL;
            void *cb_ctx = NULL;
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                cb = s_ctx.ota_cmd_cb;
                cb_ctx = s_ctx.ota_cmd_ctx;
                xSemaphoreGive(s_ctx.mutex);
            }
            if (cb != NULL && event->data != NULL && event->data_len > 0) {
                cb(event->data, (size_t)event->data_len, cb_ctx);
            }
        } else if (comms_topic_equals(event->topic, event->topic_len, s_ctx.topic_cmd_lock)) {
            ESP_LOGI(TAG, "Received cmd/lock payload (%d bytes); JSON envelope parser stub pending", event->data_len);
        } else {
            ESP_LOGD(TAG, "Ignoring unhandled MQTT topic (%d bytes)", event->topic_len);
        }
        break;
    }

    case MQTT_EVENT_ERROR:
        ESP_LOGE(TAG, "MQTTS client error event");
        break;

    default:
        break;
    }
}

static esp_err_t comms_ensure_mqtt_started_locked(void)
{
    if (s_ctx.mqtt_started) {
        return ESP_OK;
    }

    if (s_ctx.mqtt_client == NULL) {
        static const char lwt_msg[] = "{\"online\":false}";
        esp_mqtt_client_config_t mqtt_cfg = {
            .broker =
                {
                    .address =
                        {
                            .uri = s_ctx.broker_uri,
                        },
                    .verification =
                        {
                            .certificate = s_ctx.broker_ca_pem,
#if CONFIG_MBEDTLS_CERTIFICATE_BUNDLE
                            .crt_bundle_attach = (s_ctx.broker_ca_pem == NULL) ? esp_crt_bundle_attach : NULL,
#endif
                        },
                },
            .credentials =
                {
                    .client_id = s_ctx.device_id,
                    .authentication =
                        {
                            .certificate = s_ctx.client_cert_pem,
                            .key = s_ctx.client_key_pem,
                        },
                },
            .session =
                {
                    .last_will =
                        {
                            .topic = s_ctx.topic_status,
                            .msg = lwt_msg,
                            .msg_len = (int)(sizeof(lwt_msg) - 1U),
                            .qos = 1,
                            .retain = 1,
                        },
                },
        };

        s_ctx.mqtt_client = esp_mqtt_client_init(&mqtt_cfg);
        if (s_ctx.mqtt_client == NULL) {
            ESP_LOGE(TAG, "esp_mqtt_client_init failed");
            return ESP_ERR_NO_MEM;
        }

        esp_err_t reg_err =
            esp_mqtt_client_register_event(s_ctx.mqtt_client, MQTT_EVENT_ANY, comms_mqtt_event_handler, NULL);
        if (reg_err != ESP_OK) {
            (void)esp_mqtt_client_destroy(s_ctx.mqtt_client);
            s_ctx.mqtt_client = NULL;
            return reg_err;
        }
    }

    esp_err_t err = esp_mqtt_client_start(s_ctx.mqtt_client);
    if (err == ESP_OK) {
        s_ctx.mqtt_started = true;
    }
    return err;
}

static void comms_net_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;

    if (event_base == WIFI_EVENT) {
        if (event_id == WIFI_EVENT_STA_START) {
            bool should_connect = false;
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                should_connect = s_ctx.started && s_ctx.wifi_provisioned;
                xSemaphoreGive(s_ctx.mutex);
            }
            if (should_connect) {
                (void)esp_wifi_connect();
            }
        } else if (event_id == WIFI_EVENT_STA_DISCONNECTED) {
            bool should_retry = false;
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_ctx.wifi_connected = false;
                if (!s_ctx.ble_prov_active) {
                    s_ctx.state = BJQ_COMMS_STATE_OFFLINE;
                }
                should_retry = s_ctx.started && s_ctx.wifi_provisioned;
                xSemaphoreGive(s_ctx.mutex);
            }
            ESP_LOGW(TAG, "Wi-Fi STA disconnected");
            if (should_retry) {
                (void)esp_wifi_connect();
            }
        }
    } else if (event_base == IP_EVENT && event_id == IP_EVENT_STA_GOT_IP) {
        ip_event_got_ip_t *got_ip = (ip_event_got_ip_t *)event_data;
        if (got_ip != NULL) {
            ESP_LOGI(TAG, "Wi-Fi STA obtained IP: " IPSTR, IP2STR(&got_ip->ip_info.ip));
        }
        if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
            s_ctx.wifi_connected = true;
            if (!s_ctx.mqtt_connected) {
                s_ctx.state = BJQ_COMMS_STATE_CONNECTING;
            }
            esp_err_t mqtt_err = comms_ensure_mqtt_started_locked();
            if (mqtt_err != ESP_OK) {
                ESP_LOGW(TAG, "Failed to start MQTTS client: %s", esp_err_to_name(mqtt_err));
            }
            xSemaphoreGive(s_ctx.mutex);
        }
    } else if (event_base == NETWORK_PROV_EVENT) {
        switch (event_id) {
        case NETWORK_PROV_START:
            ESP_LOGI(TAG, "BLE network provisioning started");
            break;

        case NETWORK_PROV_WIFI_CRED_RECV:
            ESP_LOGI(TAG, "Wi-Fi credentials received via BLE provisioning");
            break;

        case NETWORK_PROV_WIFI_CRED_FAIL:
            ESP_LOGW(TAG, "BLE Wi-Fi provisioning failed to associate");
            break;

        case NETWORK_PROV_WIFI_CRED_SUCCESS:
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_ctx.wifi_provisioned = true;
                xSemaphoreGive(s_ctx.mutex);
            }
            ESP_LOGI(TAG, "BLE Wi-Fi provisioning succeeded");
            break;

        case NETWORK_PROV_END:
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_ctx.ble_prov_active = false;
                if (s_ctx.prov_mgr_initialized) {
                    network_prov_mgr_deinit();
                    s_ctx.prov_mgr_initialized = false;
                }
                s_ctx.ble_gatt_active = true;
                if (!s_ctx.mqtt_connected) {
                    s_ctx.state = s_ctx.wifi_connected ? BJQ_COMMS_STATE_CONNECTING : BJQ_COMMS_STATE_OFFLINE;
                }
                xSemaphoreGive(s_ctx.mutex);
            }
            ESP_LOGI(TAG, "BLE network provisioning ended; offline GATT service ready");
            break;

        default:
            break;
        }
    }
}

static void comms_lock_event_handler(void *arg, esp_event_base_t event_base, int32_t event_id, void *event_data)
{
    (void)arg;
    if (event_base != BJQ_LOCK_EVENT || event_data == NULL) {
        return;
    }

    char payload[BJQ_COMMS_JSON_BUF_LEN];
    int len = 0;

    switch ((bjq_lock_event_id_t)event_id) {
    case BJQ_LOCK_EVENT_STATE_CHANGED: {
        const bjq_lock_state_evt_t *evt = (const bjq_lock_state_evt_t *)event_data;
        len = snprintf(payload, sizeof(payload),
                       "{\"type\":\"lock_state\",\"state\":\"%s\",\"prev\":\"%s\",\"source\":\"%s\"}",
                       bjq_lock_state_name(evt->new_state), bjq_lock_state_name(evt->prev_state),
                       bjq_unlock_source_name(evt->source));
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_state(payload);
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    case BJQ_LOCK_EVENT_DOOR_SENSOR_CHANGED: {
        const bjq_lock_door_evt_t *evt = (const bjq_lock_door_evt_t *)event_data;
        len = snprintf(payload, sizeof(payload), "{\"type\":\"door_sensor\",\"door_open\":%s}",
                       evt->door_open ? "true" : "false");
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    case BJQ_LOCK_EVENT_DOORBELL_PRESSED: {
        len = snprintf(payload, sizeof(payload), "{\"type\":\"doorbell_pressed\"}");
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    case BJQ_LOCK_EVENT_TAMPER_ALERT: {
        const bjq_lock_tamper_evt_t *evt = (const bjq_lock_tamper_evt_t *)event_data;
        len = snprintf(payload, sizeof(payload), "{\"type\":\"tamper_alert\",\"active\":%s}",
                       evt->active ? "true" : "false");
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    case BJQ_LOCK_EVENT_ACCESS_RESULT: {
        const bjq_lock_access_result_evt_t *evt = (const bjq_lock_access_result_evt_t *)event_data;
        len = snprintf(payload, sizeof(payload),
                       "{\"type\":\"access_result\",\"granted\":%s,\"source\":\"%s\",\"fail_count\":%" PRIu8 "}",
                       evt->granted ? "true" : "false", bjq_unlock_source_name(evt->source), evt->fail_count);
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    case BJQ_LOCK_EVENT_OTA_STATUS: {
        const bjq_lock_ota_status_evt_t *evt = (const bjq_lock_ota_status_evt_t *)event_data;
        len = snprintf(payload, sizeof(payload), "{\"type\":\"ota_progress\",\"state\":%d,\"progress_pct\":%" PRIu8 "}",
                       (int)evt->state, evt->progress_pct);
        if (len > 0 && (size_t)len < sizeof(payload)) {
            (void)bjq_comms_mgr_publish_event(payload);
        }
        break;
    }

    default:
        break;
    }
}

static esp_err_t comms_init_topics(void)
{
    const char *id = s_ctx.device_id;
    int n = 0;

    n = snprintf(s_ctx.topic_status, sizeof(s_ctx.topic_status), "bojaqu/v1/locks/%s/status", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_status)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_state, sizeof(s_ctx.topic_state), "bojaqu/v1/locks/%s/state", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_state)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_events, sizeof(s_ctx.topic_events), "bojaqu/v1/locks/%s/events", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_events)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_ack, sizeof(s_ctx.topic_ack), "bojaqu/v1/locks/%s/ack", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_ack)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_cmd_lock, sizeof(s_ctx.topic_cmd_lock), "bojaqu/v1/locks/%s/cmd/lock", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_cmd_lock)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_cmd_rfid_sync, sizeof(s_ctx.topic_cmd_rfid_sync), "bojaqu/v1/locks/%s/cmd/rfid_sync", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_cmd_rfid_sync)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_cmd_webrtc, sizeof(s_ctx.topic_cmd_webrtc), "bojaqu/v1/locks/%s/cmd/webrtc_signal", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_cmd_webrtc)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_evt_webrtc, sizeof(s_ctx.topic_evt_webrtc), "bojaqu/v1/locks/%s/events/webrtc_signal", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_evt_webrtc)) {
        return ESP_ERR_INVALID_SIZE;
    }
    n = snprintf(s_ctx.topic_cmd_ota, sizeof(s_ctx.topic_cmd_ota), "bojaqu/v1/locks/%s/cmd/ota", id);
    if (n <= 0 || (size_t)n >= sizeof(s_ctx.topic_cmd_ota)) {
        return ESP_ERR_INVALID_SIZE;
    }
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_init(const bjq_comms_config_t *config)
{
    if (s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    memset(&s_ctx, 0, sizeof(s_ctx));
    s_ctx.mutex = xSemaphoreCreateMutex();
    if (s_ctx.mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    const char *device_id = CONFIG_BJQ_COMMS_DEFAULT_DEVICE_ID;
    const char *broker_uri = CONFIG_BJQ_COMMS_MQTT_BROKER_URI;
    if (config != NULL && config->device_id != NULL && config->device_id[0] != '\0') {
        device_id = config->device_id;
    }
    if (config != NULL && config->broker_uri != NULL && config->broker_uri[0] != '\0') {
        broker_uri = config->broker_uri;
    }

    comms_copy_str(s_ctx.device_id, sizeof(s_ctx.device_id), device_id);
    comms_copy_str(s_ctx.broker_uri, sizeof(s_ctx.broker_uri), broker_uri);

    if (config != NULL && config->ble_prov_service_name != NULL && config->ble_prov_service_name[0] != '\0') {
        comms_copy_str(s_ctx.ble_service_name, sizeof(s_ctx.ble_service_name), config->ble_prov_service_name);
    } else {
        (void)snprintf(s_ctx.ble_service_name, sizeof(s_ctx.ble_service_name), "%.16s%.15s",
                       CONFIG_BJQ_COMMS_BLE_PROV_PREFIX, s_ctx.device_id);
    }

    if (config != NULL) {
        s_ctx.client_cert_pem = config->client_cert_pem;
        s_ctx.client_key_pem = config->client_key_pem;
        s_ctx.broker_ca_pem = config->broker_ca_pem;
        s_ctx.ble_sec2_salt = config->ble_sec2_salt;
        s_ctx.ble_sec2_salt_len = config->ble_sec2_salt_len;
        s_ctx.ble_sec2_verifier = config->ble_sec2_verifier;
        s_ctx.ble_sec2_verifier_len = config->ble_sec2_verifier_len;
        s_ctx.remote_unlock_max_ttl_s = (config->remote_unlock_max_ttl_s > 0U)
                                            ? config->remote_unlock_max_ttl_s
                                            : (uint32_t)CONFIG_BJQ_COMMS_REMOTE_UNLOCK_MAX_TTL_S;
        s_ctx.ble_nonce_ttl_s =
            (config->ble_nonce_ttl_s > 0U) ? config->ble_nonce_ttl_s : (uint32_t)CONFIG_BJQ_COMMS_BLE_NONCE_TTL_S;
    } else {
        s_ctx.remote_unlock_max_ttl_s = (uint32_t)CONFIG_BJQ_COMMS_REMOTE_UNLOCK_MAX_TTL_S;
        s_ctx.ble_nonce_ttl_s = (uint32_t)CONFIG_BJQ_COMMS_BLE_NONCE_TTL_S;
    }

    esp_err_t topic_err = comms_init_topics();
    if (topic_err != ESP_OK) {
        vSemaphoreDelete(s_ctx.mutex);
        memset(&s_ctx, 0, sizeof(s_ctx));
        return topic_err;
    }

    s_ctx.state = BJQ_COMMS_STATE_STOPPED;
    s_ctx.initialized = true;
    ESP_LOGI(TAG, "Initialized bjq_comms_mgr (device_id=%s, max_ttl=%" PRIu32 "s)", s_ctx.device_id,
             s_ctx.remote_unlock_max_ttl_s);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_deinit(void)
{
    if (!s_ctx.initialized) {
        return ESP_OK;
    }

    (void)bjq_comms_mgr_stop();

    if (s_ctx.mqtt_client != NULL) {
        (void)esp_mqtt_client_destroy(s_ctx.mqtt_client);
        s_ctx.mqtt_client = NULL;
    }

    if (s_ctx.wifi_initialized) {
        (void)esp_wifi_deinit();
        s_ctx.wifi_initialized = false;
    }

    mbedtls_platform_zeroize(s_ctx.ble_offline_key, sizeof(s_ctx.ble_offline_key));
    mbedtls_platform_zeroize(s_ctx.ble_active_nonce, sizeof(s_ctx.ble_active_nonce));
    mbedtls_platform_zeroize(s_ctx.replay_cache, sizeof(s_ctx.replay_cache));

    SemaphoreHandle_t mtx = s_ctx.mutex;
    memset(&s_ctx, 0, sizeof(s_ctx));
    if (mtx != NULL) {
        vSemaphoreDelete(mtx);
    }
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_start(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (s_ctx.started) {
        return ESP_OK;
    }

    esp_err_t err = esp_netif_init();
    if (err != ESP_OK && err != ESP_ERR_INVALID_STATE) {
        ESP_LOGE(TAG, "esp_netif_init failed: %s", esp_err_to_name(err));
        return err;
    }

    s_ctx.sta_netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (s_ctx.sta_netif == NULL) {
        s_ctx.sta_netif = esp_netif_create_default_wifi_sta();
    }

    if (!s_ctx.wifi_initialized) {
        wifi_init_config_t wifi_cfg = WIFI_INIT_CONFIG_DEFAULT();
        err = esp_wifi_init(&wifi_cfg);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "esp_wifi_init failed: %s", esp_err_to_name(err));
            return err;
        }
        s_ctx.wifi_initialized = true;
    }

    if (!s_ctx.events_registered) {
        err = esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, comms_net_event_handler, NULL);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, comms_net_event_handler, NULL);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_event_handler_register(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, comms_net_event_handler, NULL);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_event_handler_register(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, comms_lock_event_handler, NULL);
        if (err != ESP_OK) {
            return err;
        }
        s_ctx.events_registered = true;
    }

    if (!s_ctx.sntp_initialized) {
        esp_sntp_config_t sntp_cfg = ESP_NETIF_SNTP_DEFAULT_CONFIG(BJQ_COMMS_SNTP_SERVER);
        sntp_cfg.wait_for_sync = false;
        sntp_cfg.start = true;
        sntp_cfg.sync_cb = comms_sntp_sync_cb;
        err = esp_netif_sntp_init(&sntp_cfg);
        if (err == ESP_OK) {
            s_ctx.sntp_initialized = true;
        } else {
            ESP_LOGW(TAG, "SNTP init warning: %s", esp_err_to_name(err));
        }
    }

    bool provisioned = false;
#if CONFIG_BT_ENABLED
    network_prov_mgr_config_t prov_cfg = {
        .scheme = network_prov_scheme_ble,
        .scheme_event_handler = NETWORK_PROV_EVENT_HANDLER_NONE,
    };
    err = network_prov_mgr_init(prov_cfg);
    if (err == ESP_OK) {
        s_ctx.prov_mgr_initialized = true;
        err = network_prov_mgr_is_wifi_provisioned(&provisioned);
        if (err != ESP_OK) {
            ESP_LOGW(TAG, "network_prov_mgr_is_wifi_provisioned failed: %s", esp_err_to_name(err));
            provisioned = false;
        }
    } else {
        ESP_LOGW(TAG, "network_prov_mgr_init failed: %s", esp_err_to_name(err));
    }
#endif

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ctx.started = true;
        s_ctx.wifi_provisioned = provisioned;
        s_ctx.ble_gatt_active = provisioned;
        s_ctx.state = provisioned ? BJQ_COMMS_STATE_CONNECTING : BJQ_COMMS_STATE_PROVISIONING;
        xSemaphoreGive(s_ctx.mutex);
    }

    if (provisioned) {
        if (s_ctx.prov_mgr_initialized) {
            network_prov_mgr_deinit();
            s_ctx.prov_mgr_initialized = false;
        }
        err = esp_wifi_set_mode(WIFI_MODE_STA);
        if (err != ESP_OK) {
            return err;
        }
        err = esp_wifi_start();
        if (err != ESP_OK) {
            return err;
        }
        ESP_LOGI(TAG, "Wi-Fi already provisioned; starting STA connection");
    } else {
        esp_err_t prov_err = bjq_comms_mgr_start_provisioning();
        if (prov_err != ESP_OK) {
            ESP_LOGW(TAG, "Deferred BLE provisioning startup (%s); offline access remains active",
                     esp_err_to_name(prov_err));
            if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
                s_ctx.state = BJQ_COMMS_STATE_OFFLINE;
                s_ctx.ble_gatt_active = true;
                xSemaphoreGive(s_ctx.mutex);
            }
        }
    }

    return ESP_OK;
}

esp_err_t bjq_comms_mgr_stop(void)
{
    if (!s_ctx.initialized) {
        return ESP_OK;
    }

    (void)bjq_comms_mgr_stop_provisioning();

    if (s_ctx.mqtt_client != NULL && s_ctx.mqtt_started) {
        (void)esp_mqtt_client_stop(s_ctx.mqtt_client);
        s_ctx.mqtt_started = false;
    }

    if (s_ctx.sntp_initialized) {
        esp_netif_sntp_deinit();
        s_ctx.sntp_initialized = false;
    }

    if (s_ctx.wifi_initialized) {
        (void)esp_wifi_stop();
    }

    if (s_ctx.events_registered) {
        (void)esp_event_handler_unregister(WIFI_EVENT, ESP_EVENT_ANY_ID, comms_net_event_handler);
        (void)esp_event_handler_unregister(IP_EVENT, IP_EVENT_STA_GOT_IP, comms_net_event_handler);
        (void)esp_event_handler_unregister(NETWORK_PROV_EVENT, ESP_EVENT_ANY_ID, comms_net_event_handler);
        (void)esp_event_handler_unregister(BJQ_LOCK_EVENT, ESP_EVENT_ANY_ID, comms_lock_event_handler);
        s_ctx.events_registered = false;
    }

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ctx.started = false;
        s_ctx.wifi_connected = false;
        s_ctx.mqtt_connected = false;
        s_ctx.ble_prov_active = false;
        s_ctx.ble_gatt_active = false;
        s_ctx.state = BJQ_COMMS_STATE_STOPPED;
        s_ctx.ble_nonce_valid = false;
        mbedtls_platform_zeroize(s_ctx.ble_active_nonce, sizeof(s_ctx.ble_active_nonce));
        xSemaphoreGive(s_ctx.mutex);
    }

    return ESP_OK;
}

esp_err_t bjq_comms_mgr_get_status(bjq_comms_status_t *out_status)
{
    if (out_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out_status, 0, sizeof(*out_status));
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        out_status->state = BJQ_COMMS_STATE_UNINITIALIZED;
        return ESP_OK;
    }

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        out_status->state = s_ctx.state;
        out_status->wifi_provisioned = s_ctx.wifi_provisioned;
        out_status->wifi_connected = s_ctx.wifi_connected;
        out_status->mqtt_connected = s_ctx.mqtt_connected;
        out_status->ble_prov_active = s_ctx.ble_prov_active;
        out_status->ble_gatt_active = s_ctx.ble_gatt_active;
        out_status->time_synced = s_ctx.time_synced;
        xSemaphoreGive(s_ctx.mutex);
    }
    return ESP_OK;
}

bool bjq_comms_mgr_is_mqtt_connected(void)
{
    bool connected = false;
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return false;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(50)) == pdTRUE) {
        connected = s_ctx.mqtt_connected;
        xSemaphoreGive(s_ctx.mutex);
    }
    return connected;
}

esp_err_t bjq_comms_mgr_start_provisioning(void)
{
    if (!s_ctx.initialized) {
        return ESP_ERR_INVALID_STATE;
    }

#if CONFIG_BT_ENABLED && CONFIG_ESP_PROTOCOMM_SUPPORT_SECURITY_VERSION_2
    if (s_ctx.ble_sec2_salt == NULL || s_ctx.ble_sec2_salt_len == 0U || s_ctx.ble_sec2_verifier == NULL ||
        s_ctx.ble_sec2_verifier_len == 0U) {
        ESP_LOGW(TAG, "SRP6a Security 2 salt/verifier not configured; refusing insecure provisioning");
        return ESP_ERR_INVALID_STATE;
    }

    if (!s_ctx.prov_mgr_initialized) {
        network_prov_mgr_config_t prov_cfg = {
            .scheme = network_prov_scheme_ble,
            .scheme_event_handler = NETWORK_PROV_EVENT_HANDLER_NONE,
        };
        esp_err_t init_err = network_prov_mgr_init(prov_cfg);
        if (init_err != ESP_OK) {
            return init_err;
        }
        s_ctx.prov_mgr_initialized = true;
    }

    s_ctx.sec2_params.salt = (const char *)s_ctx.ble_sec2_salt;
    s_ctx.sec2_params.salt_len = (uint16_t)s_ctx.ble_sec2_salt_len;
    s_ctx.sec2_params.verifier = (const char *)s_ctx.ble_sec2_verifier;
    s_ctx.sec2_params.verifier_len = (uint16_t)s_ctx.ble_sec2_verifier_len;

    esp_err_t err = network_prov_mgr_start_provisioning(NETWORK_PROV_SECURITY_2, (const void *)&s_ctx.sec2_params,
                                                        s_ctx.ble_service_name, NULL);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "network_prov_mgr_start_provisioning failed: %s", esp_err_to_name(err));
        return err;
    }

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ctx.ble_prov_active = true;
        s_ctx.ble_gatt_active = false;
        s_ctx.state = BJQ_COMMS_STATE_PROVISIONING;
        xSemaphoreGive(s_ctx.mutex);
    }

    ESP_LOGI(TAG, "Started BLE Security 2 provisioning as '%s'", s_ctx.ble_service_name);
    return ESP_OK;
#else
    ESP_LOGW(TAG, "BLE Security 2 provisioning unavailable (BT/Sec2 disabled in Kconfig)");
    return ESP_ERR_NOT_SUPPORTED;
#endif
}

esp_err_t bjq_comms_mgr_stop_provisioning(void)
{
    if (!s_ctx.initialized) {
        return ESP_OK;
    }

    if (s_ctx.prov_mgr_initialized) {
        network_prov_mgr_stop_provisioning();
        network_prov_mgr_deinit();
        s_ctx.prov_mgr_initialized = false;
    }

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) == pdTRUE) {
        s_ctx.ble_prov_active = false;
        xSemaphoreGive(s_ctx.mutex);
    }
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_publish_state(const char *json_payload)
{
    if (json_payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return comms_mqtt_publish_raw(s_ctx.topic_state, json_payload, strlen(json_payload), 1, 1);
}

esp_err_t bjq_comms_mgr_publish_event(const char *json_payload)
{
    if (json_payload == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return comms_mqtt_publish_raw(s_ctx.topic_events, json_payload, strlen(json_payload), 1, 0);
}

esp_err_t bjq_comms_mgr_publish_ack(const char *request_id, const char *status, const char *reason)
{
    if (request_id == NULL || status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    char ack_json[BJQ_COMMS_JSON_BUF_LEN];
    int len = 0;
    if (reason != NULL && reason[0] != '\0') {
        len =
            snprintf(ack_json, sizeof(ack_json), "{\"request_id\":\"%.63s\",\"status\":\"%.31s\",\"reason\":\"%.63s\"}",
                     request_id, status, reason);
    } else {
        len =
            snprintf(ack_json, sizeof(ack_json), "{\"request_id\":\"%.63s\",\"status\":\"%.31s\"}", request_id, status);
    }
    if (len <= 0 || (size_t)len >= sizeof(ack_json)) {
        return ESP_ERR_INVALID_SIZE;
    }

    return comms_mqtt_publish_raw(s_ctx.topic_ack, ack_json, (size_t)len, 1, 0);
}

esp_err_t bjq_comms_mgr_publish_webrtc_signal(const char *json_payload, size_t payload_len)
{
    if (json_payload == NULL || payload_len == 0U) {
        return ESP_ERR_INVALID_ARG;
    }
    return comms_mqtt_publish_raw(s_ctx.topic_evt_webrtc, json_payload, payload_len, 1, 0);
}

esp_err_t bjq_comms_mgr_register_webrtc_sig_cb(bjq_comms_webrtc_sig_cb_t cb, void *user_ctx)
{
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ctx.webrtc_sig_cb = cb;
    s_ctx.webrtc_sig_ctx = user_ctx;
    xSemaphoreGive(s_ctx.mutex);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_register_rfid_sync_cb(bjq_comms_rfid_sync_cb_t cb, void *user_ctx)
{
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ctx.rfid_sync_cb = cb;
    s_ctx.rfid_sync_ctx = user_ctx;
    xSemaphoreGive(s_ctx.mutex);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_register_ota_cmd_cb(bjq_comms_ota_cmd_cb_t cb, void *user_ctx)
{
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ctx.ota_cmd_cb = cb;
    s_ctx.ota_cmd_ctx = user_ctx;
    xSemaphoreGive(s_ctx.mutex);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_register_sig_verify_cb(bjq_comms_sig_verify_cb_t cb, void *user_ctx)
{
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }
    s_ctx.sig_verify_cb = cb;
    s_ctx.sig_verify_ctx = user_ctx;
    xSemaphoreGive(s_ctx.mutex);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_handle_remote_unlock(const bjq_comms_remote_unlock_envelope_t *envelope,
                                             bjq_comms_unlock_status_t *out_status)
{
    if (envelope == NULL || envelope->request_id[0] == '\0' || envelope->signature_b64[0] == '\0') {
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_INVALID_ARG;
        }
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_DISPATCH_FAILED;
        }
        return ESP_ERR_INVALID_STATE;
    }

    int64_t now_utc = (int64_t)time(NULL);
    if (now_utc < BJQ_COMMS_MIN_VALID_EPOCH) {
        ESP_LOGW(TAG, "Rejecting remote command %s: UTC clock unsynchronized", envelope->request_id);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_CLOCK_UNSYNCED;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "clock_unsynced");
        return ESP_ERR_INVALID_STATE;
    }

    if (envelope->exp_utc < now_utc) {
        ESP_LOGW(TAG, "Rejecting remote command %s: expired (exp=%" PRId64 ", now=%" PRId64 ")", envelope->request_id,
                 envelope->exp_utc, now_utc);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_EXPIRED;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "expired");
        return ESP_ERR_TIMEOUT;
    }

    int64_t window_s = envelope->exp_utc - envelope->iat_utc;
    if (window_s < 0 || window_s > (int64_t)s_ctx.remote_unlock_max_ttl_s) {
        ESP_LOGW(TAG, "Rejecting remote command %s: invalid TTL window (%" PRId64 "s)", envelope->request_id, window_s);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_WINDOW_TOO_WIDE;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "invalid_ttl");
        return ESP_ERR_INVALID_ARG;
    }

    bjq_comms_sig_verify_cb_t verify_cb = NULL;
    void *verify_ctx = NULL;
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_DISPATCH_FAILED;
        }
        return ESP_ERR_TIMEOUT;
    }

    if (comms_replay_contains_locked(envelope->request_id)) {
        xSemaphoreGive(s_ctx.mutex);
        ESP_LOGW(TAG, "Rejecting replayed remote command %s", envelope->request_id);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_REPLAY;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "replay");
        return ESP_ERR_INVALID_STATE;
    }

    verify_cb = s_ctx.sig_verify_cb;
    verify_ctx = s_ctx.sig_verify_ctx;
    xSemaphoreGive(s_ctx.mutex);

    if (verify_cb == NULL || verify_cb(envelope, verify_ctx) != ESP_OK) {
        ESP_LOGW(TAG, "Rejecting remote command %s: signature verification failed", envelope->request_id);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_BAD_SIGNATURE;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "bad_signature");
        return ESP_ERR_INVALID_STATE;
    }

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_DISPATCH_FAILED;
        }
        return ESP_ERR_TIMEOUT;
    }
    if (comms_replay_contains_locked(envelope->request_id)) {
        xSemaphoreGive(s_ctx.mutex);
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_REPLAY;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "replay");
        return ESP_ERR_INVALID_STATE;
    }
    comms_replay_record_locked(envelope->request_id);
    xSemaphoreGive(s_ctx.mutex);

    bjq_lock_cmd_t lock_cmd = {
        .type = envelope->unlock ? BJQ_LOCK_CMD_UNLOCK : BJQ_LOCK_CMD_LOCK,
        .source = BJQ_UNLOCK_SRC_REMOTE_MQTT,
        .duration_ms = envelope->duration_s * 1000U,
    };
    comms_copy_str(lock_cmd.actor_id, sizeof(lock_cmd.actor_id),
                   (envelope->actor_id[0] != '\0') ? envelope->actor_id : envelope->request_id);

    esp_err_t submit_err = bjq_lock_core_submit_cmd(&lock_cmd, BJQ_COMMS_LOCK_CMD_TIMEOUT_MS);
    if (submit_err != ESP_OK) {
        ESP_LOGE(TAG, "Failed to submit remote lock cmd: %s", esp_err_to_name(submit_err));
        if (out_status != NULL) {
            *out_status = BJQ_COMMS_UNLOCK_ERR_DISPATCH_FAILED;
        }
        (void)bjq_comms_mgr_publish_ack(envelope->request_id, "rejected", "dispatch_failed");
        return submit_err;
    }

    if (out_status != NULL) {
        *out_status = BJQ_COMMS_UNLOCK_OK;
    }
    (void)bjq_comms_mgr_publish_ack(envelope->request_id, "ok", NULL);
    ESP_LOGI(TAG, "Dispatched verified remote %s command (%s)", envelope->unlock ? "unlock" : "lock",
             envelope->request_id);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_set_ble_offline_key(const char *key_id, const uint8_t *key, size_t key_len)
{
    if (key_id == NULL || key_id[0] == '\0' || key == NULL || key_len != BJQ_COMMS_BLE_KEY_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }
    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    mbedtls_platform_zeroize(s_ctx.ble_offline_key, sizeof(s_ctx.ble_offline_key));
    memcpy(s_ctx.ble_offline_key, key, BJQ_COMMS_BLE_KEY_LEN);
    comms_copy_str(s_ctx.ble_key_id, sizeof(s_ctx.ble_key_id), key_id);
    s_ctx.ble_key_configured = true;
    xSemaphoreGive(s_ctx.mutex);

    ESP_LOGI(TAG, "Provisioned BLE offline unlock key (key_id=%s)", s_ctx.ble_key_id);
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_ble_issue_challenge(uint8_t out_nonce[BJQ_COMMS_BLE_NONCE_LEN])
{
    if (out_nonce == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t nonce[BJQ_COMMS_BLE_NONCE_LEN];
    esp_fill_random(nonce, sizeof(nonce));

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        mbedtls_platform_zeroize(nonce, sizeof(nonce));
        return ESP_ERR_TIMEOUT;
    }

    memcpy(s_ctx.ble_active_nonce, nonce, sizeof(nonce));
    s_ctx.ble_nonce_expiry_us = esp_timer_get_time() + ((int64_t)s_ctx.ble_nonce_ttl_s * 1000000LL);
    s_ctx.ble_nonce_valid = true;
    xSemaphoreGive(s_ctx.mutex);

    memcpy(out_nonce, nonce, sizeof(nonce));
    mbedtls_platform_zeroize(nonce, sizeof(nonce));
    return ESP_OK;
}

esp_err_t bjq_comms_mgr_ble_handle_unlock_cmd(const bjq_comms_ble_unlock_cmd_t *cmd)
{
    if (cmd == NULL || cmd->key_id[0] == '\0' || cmd->auth_tag_len != BJQ_COMMS_BLE_TAG_LEN) {
        return ESP_ERR_INVALID_ARG;
    }
    if (!s_ctx.initialized || s_ctx.mutex == NULL) {
        return ESP_ERR_INVALID_STATE;
    }

    uint8_t nonce_copy[BJQ_COMMS_BLE_NONCE_LEN];
    uint8_t key_copy[BJQ_COMMS_BLE_KEY_LEN];
    char key_id_copy[BJQ_COMMS_BLE_KEY_ID_MAX_LEN];
    bool nonce_valid = false;
    bool key_configured = false;
    int64_t expiry_us = 0;

    if (xSemaphoreTake(s_ctx.mutex, pdMS_TO_TICKS(100)) != pdTRUE) {
        return ESP_ERR_TIMEOUT;
    }

    key_configured = s_ctx.ble_key_configured;
    nonce_valid = s_ctx.ble_nonce_valid;
    expiry_us = s_ctx.ble_nonce_expiry_us;
    if (key_configured) {
        memcpy(key_copy, s_ctx.ble_offline_key, sizeof(key_copy));
        comms_copy_str(key_id_copy, sizeof(key_id_copy), s_ctx.ble_key_id);
    }
    if (nonce_valid) {
        memcpy(nonce_copy, s_ctx.ble_active_nonce, sizeof(nonce_copy));
    }

    /* Single-use challenge: always invalidate and zeroize immediately. */
    s_ctx.ble_nonce_valid = false;
    s_ctx.ble_nonce_expiry_us = 0;
    mbedtls_platform_zeroize(s_ctx.ble_active_nonce, sizeof(s_ctx.ble_active_nonce));
    xSemaphoreGive(s_ctx.mutex);

    esp_err_t result = ESP_ERR_INVALID_STATE;

    if (!key_configured || !nonce_valid) {
        ESP_LOGW(TAG, "BLE offline unlock rejected: key or active challenge unavailable");
        goto cleanup;
    }

    if (esp_timer_get_time() > expiry_us) {
        ESP_LOGW(TAG, "BLE offline unlock rejected: challenge nonce expired");
        result = ESP_ERR_TIMEOUT;
        goto cleanup;
    }

    if (strcmp(cmd->key_id, key_id_copy) != 0) {
        ESP_LOGW(TAG, "BLE offline unlock rejected: unknown key_id");
        goto cleanup;
    }

    /* Canonical MAC input: nonce (16 B) || action (1 B) || duration_s LE (4 B). */
    uint8_t mac_input[BJQ_COMMS_BLE_NONCE_LEN + 5U];
    memcpy(mac_input, nonce_copy, BJQ_COMMS_BLE_NONCE_LEN);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN] = cmd->unlock ? 1U : 0U;
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 1U] = (uint8_t)(cmd->duration_s & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 2U] = (uint8_t)((cmd->duration_s >> 8U) & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 3U] = (uint8_t)((cmd->duration_s >> 16U) & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 4U] = (uint8_t)((cmd->duration_s >> 24U) & 0xFFU);

    psa_status_t psa_st = psa_crypto_init();
    if (psa_st == PSA_SUCCESS) {
        psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
        mbedtls_svc_key_id_t psa_key = PSA_KEY_ID_NULL;
        psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
        psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_VERIFY_MESSAGE);
        psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));

        psa_st = psa_import_key(&attr, key_copy, sizeof(key_copy), &psa_key);
        psa_reset_key_attributes(&attr);
        if (psa_st == PSA_SUCCESS) {
            psa_st = psa_mac_verify(psa_key, PSA_ALG_HMAC(PSA_ALG_SHA_256), mac_input, sizeof(mac_input), cmd->auth_tag,
                                    cmd->auth_tag_len);
            (void)psa_destroy_key(psa_key);
        }
    }

    mbedtls_platform_zeroize(mac_input, sizeof(mac_input));

    if (psa_st != PSA_SUCCESS) {
        ESP_LOGW(TAG, "BLE offline unlock rejected: MAC verification failed");
        goto cleanup;
    }

    bjq_lock_cmd_t lock_cmd = {
        .type = cmd->unlock ? BJQ_LOCK_CMD_UNLOCK : BJQ_LOCK_CMD_LOCK,
        .source = BJQ_UNLOCK_SRC_OFFLINE_BLE,
        .duration_ms = cmd->duration_s * 1000U,
    };
    comms_copy_str(lock_cmd.actor_id, sizeof(lock_cmd.actor_id), cmd->key_id);

    result = bjq_lock_core_submit_cmd(&lock_cmd, BJQ_COMMS_LOCK_CMD_TIMEOUT_MS);
    if (result == ESP_OK) {
        ESP_LOGI(TAG, "Dispatched verified BLE offline %s command (key_id=%s)", cmd->unlock ? "unlock" : "lock",
                 cmd->key_id);
    }

cleanup:
    mbedtls_platform_zeroize(nonce_copy, sizeof(nonce_copy));
    mbedtls_platform_zeroize(key_copy, sizeof(key_copy));
    return result;
}
