/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#include <inttypes.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include "sdkconfig.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "esp_err.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "psa/crypto.h"
#include "bjq_access_mgr.h"
#include "bjq_desfire.h"
#include "bjq_lock_core.h"
#include "bjq_lock_hal.h"
#include "bjq_mfrc522.h"

#if defined(CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK) && defined(CONFIG_SECURE_BOOT)
#if CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK && CONFIG_SECURE_BOOT
#error "CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK must be disabled in production Secure Boot builds"
#endif
#endif

#if defined(CONFIG_BJQ_DEV_SEED_TEST_CARD) && defined(CONFIG_SECURE_BOOT)
#if CONFIG_BJQ_DEV_SEED_TEST_CARD && CONFIG_SECURE_BOOT
#error "CONFIG_BJQ_DEV_SEED_TEST_CARD must be disabled in production Secure Boot builds"
#endif
#endif

static const char *TAG = "bjq_access_mgr";

#define BJQ_ACCESS_NVS_KEY_CARDS "cards"
#define BJQ_ACCESS_NVS_KEY_MASTER "master_key"
#define BJQ_ACCESS_FAIL_WINDOW_US (60LL * 1000000LL)
#define BJQ_ACCESS_MAX_COOLDOWN_S 120U
#define BJQ_ACCESS_DEFAULT_POLL_MS 100U
#define BJQ_ACCESS_TASK_STACK_BYTES 6144U
#define BJQ_ACCESS_TASK_PRIO 10U
#define BJQ_ACCESS_CARD_DEBOUNCE_US (1500LL * 1000LL)
#define BJQ_ACCESS_SAK_ISODEP_MASK 0x20U

typedef struct {
    bjq_mfrc522_handle_t rfid;
    bjq_mfrc522_isodep_t *session;
} bjq_desfire_transport_ctx_t;

static SemaphoreHandle_t s_mutex = NULL;
static TaskHandle_t s_rfid_task = NULL;
static bool s_initialized = false;
static volatile bool s_running = false;
static volatile bool s_stop_requested = false;

static bjq_access_config_t s_cfg = {0};
static bjq_access_card_record_t s_records[CONFIG_BJQ_ACCESS_MAX_CARDS];
static size_t s_card_count = 0;

static uint8_t s_master_key[BJQ_ACCESS_KEY_LEN];
static bool s_has_master_key = false;

static uint32_t s_failed_attempts = 0;
static int64_t s_first_fail_us = 0;
static int64_t s_lockout_until_us = 0;
static uint32_t s_lockout_multiplier = 1;
static int64_t s_enroll_until_us = 0;

static void copy_cstr(char *dst, size_t dst_size, const char *src)
{
    if (dst == NULL || dst_size == 0U) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    size_t len = strnlen(src, dst_size - 1U);
    if (len > 0U) {
        memcpy(dst, src, len);
    }
    dst[len] = '\0';
}

static bool ct_mem_equal(const uint8_t *a, const uint8_t *b, size_t len)
{
    uint8_t diff = 0U;
    for (size_t i = 0; i < len; i++) {
        diff |= (uint8_t)(a[i] ^ b[i]);
    }
    return diff == 0U;
}

static bool is_all_zero(const uint8_t *buf, size_t len)
{
    uint8_t acc = 0U;
    for (size_t i = 0; i < len; i++) {
        acc |= buf[i];
    }
    return acc == 0U;
}

static bool is_valid_uid_len(size_t uid_len)
{
    return (uid_len == 4U) || (uid_len == 7U) || (uid_len == 10U);
}

