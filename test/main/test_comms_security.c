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
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "mbedtls/platform_util.h"
#include "psa/crypto.h"
#include "unity.h"
#include "bjq_comms_mgr.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "test_helpers.h"

#define TEST_VALID_EPOCH_UTC 1760000000LL

static esp_err_t sig_verify_accept_cb(const bjq_comms_remote_unlock_envelope_t *envelope, void *user_ctx)
{
    (void)envelope;
    (void)user_ctx;
    return ESP_OK;
}

static esp_err_t sig_verify_reject_cb(const bjq_comms_remote_unlock_envelope_t *envelope, void *user_ctx)
{
    (void)envelope;
    (void)user_ctx;
    return ESP_ERR_INVALID_ARG;
}

static void init_comms_for_test(uint32_t max_ttl_s, uint32_t ble_nonce_ttl_s)
{
    bjq_comms_config_t cfg = {
        .device_id = "bjq-test-01",
        .broker_uri = "mqtts://test.invalid:8883",
        .remote_unlock_max_ttl_s = max_ttl_s,
        .ble_nonce_ttl_s = ble_nonce_ttl_s,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_init(&cfg));
}

static bjq_comms_remote_unlock_envelope_t make_envelope(const char *req_id, int64_t iat_utc, int64_t exp_utc)
{
    bjq_comms_remote_unlock_envelope_t env = {0};
    (void)snprintf(env.request_id, sizeof(env.request_id), "%s", req_id);
    (void)snprintf(env.actor_id, sizeof(env.actor_id), "%s", "usr_test");
    env.unlock = true;
    env.duration_s = 2U;
    env.iat_utc = iat_utc;
    env.exp_utc = exp_utc;
    (void)snprintf(env.signature_b64, sizeof(env.signature_b64), "%s", "dGVzdC1zaWduYXR1cmU=");
    return env;
}

static void compute_ble_hmac_tag(const uint8_t key[BJQ_COMMS_BLE_KEY_LEN], const uint8_t nonce[BJQ_COMMS_BLE_NONCE_LEN],
                                 bool unlock, uint32_t duration_s, uint8_t out_tag[BJQ_COMMS_BLE_TAG_LEN])
{
    uint8_t mac_input[BJQ_COMMS_BLE_NONCE_LEN + 5U] = {0};
    memcpy(mac_input, nonce, BJQ_COMMS_BLE_NONCE_LEN);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN] = unlock ? 1U : 0U;
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 1U] = (uint8_t)(duration_s & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 2U] = (uint8_t)((duration_s >> 8U) & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 3U] = (uint8_t)((duration_s >> 16U) & 0xFFU);
    mac_input[BJQ_COMMS_BLE_NONCE_LEN + 4U] = (uint8_t)((duration_s >> 24U) & 0xFFU);

    TEST_ASSERT_EQUAL(PSA_SUCCESS, psa_crypto_init());

    psa_key_attributes_t attr = PSA_KEY_ATTRIBUTES_INIT;
    mbedtls_svc_key_id_t psa_key = PSA_KEY_ID_NULL;
    psa_set_key_type(&attr, PSA_KEY_TYPE_HMAC);
    psa_set_key_usage_flags(&attr, PSA_KEY_USAGE_SIGN_MESSAGE);
    psa_set_key_algorithm(&attr, PSA_ALG_HMAC(PSA_ALG_SHA_256));

    TEST_ASSERT_EQUAL(PSA_SUCCESS, psa_import_key(&attr, key, BJQ_COMMS_BLE_KEY_LEN, &psa_key));
    psa_reset_key_attributes(&attr);

    size_t tag_len = 0U;
    psa_status_t st = psa_mac_compute(psa_key, PSA_ALG_HMAC(PSA_ALG_SHA_256), mac_input, sizeof(mac_input), out_tag,
                                      BJQ_COMMS_BLE_TAG_LEN, &tag_len);
    (void)psa_destroy_key(psa_key);
    mbedtls_platform_zeroize(mac_input, sizeof(mac_input));

    TEST_ASSERT_EQUAL(PSA_SUCCESS, st);
    TEST_ASSERT_EQUAL_UINT32(BJQ_COMMS_BLE_TAG_LEN, (uint32_t)tag_len);
}

