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