static esp_err_t desfire_isodep_transceive(void *transport_ctx, const uint8_t *tx_apdu, size_t tx_len, uint8_t *rx_apdu,
                                           size_t rx_buf_size, size_t *out_rx_len)
{
    bjq_desfire_transport_ctx_t *ctx = (bjq_desfire_transport_ctx_t *)transport_ctx;
    if (ctx == NULL || ctx->rfid == NULL || ctx->session == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    return bjq_mfrc522_isodep_transceive(ctx->rfid, ctx->session, tx_apdu, tx_len, rx_apdu, rx_buf_size, out_rx_len);
}

static esp_err_t compute_uid_hash(const uint8_t *uid, size_t uid_len, uint8_t out_hash[BJQ_ACCESS_UID_HASH_LEN])
{
    static const uint8_t s_default_salt[BJQ_ACCESS_KEY_LEN] = {
        0x42U, 0x4AU, 0x51U, 0x5FU, 0x55U, 0x49U, 0x44U, 0x5FU, 0x53U, 0x41U, 0x4CU, 0x54U, 0x5FU, 0x56U, 0x31U, 0x00U,
    };
    uint8_t input[BJQ_ACCESS_KEY_LEN + BJQ_ACCESS_UID_MAX_LEN] = {0};
    size_t hash_len = 0;

    if (s_has_master_key) {
        memcpy(input, s_master_key, BJQ_ACCESS_KEY_LEN);
    } else {
        memcpy(input, s_default_salt, BJQ_ACCESS_KEY_LEN);
    }
    memcpy(input + BJQ_ACCESS_KEY_LEN, uid, uid_len);

    psa_status_t status = psa_hash_compute(PSA_ALG_SHA_256, input, BJQ_ACCESS_KEY_LEN + uid_len, out_hash,
                                           BJQ_ACCESS_UID_HASH_LEN, &hash_len);
    mbedtls_platform_zeroize(input, sizeof(input));
    if (status != PSA_SUCCESS || hash_len != BJQ_ACCESS_UID_HASH_LEN) {
        mbedtls_platform_zeroize(out_hash, BJQ_ACCESS_UID_HASH_LEN);
        return ESP_FAIL;
    }
    return ESP_OK;
}

static esp_err_t nvs_load_state(void)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(BJQ_ACCESS_NVS_NAMESPACE, NVS_READONLY, &nvs);
    if (err == ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGI(TAG, "NVS namespace '%s' empty; starting with 0 cards", BJQ_ACCESS_NVS_NAMESPACE);
        return ESP_OK;
    }
    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        ESP_LOGW(TAG, "NVS not initialized; running with in-memory credential store");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    size_t key_len = sizeof(s_master_key);
    esp_err_t key_err = nvs_get_blob(nvs, BJQ_ACCESS_NVS_KEY_MASTER, s_master_key, &key_len);
    if (key_err == ESP_OK && key_len == BJQ_ACCESS_KEY_LEN) {
        s_has_master_key = true;
    } else {
        mbedtls_platform_zeroize(s_master_key, sizeof(s_master_key));
        s_has_master_key = false;
    }

    size_t blob_len = sizeof(s_records);
    esp_err_t cards_err = nvs_get_blob(nvs, BJQ_ACCESS_NVS_KEY_CARDS, s_records, &blob_len);
    if (cards_err == ESP_OK && (blob_len % sizeof(bjq_access_card_record_t)) == 0U) {
        s_card_count = blob_len / sizeof(bjq_access_card_record_t);
        if (s_card_count > CONFIG_BJQ_ACCESS_MAX_CARDS) {
            s_card_count = CONFIG_BJQ_ACCESS_MAX_CARDS;
        }
    } else if (cards_err != ESP_ERR_NVS_NOT_FOUND) {
        ESP_LOGW(TAG, "Ignoring malformed NVS credential blob (%s)", esp_err_to_name(cards_err));
        mbedtls_platform_zeroize(s_records, sizeof(s_records));
        s_card_count = 0U;
    }

    nvs_close(nvs);
    ESP_LOGI(TAG, "Loaded %u credential record(s) from NVS", (unsigned)s_card_count);
    return ESP_OK;
}

static esp_err_t nvs_save_cards(void)
{
    nvs_handle_t nvs = 0;
    esp_err_t err = nvs_open(BJQ_ACCESS_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        ESP_LOGW(TAG, "NVS not initialized; card update kept in memory only");
        return ESP_OK;
    }
    if (err != ESP_OK) {
        return err;
    }

    if (s_card_count == 0U) {
        err = nvs_erase_key(nvs, BJQ_ACCESS_NVS_KEY_CARDS);
        if (err == ESP_ERR_NVS_NOT_FOUND) {
            err = ESP_OK;
        }
    } else {
        err = nvs_set_blob(nvs, BJQ_ACCESS_NVS_KEY_CARDS, s_records, s_card_count * sizeof(bjq_access_card_record_t));
    }

    if (err == ESP_OK) {
        err = nvs_commit(nvs);
    }
    nvs_close(nvs);
    return err;
}

static int find_card_by_id_locked(const char *card_id)
{
    for (size_t i = 0; i < s_card_count; i++) {
        if (strncmp(s_records[i].card_id, card_id, BJQ_ACCESS_CARD_ID_MAX_LEN) == 0) {
            return (int)i;
        }
    }
    return -1;
}

static int find_card_by_uid_locked(const uint8_t *uid, size_t uid_len, const uint8_t uid_hash[BJQ_ACCESS_UID_HASH_LEN])
{
    for (size_t i = 0; i < s_card_count; i++) {
        if (!is_all_zero(s_records[i].uid_hash, BJQ_ACCESS_UID_HASH_LEN) &&
            ct_mem_equal(s_records[i].uid_hash, uid_hash, BJQ_ACCESS_UID_HASH_LEN)) {
            return (int)i;
        }
#if CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK
        if (s_records[i].uid_len == uid_len && ct_mem_equal(s_records[i].uid, uid, uid_len)) {
            return (int)i;
        }
#endif
    }
    (void)uid;
    (void)uid_len;
    return -1;
}

static void record_failed_attempt_locked(int64_t now_us)
{
    if (s_failed_attempts == 0U || (now_us - s_first_fail_us) > BJQ_ACCESS_FAIL_WINDOW_US) {
        s_failed_attempts = 1U;
        s_first_fail_us = now_us;
    } else {
        s_failed_attempts++;
    }

    if (s_failed_attempts >= s_cfg.lockout_threshold) {
        uint32_t cooldown_s = s_cfg.lockout_cooldown_s * s_lockout_multiplier;
        if (cooldown_s > BJQ_ACCESS_MAX_COOLDOWN_S) {
            cooldown_s = BJQ_ACCESS_MAX_COOLDOWN_S;
        }
        s_lockout_until_us = now_us + ((int64_t)cooldown_s * 1000000LL);
        s_failed_attempts = 0U;
        s_first_fail_us = 0;
        if (s_lockout_multiplier < 4U) {
            s_lockout_multiplier *= 2U;
        }
        ESP_LOGW(TAG, "RFID lockout engaged for %" PRIu32 " s", cooldown_s);
    }
}