TEST_CASE("remote unlock fails closed when UTC clock is unsynchronized", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_accept_cb, NULL));

    test_set_utc_epoch(1000LL);
    bjq_comms_remote_unlock_envelope_t env = make_envelope("req-unsynced", 990LL, 1030LL);
    bjq_comms_unlock_status_t status = BJQ_COMMS_UNLOCK_OK;

    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&env, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_CLOCK_UNSYNCED, status);
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());
}

TEST_CASE("remote unlock rejects malformed fields expired exp and invalid TTL windows", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_accept_cb, NULL));
    test_set_utc_epoch(TEST_VALID_EPOCH_UTC);

    bjq_comms_unlock_status_t status = BJQ_COMMS_UNLOCK_OK;

    /* NULL envelope and empty mandatory fields. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_remote_unlock(NULL, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_INVALID_ARG, status);

    bjq_comms_remote_unlock_envelope_t bad_req = make_envelope("", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_remote_unlock(&bad_req, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_INVALID_ARG, status);

    bjq_comms_remote_unlock_envelope_t bad_sig =
        make_envelope("req-nosig", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    bad_sig.signature_b64[0] = '\0';
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_remote_unlock(&bad_sig, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_INVALID_ARG, status);

    /* Expired timestamp. */
    bjq_comms_remote_unlock_envelope_t expired =
        make_envelope("req-exp", TEST_VALID_EPOCH_UTC - 30LL, TEST_VALID_EPOCH_UTC - 1LL);
    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, bjq_comms_mgr_handle_remote_unlock(&expired, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_EXPIRED, status);

    /* Negative TTL (exp < iat). */
    bjq_comms_remote_unlock_envelope_t neg_ttl =
        make_envelope("req-neg", TEST_VALID_EPOCH_UTC + 40LL, TEST_VALID_EPOCH_UTC + 20LL);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_remote_unlock(&neg_ttl, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_WINDOW_TOO_WIDE, status);

    /* TTL exceeding configured 60 s maximum. */
    bjq_comms_remote_unlock_envelope_t wide_ttl =
        make_envelope("req-wide", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 61LL);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_remote_unlock(&wide_ttl, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_WINDOW_TOO_WIDE, status);

    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());
}

