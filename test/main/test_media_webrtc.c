/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "unity.h"
#include "bjq_media_svc.h"

typedef struct {
    uint32_t send_count;
    size_t last_len;
    bool saw_json_offer;
    bool saw_session_id;
    bool saw_sdp;
} test_webrtc_tx_capture_t;

static esp_err_t test_webrtc_send_capture_cb(const char *payload, size_t payload_len, void *user_ctx)
{
    test_webrtc_tx_capture_t *cap = (test_webrtc_tx_capture_t *)user_ctx;
    if (cap != NULL && payload != NULL && payload_len > 0U) {
        cap->send_count++;
        cap->last_len = payload_len;
        if (payload[0] == '{' && strstr(payload, "\"type\":\"offer\"") != NULL) {
            cap->saw_json_offer = true;
        }
        if (strstr(payload, "\"session_id\":\"sess-test-01\"") != NULL) {
            cap->saw_session_id = true;
        }
        if (strstr(payload, "\"sdp\":\"v=0") != NULL) {
            cap->saw_sdp = true;
        }
    }
    return ESP_OK;
}

TEST_CASE("media service initializes cleanly in bench stub mode", "[media_webrtc]")
{
    bjq_media_config_t cfg = {
        .webrtc_idle_timeout_s = 30U,
        .enable_event_hooks = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_init(&cfg));

    bjq_media_status_t st = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_get_status(&st));
    TEST_ASSERT_TRUE(st.initialized);
    TEST_ASSERT_FALSE(st.webrtc_active);
    TEST_ASSERT_EQUAL(BJQ_MEDIA_WEBRTC_IDLE, st.webrtc_state);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_play_prompt(BJQ_MEDIA_PROMPT_ACCESS_GRANTED));
}

TEST_CASE("media service WebRTC JSON validates malformed payloads and idle hangup", "[media_webrtc]")
{
    bjq_media_config_t cfg = {
        .webrtc_idle_timeout_s = 30U,
        .enable_event_hooks = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_init(&cfg));

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_media_svc_handle_webrtc_signal(NULL, 10U));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_media_svc_handle_webrtc_signal("{}", 0U));

    const char *bad_json = "{malformed";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_media_svc_handle_webrtc_signal(bad_json, strlen(bad_json)));

    const char *missing_type = "{\"session_id\":\"s1\"}";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_media_svc_handle_webrtc_signal(missing_type, strlen(missing_type)));

    const char *unknown_type = "{\"type\":\"teleport\"}";
    TEST_ASSERT_EQUAL(ESP_ERR_NOT_SUPPORTED, bjq_media_svc_handle_webrtc_signal(unknown_type, strlen(unknown_type)));

    /* Hangup when idle is idempotent and returns ESP_OK. */
    const char *hangup = "{\"type\":\"hangup\",\"session_id\":\"s1\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_handle_webrtc_signal(hangup, strlen(hangup)));
    TEST_ASSERT_FALSE(bjq_media_svc_is_intercom_active());

    /* Answer/candidate without an active session returns ESP_ERR_INVALID_STATE. */
    const char *cand =
        "{\"type\":\"candidate\",\"candidate\":\"a=candidate:1 1 udp 2122260223 10.0.0.1 5000 typ host\"}";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_media_svc_handle_webrtc_signal(cand, strlen(cand)));
}

TEST_CASE("media service WebRTC JSON start parses ICE servers and stops cleanly on hangup", "[media_webrtc]")
{
    bjq_media_config_t cfg = {
        .webrtc_idle_timeout_s = 30U,
        .enable_event_hooks = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_init(&cfg));

    test_webrtc_tx_capture_t tx_cap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_register_webrtc_send_cb(test_webrtc_send_capture_cb, &tx_cap));

    const char *start_json = "{\"type\":\"start\",\"session_id\":\"sess-test-01\",\"role\":\"controlling\","
                             "\"ice_servers\":[{\"urls\":\"stun:10.0.0.1:19302\"},"
                             "{\"urls\":[\"turn:10.0.0.1:3478\"],\"username\":\"u1\",\"credential\":\"p1\"}]}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_handle_webrtc_signal(start_json, strlen(start_json)));
    TEST_ASSERT_TRUE(bjq_media_svc_is_intercom_active());

    bjq_media_status_t st = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_get_status(&st));
    TEST_ASSERT_TRUE(st.webrtc_active);
    TEST_ASSERT_EQUAL_UINT8(2U, st.ice_server_count);
    TEST_ASSERT_EQUAL_STRING("sess-test-01", st.active_session_id);

    /* Duplicate start while active must be rejected. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_media_svc_handle_webrtc_signal(start_json, strlen(start_json)));

    /* Trickled candidate with leading a= prefix is normalized and accepted while session is open. */
    const char *cand_json = "{\"type\":\"candidate\",\"session_id\":\"sess-test-01\","
                            "\"candidate\":\"a=candidate:1 1 udp 2122260223 10.0.0.3 5000 typ host\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_handle_webrtc_signal(cand_json, strlen(cand_json)));

    /* Wait briefly for esp_peer to emit a JSON-wrapped local SDP offer via media_webrtc_on_msg(). */
    for (int i = 0; i < 40 && !tx_cap.saw_json_offer; ++i) {
        vTaskDelay(pdMS_TO_TICKS(50));
    }
    TEST_ASSERT_TRUE(tx_cap.saw_json_offer);
    TEST_ASSERT_TRUE(tx_cap.saw_session_id);
    TEST_ASSERT_TRUE(tx_cap.saw_sdp);

    const char *hangup_json = "{\"type\":\"hangup\",\"session_id\":\"sess-test-01\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_handle_webrtc_signal(hangup_json, strlen(hangup_json)));
    TEST_ASSERT_FALSE(bjq_media_svc_is_intercom_active());

    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_get_status(&st));
    TEST_ASSERT_EQUAL(BJQ_MEDIA_WEBRTC_IDLE, st.webrtc_state);
    TEST_ASSERT_EQUAL_UINT8(0U, st.ice_server_count);
}

TEST_CASE("media service pause_for_ota terminates active WebRTC session", "[media_webrtc]")
{
    bjq_media_config_t cfg = {
        .webrtc_idle_timeout_s = 30U,
        .enable_event_hooks = false,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_init(&cfg));

    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_start_webrtc("sess-ota-pause"));
    TEST_ASSERT_TRUE(bjq_media_svc_is_intercom_active());

    TEST_ASSERT_EQUAL(ESP_OK, bjq_media_svc_pause_for_ota());
    TEST_ASSERT_FALSE(bjq_media_svc_is_intercom_active());
}