static esp_err_t verify_record_policy_locked(const bjq_access_card_record_t *rec,
                                             bjq_access_verify_status_t *out_status)
{
    if (rec->revoked || !rec->enabled) {
        *out_status = BJQ_ACCESS_VERIFY_DENIED_REVOKED;
        return ESP_OK;
    }

    time_t now_epoch = 0;
    time(&now_epoch);
    /* Only enforce UTC validity windows once SNTP/RTC clock is synchronized (> 2023-11-14). */
    if (now_epoch > 1700000000) {
        if ((rec->valid_from_epoch > 0 && (int64_t)now_epoch < rec->valid_from_epoch) ||
            (rec->valid_until_epoch > 0 && (int64_t)now_epoch > rec->valid_until_epoch)) {
            *out_status = BJQ_ACCESS_VERIFY_DENIED_EXPIRED;
            return ESP_OK;
        }
    }

    *out_status = BJQ_ACCESS_VERIFY_GRANTED;
    return ESP_OK;
}

static esp_err_t map_verify_reason(bjq_access_verify_status_t status)
{
    switch (status) {
    case BJQ_ACCESS_VERIFY_GRANTED:
        return ESP_OK;
    case BJQ_ACCESS_VERIFY_DENIED_UNKNOWN:
        return ESP_ERR_NOT_FOUND;
    case BJQ_ACCESS_VERIFY_DENIED_REVOKED:
    case BJQ_ACCESS_VERIFY_DENIED_EXPIRED:
    case BJQ_ACCESS_VERIFY_DENIED_LOCKOUT:
    case BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL:
        return ESP_ERR_INVALID_STATE;
    case BJQ_ACCESS_VERIFY_DENIED_UNSUPPORTED:
        return ESP_ERR_NOT_SUPPORTED;
    default:
        return ESP_FAIL;
    }
}