TEST_CASE("remote unlock fails closed without verifier and does not pollute replay cache on bad sig",
          "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);
    test_set_utc_epoch(TEST_VALID_EPOCH_UTC);

    bjq_comms_remote_unlock_envelope_t env =
        make_envelope("req-sig-test", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    bjq_comms_unlock_status_t status = BJQ_COMMS_UNLOCK_OK;

    /* Default state has no verifier registered -> must fail closed. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&env, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_BAD_SIGNATURE, status);

    /* Rejecting verifier -> must fail closed without burning request_id into replay cache. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_reject_cb, NULL));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&env, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_BAD_SIGNATURE, status);
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());

    /* Valid signature for the same request_id is still accepted once verifier passes. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_accept_cb, NULL));
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_remote_unlock(&env, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_OK, status);
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
}

TEST_CASE("remote unlock rejects duplicate request_id replay across 32-entry ring cache", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_accept_cb, NULL));
    test_set_utc_epoch(TEST_VALID_EPOCH_UTC);

    bjq_comms_unlock_status_t status = BJQ_COMMS_UNLOCK_OK;
    bjq_comms_remote_unlock_envelope_t first =
        make_envelope("req-000", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);

    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_remote_unlock(&first, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_OK, status);
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));

    /* Immediate replay of req-000 must be rejected. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&first, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_REPLAY, status);

    /* Fill remaining 31 ring slots (req-001..req-031). */
    for (uint32_t i = 1U; i < BJQ_COMMS_REPLAY_CACHE_SIZE; ++i) {
        char req_id[24];
        (void)snprintf(req_id, sizeof(req_id), "req-%03" PRIu32, i);
        bjq_comms_remote_unlock_envelope_t env =
            make_envelope(req_id, TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
        env.unlock = false; /* Keep queue light while filling replay cache. */
        TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_remote_unlock(&env, &status));
        TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_OK, status);
    }

    /* Both oldest (req-000) and newest (req-031) are still protected in the 32-entry ring. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&first, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_REPLAY, status);

    bjq_comms_remote_unlock_envelope_t last =
        make_envelope("req-031", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&last, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_REPLAY, status);

    /* 33rd unique request evicts req-000 while req-001 remains protected. */
    bjq_comms_remote_unlock_envelope_t extra =
        make_envelope("req-032", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    extra.unlock = false;
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_remote_unlock(&extra, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_OK, status);

    bjq_comms_remote_unlock_envelope_t second =
        make_envelope("req-001", TEST_VALID_EPOCH_UTC, TEST_VALID_EPOCH_UTC + 30LL);
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_handle_remote_unlock(&second, &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_REPLAY, status);
}

TEST_CASE("BLE offline unlock verifies PSA HMAC-SHA256 and invalidates single-use nonce", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);

    static const uint8_t s_test_key[BJQ_COMMS_BLE_KEY_LEN] = {
        0x10U, 0x21U, 0x32U, 0x43U, 0x54U, 0x65U, 0x76U, 0x87U, 0x98U, 0xA9U, 0xBAU, 0xCBU, 0xDCU, 0xEDU, 0xFEU, 0x0FU,
        0x01U, 0x12U, 0x23U, 0x34U, 0x45U, 0x56U, 0x67U, 0x78U, 0x89U, 0x9AU, 0xABU, 0xBCU, 0xCDU, 0xDEU, 0xEFU, 0xF0U,
    };

    bjq_comms_ble_unlock_cmd_t cmd = {
        .key_id = "phone-01",
        .unlock = true,
        .duration_s = 2U,
        .auth_tag_len = BJQ_COMMS_BLE_TAG_LEN,
    };

    /* Rejected before key and challenge exist. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&cmd));

    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_set_ble_offline_key("phone-01", s_test_key, sizeof(s_test_key)));

    uint8_t nonce[BJQ_COMMS_BLE_NONCE_LEN] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_ble_issue_challenge(nonce));
    compute_ble_hmac_tag(s_test_key, nonce, cmd.unlock, cmd.duration_s, cmd.auth_tag);

    /* First valid submission unlocks the door. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_ble_handle_unlock_cmd(&cmd));
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));
    TEST_ASSERT_TRUE(bjq_lock_hal_is_actuator_energized());

    /* Replay of the exact same command must be rejected (nonce wiped on first use). */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&cmd));

    mbedtls_platform_zeroize(nonce, sizeof(nonce));
}

TEST_CASE("BLE offline unlock burns nonce on bad MAC or wrong key_id", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);

    static const uint8_t s_test_key[BJQ_COMMS_BLE_KEY_LEN] = {
        0xAAU, 0xBBU, 0xCCU, 0xDDU, 0xEEU, 0xFFU, 0x00U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U, 0x99U,
        0x99U, 0x88U, 0x77U, 0x66U, 0x55U, 0x44U, 0x33U, 0x22U, 0x11U, 0x00U, 0xFFU, 0xEEU, 0xDDU, 0xCCU, 0xBBU, 0xAAU,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_set_ble_offline_key("phone-02", s_test_key, sizeof(s_test_key)));

    uint8_t nonce[BJQ_COMMS_BLE_NONCE_LEN] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_ble_issue_challenge(nonce));

    bjq_comms_ble_unlock_cmd_t valid_cmd = {
        .key_id = "phone-02",
        .unlock = true,
        .duration_s = 2U,
        .auth_tag_len = BJQ_COMMS_BLE_TAG_LEN,
    };
    compute_ble_hmac_tag(s_test_key, nonce, valid_cmd.unlock, valid_cmd.duration_s, valid_cmd.auth_tag);

    bjq_comms_ble_unlock_cmd_t bad_mac = valid_cmd;
    bad_mac.auth_tag[0] ^= 0x01U;

    /* Tampered MAC rejected and burns the single-use nonce. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&bad_mac));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&valid_cmd));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());

    /* Wrong key_id also rejected and burns the fresh nonce. */
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_ble_issue_challenge(nonce));
    compute_ble_hmac_tag(s_test_key, nonce, valid_cmd.unlock, valid_cmd.duration_s, valid_cmd.auth_tag);

    bjq_comms_ble_unlock_cmd_t wrong_key = valid_cmd;
    (void)snprintf(wrong_key.key_id, sizeof(wrong_key.key_id), "%s", "other-key");
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&wrong_key));
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE, bjq_comms_mgr_ble_handle_unlock_cmd(&valid_cmd));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());

    mbedtls_platform_zeroize(nonce, sizeof(nonce));
}