static esp_err_t authenticate_desfire_card(bjq_mfrc522_handle_t rfid, const bjq_mfrc522_uid_t *uid,
                                           bjq_access_verify_result_t *out_result)
{
    static const uint8_t s_sys_id[3] = {'B', 'J', 'Q'};
    const uint8_t app_aid[BJQ_DESFIRE_AID_LEN] = {
        (uint8_t)((CONFIG_BJQ_DESFIRE_APP_AID >> 16U) & 0xFFU),
        (uint8_t)((CONFIG_BJQ_DESFIRE_APP_AID >> 8U) & 0xFFU),
        (uint8_t)(CONFIG_BJQ_DESFIRE_APP_AID & 0xFFU),
    };

    memset(out_result, 0, sizeof(*out_result));
    out_result->auth_mode = BJQ_ACCESS_AUTH_DESFIRE_AES;

    uint8_t master_key[BJQ_ACCESS_KEY_LEN] = {0};
    uint8_t div_input[BJQ_DESFIRE_DIV_INPUT_MAX_LEN] = {0};
    uint8_t card_key[BJQ_DESFIRE_AES128_KEY_LEN] = {0};
    uint8_t cred_buf[CONFIG_BJQ_DESFIRE_CRED_FILE_LEN] = {0};
    uint8_t uid_hash[BJQ_ACCESS_UID_HASH_LEN] = {0};
    char cred_card_id[BJQ_ACCESS_CARD_ID_MAX_LEN] = {0};

    bjq_mfrc522_isodep_t isodep = {0};
    bjq_desfire_handle_t desfire = NULL;
    bool has_master_key = false;
    bool enroll_active = false;
    int64_t now_us = esp_timer_get_time();

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_lockout_until_us > now_us) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_LOCKOUT;
        xSemaphoreGive(s_mutex);
        (void)bjq_mfrc522_halt_card(rfid);
        return ESP_OK;
    }
    if (s_lockout_until_us != 0 && s_lockout_until_us <= now_us) {
        s_lockout_until_us = 0;
    }
    has_master_key = s_has_master_key;
    if (has_master_key) {
        memcpy(master_key, s_master_key, BJQ_ACCESS_KEY_LEN);
    }
    enroll_active = (s_enroll_until_us > now_us);
    xSemaphoreGive(s_mutex);

    if (!has_master_key) {
#if CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK
        ESP_LOGW(TAG, "DESFire master key not provisioned; falling back to dev UID verification");
        esp_err_t fb_err = bjq_access_mgr_verify_uid(uid->bytes, uid->size, uid->sak, out_result);
        (void)bjq_mfrc522_halt_card(rfid);
        return fb_err;
#else
        ESP_LOGW(TAG, "DESFire master key not provisioned; rejecting ISO-DEP card");
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL;
        record_failed_attempt_locked(now_us);
        xSemaphoreGive(s_mutex);
        (void)bjq_mfrc522_halt_card(rfid);
        return ESP_OK;
#endif
    }

    esp_err_t err = bjq_mfrc522_isodep_rats(rfid, BJQ_MFRC522_ISODEP_FSDI_DEFAULT, 0U, &isodep);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "ISO-DEP RATS failed: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    bjq_desfire_transport_ctx_t tx_ctx = {
        .rfid = rfid,
        .session = &isodep,
    };
    bjq_desfire_config_t df_cfg = {
        .transceive = desfire_isodep_transceive,
        .transport_ctx = &tx_ctx,
    };
    err = bjq_desfire_init(&df_cfg, &desfire);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "bjq_desfire_init failed: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    err = bjq_desfire_select_application(desfire, app_aid);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DESFire SelectApplication failed: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    /* NXP AN10922 diversification input: UID || AID (3 B) || "BJQ" (3 B). */
    size_t div_len = 0U;
    memcpy(div_input + div_len, uid->bytes, uid->size);
    div_len += uid->size;
    memcpy(div_input + div_len, app_aid, sizeof(app_aid));
    div_len += sizeof(app_aid);
    memcpy(div_input + div_len, s_sys_id, sizeof(s_sys_id));
    div_len += sizeof(s_sys_id);

    err = bjq_desfire_diversify_aes128_key(master_key, div_input, div_len, card_key);
    mbedtls_platform_zeroize(master_key, sizeof(master_key));
    mbedtls_platform_zeroize(div_input, sizeof(div_input));
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "DESFire key diversification failed: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    err = bjq_desfire_auth_ev2_first(desfire, (uint8_t)CONFIG_BJQ_DESFIRE_AUTH_KEY_NO, card_key);
    mbedtls_platform_zeroize(card_key, sizeof(card_key));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DESFire AuthenticateEV2First rejected: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    err = bjq_desfire_read_data(desfire, (uint8_t)CONFIG_BJQ_DESFIRE_CRED_FILE_ID, 0U,
                                (size_t)CONFIG_BJQ_DESFIRE_CRED_FILE_LEN, BJQ_DESFIRE_COMM_FULL, cred_buf,
                                sizeof(cred_buf));
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "DESFire CommMode.Full credential read failed: %s", esp_err_to_name(err));
        goto auth_failed;
    }

    size_t copy_len =
        (sizeof(cred_buf) < (BJQ_ACCESS_CARD_ID_MAX_LEN - 1U)) ? sizeof(cred_buf) : (BJQ_ACCESS_CARD_ID_MAX_LEN - 1U);
    size_t id_len = strnlen((const char *)cred_buf, copy_len);
    if (id_len > 0U) {
        memcpy(cred_card_id, cred_buf, id_len);
    }
    cred_card_id[id_len] = '\0';

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    err = compute_uid_hash(uid->bytes, uid->size, uid_hash);
    if (err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        goto auth_failed;
    }

    int idx = find_card_by_uid_locked(uid->bytes, uid->size, uid_hash);
    if (idx < 0 && cred_card_id[0] != '\0') {
        idx = find_card_by_id_locked(cred_card_id);
    }

    if (idx < 0) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_UNKNOWN;
        record_failed_attempt_locked(esp_timer_get_time());
    } else if (cred_card_id[0] != '\0' &&
               strncmp(s_records[idx].card_id, cred_card_id, BJQ_ACCESS_CARD_ID_MAX_LEN) != 0) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL;
        record_failed_attempt_locked(esp_timer_get_time());
    } else {
        copy_cstr(out_result->card_id, sizeof(out_result->card_id), s_records[idx].card_id);
        (void)verify_record_policy_locked(&s_records[idx], &out_result->status);
        out_result->granted = (out_result->status == BJQ_ACCESS_VERIFY_GRANTED);
        if (out_result->granted) {
            s_failed_attempts = 0U;
            s_first_fail_us = 0;
            s_lockout_multiplier = 1U;
        } else {
            record_failed_attempt_locked(esp_timer_get_time());
        }
    }
    xSemaphoreGive(s_mutex);
    goto cleanup;

auth_failed:
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    out_result->granted = false;
    out_result->status = BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL;
    record_failed_attempt_locked(esp_timer_get_time());
    xSemaphoreGive(s_mutex);

cleanup:
    if (desfire != NULL) {
        (void)bjq_desfire_clear_session(desfire);
        (void)bjq_desfire_deinit(desfire);
    }
    if (isodep.active) {
        (void)bjq_mfrc522_isodep_deselect(rfid, &isodep);
    } else {
        (void)bjq_mfrc522_halt_card(rfid);
    }
    if (enroll_active && !out_result->granted) {
        ESP_LOGI(TAG, "ISO-DEP card tapped while enrollment window is active (sak=0x%02X)", uid->sak);
    }
    mbedtls_platform_zeroize(master_key, sizeof(master_key));
    mbedtls_platform_zeroize(div_input, sizeof(div_input));
    mbedtls_platform_zeroize(card_key, sizeof(card_key));
    mbedtls_platform_zeroize(cred_buf, sizeof(cred_buf));
    mbedtls_platform_zeroize(cred_card_id, sizeof(cred_card_id));
    mbedtls_platform_zeroize(uid_hash, sizeof(uid_hash));
    mbedtls_platform_zeroize(&isodep, sizeof(isodep));
    return ESP_OK;
}

static void handle_detected_card(bjq_mfrc522_handle_t rfid)
{
    bjq_mfrc522_uid_t uid = {0};
    esp_err_t err = bjq_mfrc522_read_card_uid(rfid, &uid);
    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to read card UID: %s", esp_err_to_name(err));
        mbedtls_platform_zeroize(&uid, sizeof(uid));
        return;
    }

    bjq_lock_core_notify_rfid_activity();

    bjq_access_verify_result_t result = {0};
    bool is_isodep = ((uid.sak & BJQ_ACCESS_SAK_ISODEP_MASK) != 0U);
    if (is_isodep) {
        err = authenticate_desfire_card(rfid, &uid, &result);
    } else {
        err = bjq_access_mgr_verify_uid(uid.bytes, uid.size, uid.sak, &result);
        (void)bjq_mfrc522_halt_card(rfid);
    }
    mbedtls_platform_zeroize(&uid, sizeof(uid));

    if (err != ESP_OK) {
        ESP_LOGW(TAG, "Card verification error: %s", esp_err_to_name(err));
        return;
    }

    bjq_access_status_t status = {0};
    (void)bjq_access_mgr_get_status(&status);

    bjq_lock_cmd_t cmd = {0};
    cmd.source = BJQ_UNLOCK_SRC_RFID;
    copy_cstr(cmd.actor_id, sizeof(cmd.actor_id), result.card_id);

    if (result.granted) {
        if (bjq_lock_core_get_state() == BJQ_LOCK_STATE_UNLOCKED) {
            cmd.type = BJQ_LOCK_CMD_LOCK;
        } else {
            cmd.type = BJQ_LOCK_CMD_UNLOCK;
            cmd.duration_ms = s_cfg.auto_relock_ms;
        }
    } else if (result.status == BJQ_ACCESS_VERIFY_DENIED_LOCKOUT || status.locked_out) {
        if (bjq_lock_core_get_state() != BJQ_LOCK_STATE_LOCKOUT) {
            cmd.type = BJQ_LOCK_CMD_ENTER_LOCKOUT;
            cmd.duration_ms = status.lockout_remaining_s * 1000U;
        } else {
            cmd.type = BJQ_LOCK_CMD_REPORT_INVALID_RFID;
        }
    } else {
        cmd.type = BJQ_LOCK_CMD_REPORT_INVALID_RFID;
    }

    esp_err_t cmd_err = bjq_lock_core_submit_cmd(&cmd, 100U);
    if (cmd_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to submit RFID command to lock core: %s", esp_err_to_name(cmd_err));
    }

    uint32_t reported_fails =
        (status.locked_out && status.failed_attempts == 0U) ? s_cfg.lockout_threshold : status.failed_attempts;
    bjq_lock_access_result_evt_t evt = {
        .granted = result.granted,
        .source = BJQ_UNLOCK_SRC_RFID,
        .reason = map_verify_reason(result.status),
        .fail_count = (uint8_t)(reported_fails > 255U ? 255U : reported_fails),
        .timestamp_us = esp_timer_get_time(),
    };
    copy_cstr(evt.credential_id, sizeof(evt.credential_id), result.card_id[0] != '\0' ? result.card_id : "unknown");

    esp_err_t evt_err =
        esp_event_post(BJQ_LOCK_EVENT, BJQ_LOCK_EVENT_ACCESS_RESULT, &evt, sizeof(evt), pdMS_TO_TICKS(50));
    if (evt_err != ESP_OK) {
        ESP_LOGW(TAG, "Failed to post BJQ_LOCK_EVENT_ACCESS_RESULT: %s", esp_err_to_name(evt_err));
    }
}

static void rfid_task(void *arg)
{
    (void)arg;
    int64_t last_tap_us = 0;

    ESP_LOGI(TAG, "RFID polling task started (interval=%" PRIu32 " ms, aid=0x%06X)", s_cfg.poll_interval_ms,
             (unsigned)CONFIG_BJQ_DESFIRE_APP_AID);
    while (!s_stop_requested) {
        bjq_mfrc522_handle_t rfid = bjq_lock_hal_get_rfid_handle();
        if (rfid != NULL) {
            bool present = false;
            esp_err_t err = bjq_mfrc522_is_new_card_present(rfid, &present);
            if (err == ESP_OK && present) {
                int64_t now_us = esp_timer_get_time();
                if ((now_us - last_tap_us) >= BJQ_ACCESS_CARD_DEBOUNCE_US) {
                    last_tap_us = now_us;
                    handle_detected_card(rfid);
                } else {
                    (void)bjq_mfrc522_halt_card(rfid);
                }
            }
        }
        vTaskDelay(pdMS_TO_TICKS(s_cfg.poll_interval_ms));
    }

    s_running = false;
    s_rfid_task = NULL;
    vTaskDelete(NULL);
}