TEST_CASE("BLE offline unlock rejects expired challenge nonce", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 1U); /* 1 second nonce TTL for fast expiry verification. */

    static const uint8_t s_test_key[BJQ_COMMS_BLE_KEY_LEN] = {
        0x5AU, 0xA5U, 0x5AU, 0xA5U, 0x11U, 0x22U, 0x33U, 0x44U, 0x55U, 0x66U, 0x77U, 0x88U, 0x99U, 0xAAU, 0xBBU, 0xCCU,
        0xCCU, 0xBBU, 0xAAU, 0x99U, 0x88U, 0x77U, 0x66U, 0x55U, 0x44U, 0x33U, 0x22U, 0x11U, 0xA5U, 0x5AU, 0xA5U, 0x5AU,
    };
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_set_ble_offline_key("phone-exp", s_test_key, sizeof(s_test_key)));

    uint8_t nonce[BJQ_COMMS_BLE_NONCE_LEN] = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_ble_issue_challenge(nonce));

    bjq_comms_ble_unlock_cmd_t cmd = {
        .key_id = "phone-exp",
        .unlock = true,
        .duration_s = 2U,
        .auth_tag_len = BJQ_COMMS_BLE_TAG_LEN,
    };
    compute_ble_hmac_tag(s_test_key, nonce, cmd.unlock, cmd.duration_s, cmd.auth_tag);

    /* Wait past the 1 s challenge TTL. */
    vTaskDelay(pdMS_TO_TICKS(1150));

    TEST_ASSERT_EQUAL(ESP_ERR_TIMEOUT, bjq_comms_mgr_ble_handle_unlock_cmd(&cmd));
    TEST_ASSERT_EQUAL(BJQ_LOCK_STATE_LOCKED, bjq_lock_core_get_state());
    TEST_ASSERT_FALSE(bjq_lock_hal_is_actuator_energized());

    mbedtls_platform_zeroize(nonce, sizeof(nonce));
}

typedef struct {
    uint32_t call_count;
    bjq_comms_rfid_op_t last_op;
    char last_card_id[BJQ_COMMS_RFID_STR_MAX_LEN];
    uint8_t last_uid[BJQ_COMMS_RFID_UID_MAX_LEN];
    uint8_t last_uid_len;
    uint32_t last_duration_s;
    size_t last_card_count;
} test_rfid_cb_capture_t;

static esp_err_t test_rfid_cmd_capture_cb(const bjq_comms_rfid_cmd_t *cmd, void *user_ctx)
{
    test_rfid_cb_capture_t *cap = (test_rfid_cb_capture_t *)user_ctx;
    cap->call_count++;
    cap->last_op = cmd->op;
    cap->last_duration_s = cmd->enroll_duration_s;
    cap->last_card_count = cmd->card_count;
    if (cmd->card_id[0] != '\0') {
        strlcpy(cap->last_card_id, cmd->card_id, sizeof(cap->last_card_id));
    } else if (cmd->cards != NULL && cmd->card_count > 0U) {
        strlcpy(cap->last_card_id, cmd->cards[0].card_id, sizeof(cap->last_card_id));
        memcpy(cap->last_uid, cmd->cards[0].uid, sizeof(cap->last_uid));
        cap->last_uid_len = cmd->cards[0].uid_len;
    }
    return ESP_OK;
}