esp_err_t bjq_access_mgr_init(const bjq_access_config_t *config)
{
    if (s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    s_mutex = xSemaphoreCreateMutex();
    if (s_mutex == NULL) {
        return ESP_ERR_NO_MEM;
    }

    if (psa_crypto_init() != PSA_SUCCESS) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        return ESP_FAIL;
    }

    memset(&s_cfg, 0, sizeof(s_cfg));
    s_cfg.poll_interval_ms =
        (config != NULL && config->poll_interval_ms > 0U) ? config->poll_interval_ms : BJQ_ACCESS_DEFAULT_POLL_MS;
    s_cfg.lockout_threshold = (config != NULL && config->lockout_threshold > 0U)
                                  ? config->lockout_threshold
                                  : (uint32_t)CONFIG_BJQ_ACCESS_LOCKOUT_THRESHOLD;
    s_cfg.lockout_cooldown_s = (config != NULL && config->lockout_cooldown_s > 0U)
                                   ? config->lockout_cooldown_s
                                   : (uint32_t)CONFIG_BJQ_ACCESS_LOCKOUT_COOLDOWN_S;
    s_cfg.auto_relock_ms = (config != NULL) ? config->auto_relock_ms : 0U;

    mbedtls_platform_zeroize(s_records, sizeof(s_records));
    mbedtls_platform_zeroize(s_master_key, sizeof(s_master_key));
    s_card_count = 0U;
    s_has_master_key = false;
    s_failed_attempts = 0U;
    s_first_fail_us = 0;
    s_lockout_until_us = 0;
    s_lockout_multiplier = 1U;
    s_enroll_until_us = 0;

    esp_err_t err = nvs_load_state();
    if (err != ESP_OK) {
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
        return err;
    }

    s_initialized = true;

#if CONFIG_BJQ_DEV_SEED_TEST_CARD
    if (s_card_count == 0U) {
        static const uint8_t s_dev_uid[4] = {0x01U, 0x02U, 0x03U, 0x04U};
        bjq_access_card_record_t dev_rec = {0};
        copy_cstr(dev_rec.card_id, sizeof(dev_rec.card_id), "dev-card-01");
        copy_cstr(dev_rec.label, sizeof(dev_rec.label), "Wokwi Dev Card");
        memcpy(dev_rec.uid, s_dev_uid, sizeof(s_dev_uid));
        dev_rec.uid_len = (uint8_t)sizeof(s_dev_uid);
        dev_rec.access_flags = 1U;
        dev_rec.enabled = true;
        dev_rec.revoked = false;
        if (bjq_access_mgr_enroll_card(&dev_rec) == ESP_OK) {
            ESP_LOGW(TAG, "DEV ONLY: seeded test card '%s' (Wokwi MIFARE 1K #1)", dev_rec.card_id);
        }
        mbedtls_platform_zeroize(&dev_rec, sizeof(dev_rec));
    }
#endif

    return ESP_OK;
}

esp_err_t bjq_access_mgr_deinit(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    if (s_running) {
        (void)bjq_access_mgr_stop();
    }

    if (s_mutex != NULL) {
        xSemaphoreTake(s_mutex, portMAX_DELAY);
        mbedtls_platform_zeroize(s_records, sizeof(s_records));
        mbedtls_platform_zeroize(s_master_key, sizeof(s_master_key));
        s_card_count = 0U;
        s_has_master_key = false;
        s_initialized = false;
        xSemaphoreGive(s_mutex);
        vSemaphoreDelete(s_mutex);
        s_mutex = NULL;
    } else {
        s_initialized = false;
    }

    return ESP_OK;
}

esp_err_t bjq_access_mgr_start(void)
{
    if (!s_initialized || s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_stop_requested = false;
    s_running = true;

    BaseType_t core_id = (portNUM_PROCESSORS > 1) ? 1 : 0;
    BaseType_t ok = xTaskCreatePinnedToCore(rfid_task, "rfid_task", BJQ_ACCESS_TASK_STACK_BYTES, NULL,
                                            BJQ_ACCESS_TASK_PRIO, &s_rfid_task, core_id);
    if (ok != pdPASS) {
        s_running = false;
        s_rfid_task = NULL;
        return ESP_ERR_NO_MEM;
    }

    return ESP_OK;
}

esp_err_t bjq_access_mgr_stop(void)
{
    if (!s_initialized || !s_running) {
        return ESP_ERR_INVALID_STATE;
    }

    s_stop_requested = true;
    for (int i = 0; i < 50 && s_running; i++) {
        vTaskDelay(pdMS_TO_TICKS(20));
    }

    if (s_running && s_rfid_task != NULL) {
        vTaskDelete(s_rfid_task);
        s_rfid_task = NULL;
        s_running = false;
    }

    return ESP_OK;
}

esp_err_t bjq_access_mgr_enroll_card(const bjq_access_card_record_t *record)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (record == NULL || record->card_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }
    if (record->uid_len > 0U && !is_valid_uid_len(record->uid_len)) {
        return ESP_ERR_INVALID_ARG;
    }

    bjq_access_card_record_t local = *record;
    local.card_id[BJQ_ACCESS_CARD_ID_MAX_LEN - 1U] = '\0';
    local.label[BJQ_ACCESS_LABEL_MAX_LEN - 1U] = '\0';

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (is_all_zero(local.uid_hash, BJQ_ACCESS_UID_HASH_LEN) && local.uid_len > 0U) {
        esp_err_t hash_err = compute_uid_hash(local.uid, local.uid_len, local.uid_hash);
        if (hash_err != ESP_OK) {
            xSemaphoreGive(s_mutex);
            mbedtls_platform_zeroize(&local, sizeof(local));
            return hash_err;
        }
    }

#if !CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK
    mbedtls_platform_zeroize(local.uid, sizeof(local.uid));
    local.uid_len = 0U;
#endif

    esp_err_t err = ESP_OK;
    int existing_idx = find_card_by_id_locked(local.card_id);
    if (existing_idx >= 0) {
        s_records[existing_idx] = local;
    } else if (s_card_count < CONFIG_BJQ_ACCESS_MAX_CARDS) {
        s_records[s_card_count] = local;
        s_card_count++;
    } else {
        err = ESP_ERR_NO_MEM;
    }

    if (err == ESP_OK) {
        err = nvs_save_cards();
    }

    xSemaphoreGive(s_mutex);
    mbedtls_platform_zeroize(&local, sizeof(local));
    return err;
}

esp_err_t bjq_access_mgr_start_enroll_window(uint32_t duration_s)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (duration_s == 0U) {
        s_enroll_until_us = 0;
    } else {
        s_enroll_until_us = esp_timer_get_time() + ((int64_t)duration_s * 1000000LL);
    }
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_access_mgr_revoke_card(const char *card_id)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (card_id == NULL || card_id[0] == '\0') {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int idx = find_card_by_id_locked(card_id);
    if (idx < 0) {
        xSemaphoreGive(s_mutex);
        return ESP_ERR_NOT_FOUND;
    }

    s_records[idx].revoked = true;
    s_records[idx].enabled = false;
    esp_err_t err = nvs_save_cards();
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t bjq_access_mgr_sync_cards(const bjq_access_card_record_t *records, size_t count)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if ((count > 0U && records == NULL) || count > CONFIG_BJQ_ACCESS_MAX_CARDS) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    mbedtls_platform_zeroize(s_records, sizeof(s_records));
    s_card_count = 0U;

    for (size_t i = 0; i < count; i++) {
        bjq_access_card_record_t item = records[i];
        item.card_id[BJQ_ACCESS_CARD_ID_MAX_LEN - 1U] = '\0';
        item.label[BJQ_ACCESS_LABEL_MAX_LEN - 1U] = '\0';

        if (is_all_zero(item.uid_hash, BJQ_ACCESS_UID_HASH_LEN) && is_valid_uid_len(item.uid_len)) {
            (void)compute_uid_hash(item.uid, item.uid_len, item.uid_hash);
        }
#if !CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK
        mbedtls_platform_zeroize(item.uid, sizeof(item.uid));
        item.uid_len = 0U;
#endif
        s_records[s_card_count++] = item;
        mbedtls_platform_zeroize(&item, sizeof(item));
    }

    esp_err_t err = nvs_save_cards();
    xSemaphoreGive(s_mutex);
    return err;
}

esp_err_t bjq_access_mgr_verify_uid(const uint8_t *uid, size_t uid_len, uint8_t sak,
                                    bjq_access_verify_result_t *out_result)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (uid == NULL || out_result == NULL || !is_valid_uid_len(uid_len)) {
        return ESP_ERR_INVALID_ARG;
    }

    memset(out_result, 0, sizeof(*out_result));
    uint8_t uid_hash[BJQ_ACCESS_UID_HASH_LEN] = {0};
    int64_t now_us = esp_timer_get_time();

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    if (s_lockout_until_us > now_us) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_LOCKOUT;
        out_result->auth_mode = BJQ_ACCESS_AUTH_DESFIRE_AES;
        xSemaphoreGive(s_mutex);
        return ESP_OK;
    }
    if (s_lockout_until_us != 0 && s_lockout_until_us <= now_us) {
        s_lockout_until_us = 0;
    }

    bjq_mfrc522_picc_type_t picc_type = bjq_mfrc522_get_picc_type(sak);
    bool is_iso14443_4 = ((sak & BJQ_ACCESS_SAK_ISODEP_MASK) != 0U) || (picc_type == BJQ_MFRC522_PICC_ISO_14443_4) ||
                         (picc_type == BJQ_MFRC522_PICC_MIFARE_DESFIRE);

    esp_err_t hash_err = compute_uid_hash(uid, uid_len, uid_hash);
    if (hash_err != ESP_OK) {
        xSemaphoreGive(s_mutex);
        return hash_err;
    }

#if CONFIG_BJQ_RFID_ALLOW_UID_FALLBACK
    out_result->auth_mode = is_iso14443_4 ? BJQ_ACCESS_AUTH_DESFIRE_AES : BJQ_ACCESS_AUTH_UID_FALLBACK;
    int idx = find_card_by_uid_locked(uid, uid_len, uid_hash);
    if (idx < 0) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_UNKNOWN;
        record_failed_attempt_locked(now_us);
    } else {
        copy_cstr(out_result->card_id, sizeof(out_result->card_id), s_records[idx].card_id);
        (void)verify_record_policy_locked(&s_records[idx], &out_result->status);
        out_result->granted = (out_result->status == BJQ_ACCESS_VERIFY_GRANTED);
        if (out_result->granted) {
            s_failed_attempts = 0U;
            s_first_fail_us = 0;
            s_lockout_multiplier = 1U;
        } else {
            record_failed_attempt_locked(now_us);
        }
    }