typedef struct {
    uint32_t call_count;
    bjq_comms_ota_op_t last_op;
    char last_version[BJQ_COMMS_OTA_VERSION_MAX_LEN];
    char last_url[BJQ_COMMS_OTA_URL_MAX_LEN];
    bool last_urgent;
    bool last_accept;
} test_ota_cb_capture_t;

static esp_err_t test_ota_cmd_capture_cb(const bjq_comms_ota_cmd_t *cmd, void *user_ctx)
{
    test_ota_cb_capture_t *cap = (test_ota_cb_capture_t *)user_ctx;
    cap->call_count++;
    cap->last_op = cmd->op;
    strlcpy(cap->last_version, cmd->version, sizeof(cap->last_version));
    strlcpy(cap->last_url, cmd->firmware_url, sizeof(cap->last_url));
    cap->last_urgent = cmd->urgent;
    cap->last_accept = cmd->accept;
    return ESP_OK;
}

TEST_CASE("JSON cmd/lock parses unlock envelope rejects malformed JSON and blocks replay", "[comms_security]")
{
    test_start_lock_core(2000U, 2000U, 150U, 1000U);
    init_comms_for_test(60U, 10U);
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_sig_verify_cb(sig_verify_accept_cb, NULL));
    test_set_utc_epoch(TEST_VALID_EPOCH_UTC);

    bjq_comms_unlock_status_t status = BJQ_COMMS_UNLOCK_OK;

    const char *bad_json = "{not-json";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_lock_cmd_json(bad_json, strlen(bad_json), &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_INVALID_ARG, status);

    const char *bad_action =
        "{\"request_id\":\"j-bad\",\"action\":\"explode\",\"iat\":1760000000,\"exp\":1760000030,\"sig\":\"abc\"}";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_lock_cmd_json(bad_action, strlen(bad_action), &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_INVALID_ARG, status);

    const char *valid_unlock =
        "{\"request_id\":\"j-001\",\"action\":\"unlock\",\"actor_id\":\"usr_42\",\"duration_s\":2,"
        "\"iat\":1760000000,\"exp\":1760000030,\"sig\":\"dGVzdA==\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_lock_cmd_json(valid_unlock, strlen(valid_unlock), &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_OK, status);
    TEST_ASSERT_TRUE(test_wait_for_state(BJQ_LOCK_STATE_UNLOCKED, 300U));

    /* Replay of the exact same JSON command must be rejected. */
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_STATE,
                      bjq_comms_mgr_handle_lock_cmd_json(valid_unlock, strlen(valid_unlock), &status));
    TEST_ASSERT_EQUAL(BJQ_COMMS_UNLOCK_ERR_REPLAY, status);
}

TEST_CASE("JSON cmd/rfid_sync dispatches enroll revoke enroll_window and atomic sync", "[comms_security]")
{
    init_comms_for_test(60U, 10U);

    test_rfid_cb_capture_t cap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_rfid_cmd_cb(test_rfid_cmd_capture_cb, &cap));

    const char *enroll_json = "{\"request_id\":\"rf-1\",\"op\":\"enroll\",\"card\":{\"card_id\":\"card-a\","
                              "\"label\":\"Alice\",\"uid_hex\":\"01:02:03:04\",\"enabled\":true}}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_rfid_sync_json(enroll_json, strlen(enroll_json)));
    TEST_ASSERT_EQUAL_UINT32(1U, cap.call_count);
    TEST_ASSERT_EQUAL(BJQ_COMMS_RFID_OP_ENROLL, cap.last_op);
    TEST_ASSERT_EQUAL_STRING("card-a", cap.last_card_id);
    TEST_ASSERT_EQUAL_UINT8(4U, cap.last_uid_len);
    TEST_ASSERT_EQUAL_HEX8(0x01U, cap.last_uid[0]);
    TEST_ASSERT_EQUAL_HEX8(0x04U, cap.last_uid[3]);

    const char *revoke_json = "{\"request_id\":\"rf-2\",\"op\":\"revoke\",\"card_id\":\"card-a\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_rfid_sync_json(revoke_json, strlen(revoke_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_RFID_OP_REVOKE, cap.last_op);
    TEST_ASSERT_EQUAL_STRING("card-a", cap.last_card_id);

    const char *win_json = "{\"request_id\":\"rf-3\",\"op\":\"start_enroll_window\",\"duration_s\":45}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_rfid_sync_json(win_json, strlen(win_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_RFID_OP_START_ENROLL_WINDOW, cap.last_op);
    TEST_ASSERT_EQUAL_UINT32(45U, cap.last_duration_s);

    const char *sync_json = "{\"request_id\":\"rf-4\",\"op\":\"sync\",\"cards\":["
                            "{\"card_id\":\"c1\",\"uid_hex\":\"11223344\"},"
                            "{\"card_id\":\"c2\",\"uid_hex\":\"55667788\"}]}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_rfid_sync_json(sync_json, strlen(sync_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_RFID_OP_SYNC, cap.last_op);
    TEST_ASSERT_EQUAL_UINT32(2U, (uint32_t)cap.last_card_count);

    /* Invalid hex UID length (3 bytes) must be rejected cleanly. */
    const char *bad_uid =
        "{\"request_id\":\"rf-5\",\"op\":\"enroll\",\"card\":{\"card_id\":\"bad\",\"uid_hex\":\"010203\"}}";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_rfid_sync_json(bad_uid, strlen(bad_uid)));
}

TEST_CASE("JSON cmd/ota dispatches ota_available ota_confirm ota_defer and ota_check", "[comms_security]")
{
    init_comms_for_test(60U, 10U);

    test_ota_cb_capture_t cap = {0};
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_register_ota_parsed_cb(test_ota_cmd_capture_cb, &cap));

    const char *avail_json = "{\"request_id\":\"o-1\",\"type\":\"ota_available\",\"version\":\"1.3.0\",\"sec_ver\":2,"
                             "\"firmware_url\":\"https://ota.bojaqu.example/fw-1.3.0.bin\",\"urgent\":true}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_ota_cmd_json(avail_json, strlen(avail_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_OTA_OP_AVAILABLE, cap.last_op);
    TEST_ASSERT_EQUAL_STRING("1.3.0", cap.last_version);
    TEST_ASSERT_EQUAL_STRING("https://ota.bojaqu.example/fw-1.3.0.bin", cap.last_url);
    TEST_ASSERT_TRUE(cap.last_urgent);

    const char *confirm_json = "{\"request_id\":\"o-2\",\"type\":\"ota_confirm\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_ota_cmd_json(confirm_json, strlen(confirm_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_OTA_OP_CONFIRM, cap.last_op);
    TEST_ASSERT_TRUE(cap.last_accept);

    const char *defer_json = "{\"request_id\":\"o-3\",\"type\":\"ota_defer\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_ota_cmd_json(defer_json, strlen(defer_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_OTA_OP_CONFIRM, cap.last_op);
    TEST_ASSERT_FALSE(cap.last_accept);

    const char *check_json = "{\"request_id\":\"o-4\",\"type\":\"ota_check\"}";
    TEST_ASSERT_EQUAL(ESP_OK, bjq_comms_mgr_handle_ota_cmd_json(check_json, strlen(check_json)));
    TEST_ASSERT_EQUAL(BJQ_COMMS_OTA_OP_CHECK_NOW, cap.last_op);

    const char *unknown_json = "{\"request_id\":\"o-5\",\"type\":\"ota_unknown\"}";
    TEST_ASSERT_EQUAL(ESP_ERR_INVALID_ARG, bjq_comms_mgr_handle_ota_cmd_json(unknown_json, strlen(unknown_json)));
}