#else
    /* Production builds never grant access on bare UID alone; live taps use DESFire EV2/EV3 mutual auth. */
    out_result->auth_mode = BJQ_ACCESS_AUTH_DESFIRE_AES;
    if (!is_iso14443_4) {
        out_result->granted = false;
        out_result->status = BJQ_ACCESS_VERIFY_DENIED_UNSUPPORTED;
        record_failed_attempt_locked(now_us);
    } else {
        int idx = find_card_by_uid_locked(uid, uid_len, uid_hash);
        if (idx < 0) {
            out_result->granted = false;
            out_result->status = BJQ_ACCESS_VERIFY_DENIED_UNKNOWN;
        } else {
            copy_cstr(out_result->card_id, sizeof(out_result->card_id), s_records[idx].card_id);
            (void)verify_record_policy_locked(&s_records[idx], &out_result->status);
            if (out_result->status == BJQ_ACCESS_VERIFY_GRANTED) {
                out_result->status = BJQ_ACCESS_VERIFY_DENIED_AUTH_FAIL;
            }
            out_result->granted = false;
        }
        record_failed_attempt_locked(now_us);
    }
#endif

    if (s_enroll_until_us > now_us && !out_result->granted) {
        ESP_LOGI(TAG, "Card tapped while enrollment window is active (sak=0x%02X)", sak);
    }

    xSemaphoreGive(s_mutex);
    mbedtls_platform_zeroize(uid_hash, sizeof(uid_hash));
    return ESP_OK;
}

esp_err_t bjq_access_mgr_set_master_key(const uint8_t *key, size_t key_len)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (key == NULL || key_len != BJQ_ACCESS_KEY_LEN) {
        return ESP_ERR_INVALID_ARG;
    }

    uint8_t key_copy[BJQ_ACCESS_KEY_LEN] = {0};
    memcpy(key_copy, key, BJQ_ACCESS_KEY_LEN);

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    memcpy(s_master_key, key_copy, BJQ_ACCESS_KEY_LEN);
    s_has_master_key = true;

    esp_err_t err = ESP_OK;
    nvs_handle_t nvs = 0;
    err = nvs_open(BJQ_ACCESS_NVS_NAMESPACE, NVS_READWRITE, &nvs);
    if (err == ESP_ERR_NVS_NOT_INITIALIZED) {
        ESP_LOGW(TAG, "NVS not initialized; master key stored in RAM only");
        err = ESP_OK;
    } else if (err == ESP_OK) {
        err = nvs_set_blob(nvs, BJQ_ACCESS_NVS_KEY_MASTER, s_master_key, BJQ_ACCESS_KEY_LEN);
        if (err == ESP_OK) {
            err = nvs_commit(nvs);
        }
        nvs_close(nvs);
    }

    xSemaphoreGive(s_mutex);
    mbedtls_platform_zeroize(key_copy, sizeof(key_copy));
    return err;
}

esp_err_t bjq_access_mgr_get_status(bjq_access_status_t *out_status)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (out_status == NULL) {
        return ESP_ERR_INVALID_ARG;
    }

    int64_t now_us = esp_timer_get_time();
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    memset(out_status, 0, sizeof(*out_status));
    out_status->initialized = s_initialized;
    out_status->running = s_running;
    out_status->enroll_mode_active = (s_enroll_until_us > now_us);
    out_status->card_count = (uint32_t)s_card_count;
    out_status->failed_attempts = s_failed_attempts;
    out_status->lockout_multiplier = s_lockout_multiplier;

    if (s_lockout_until_us > now_us) {
        int64_t rem_us = s_lockout_until_us - now_us;
        out_status->locked_out = true;
        out_status->lockout_remaining_s = (uint32_t)((rem_us + 999999LL) / 1000000LL);
    }

    xSemaphoreGive(s_mutex);
    return ESP_OK;
}

esp_err_t bjq_access_mgr_clear_lockout(void)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    s_failed_attempts = 0U;
    s_first_fail_us = 0;
    s_lockout_until_us = 0;
    s_lockout_multiplier = 1U;
    xSemaphoreGive(s_mutex);

    ESP_LOGI(TAG, "RFID lockout cleared");
    return ESP_OK;
}

esp_err_t bjq_access_mgr_list_cards(bjq_access_card_record_t *out_records, size_t max_records, size_t *out_count)
{
    if (!s_initialized) {
        return ESP_ERR_INVALID_STATE;
    }
    if (out_count == NULL || (max_records > 0U && out_records == NULL)) {
        return ESP_ERR_INVALID_ARG;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    size_t copy_count = (s_card_count < max_records) ? s_card_count : max_records;
    if (copy_count > 0U) {
        memcpy(out_records, s_records, copy_count * sizeof(bjq_access_card_record_t));
    }
    *out_count = copy_count;
    xSemaphoreGive(s_mutex);
    return ESP_OK;
}
