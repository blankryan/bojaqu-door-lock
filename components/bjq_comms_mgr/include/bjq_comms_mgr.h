/*
 * SPDX-FileCopyrightText: 2026 Bojaqu
 *
 * SPDX-License-Identifier: Apache-2.0
 */

#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "bjq_lock_types.h"

#ifdef __cplusplus
extern "C" {
#endif

/**
 * @file bjq_comms_mgr.h
 * @brief Public API for Bojaqu smart door-lock communications (MQTTS, BLE provisioning, offline GATT).
 */

/** @brief Maximum length of the device identifier string (including NUL terminator). */
#define BJQ_COMMS_DEVICE_ID_MAX_LEN (32U)

/** @brief Maximum length of a remote command request_id string (including NUL terminator). */
#define BJQ_COMMS_REQUEST_ID_MAX_LEN (64U)

/** @brief Maximum length of a remote command actor_id string (including NUL terminator). */
#define BJQ_COMMS_ACTOR_ID_MAX_LEN (32U)

/** @brief Maximum length of a base64-encoded command signature string (including NUL terminator). */
#define BJQ_COMMS_SIGNATURE_MAX_LEN (128U)

/** @brief Number of processed remote unlock request IDs kept in the replay ring cache. */
#define BJQ_COMMS_REPLAY_CACHE_SIZE (32U)

/** @brief Length in bytes of a single-use BLE offline challenge nonce. */
#define BJQ_COMMS_BLE_NONCE_LEN (16U)

/** @brief Length in bytes of a BLE offline HMAC/AEAD authentication key. */
#define BJQ_COMMS_BLE_KEY_LEN (32U)

/** @brief Length in bytes of a BLE offline HMAC-SHA256 authentication tag. */
#define BJQ_COMMS_BLE_TAG_LEN (32U)

/** @brief Maximum length of a BLE offline key identifier string (including NUL terminator). */
#define BJQ_COMMS_BLE_KEY_ID_MAX_LEN (16U)

/** @brief Maximum RFID card ID / label string length carried in cmd/rfid_sync payloads. */
#define BJQ_COMMS_RFID_STR_MAX_LEN (32U)

/** @brief Maximum raw UID length in bytes carried in dev RFID sync payloads. */
#define BJQ_COMMS_RFID_UID_MAX_LEN (10U)

/** @brief Length in bytes of a salted SHA-256 UID hash carried in RFID sync payloads. */
#define BJQ_COMMS_RFID_HASH_LEN (32U)

/** @brief Maximum number of cards accepted in a single cmd/rfid_sync batch payload. */
#define BJQ_COMMS_RFID_SYNC_MAX_CARDS (64U)

/** @brief Maximum OTA semantic version length carried in cmd/ota payloads. */
#define BJQ_COMMS_OTA_VERSION_MAX_LEN (32U)

/** @brief Maximum OTA firmware HTTPS URL length carried in cmd/ota payloads. */
#define BJQ_COMMS_OTA_URL_MAX_LEN (256U)

/** @brief Hex-encoded SHA-256 length carried in cmd/ota payloads (64 hex chars + NUL). */
#define BJQ_COMMS_OTA_SHA256_HEX_LEN (65U)

/**
 * @brief High-level connectivity and provisioning state of the communications manager.
 */
typedef enum {
    BJQ_COMMS_STATE_UNINITIALIZED = 0, /**< Component not yet initialized. */
    BJQ_COMMS_STATE_STOPPED,           /**< Initialized but network/BLE services stopped. */
    BJQ_COMMS_STATE_PROVISIONING,      /**< BLE Security 2 Wi-Fi provisioning active. */
    BJQ_COMMS_STATE_CONNECTING,        /**< Wi-Fi/MQTTS connection in progress. */
    BJQ_COMMS_STATE_ONLINE,            /**< Wi-Fi and MQTTS broker connected. */
    BJQ_COMMS_STATE_OFFLINE,           /**< Network down; offline BLE GATT unlock available. */
} bjq_comms_state_t;

/**
 * @brief Detailed validation outcome for a signed remote unlock envelope.
 */
typedef enum {
    BJQ_COMMS_UNLOCK_OK = 0,              /**< Envelope verified and dispatched to lock core. */
    BJQ_COMMS_UNLOCK_ERR_INVALID_ARG,     /**< Missing or malformed envelope fields. */
    BJQ_COMMS_UNLOCK_ERR_CLOCK_UNSYNCED,  /**< System UTC clock not synchronized via SNTP. */
    BJQ_COMMS_UNLOCK_ERR_EXPIRED,         /**< Envelope exp timestamp is in the past. */
    BJQ_COMMS_UNLOCK_ERR_WINDOW_TOO_WIDE, /**< Envelope (exp - iat) exceeds maximum TTL or is negative. */
    BJQ_COMMS_UNLOCK_ERR_REPLAY,          /**< Duplicate request_id found in replay ring cache. */
    BJQ_COMMS_UNLOCK_ERR_BAD_SIGNATURE,   /**< Cryptographic signature verification failed or unconfigured. */
    BJQ_COMMS_UNLOCK_ERR_DISPATCH_FAILED, /**< Lock core rejected or timed out queuing command. */
} bjq_comms_unlock_status_t;

/**
 * @brief Runtime configuration for @ref bjq_comms_mgr_init.
 *
 * Pass NULL to bjq_comms_mgr_init() or leave string fields NULL / numeric fields 0
 * to apply Kconfig defaults.
 */
typedef struct {
    const char *device_id;             /**< Device ID for MQTT client_id & topics (NULL -> Kconfig). */
    const char *broker_uri;            /**< MQTTS broker URI (NULL -> Kconfig). */
    const char *client_cert_pem;       /**< Optional mTLS client certificate PEM (borrowed pointer). */
    const char *client_key_pem;        /**< Optional mTLS client private key PEM (borrowed pointer). */
    const char *broker_ca_pem;         /**< Optional broker CA PEM (NULL -> esp_crt_bundle_attach). */
    const char *ble_prov_service_name; /**< Optional BLE provisioning name (NULL -> prefix + device_id). */
    const uint8_t *ble_sec2_salt;      /**< Optional SRP6a salt for BLE Security 2 provisioning. */
    size_t ble_sec2_salt_len;          /**< Length in bytes of @ref ble_sec2_salt. */
    const uint8_t *ble_sec2_verifier;  /**< Optional SRP6a verifier for BLE Security 2 provisioning. */
    size_t ble_sec2_verifier_len;      /**< Length in bytes of @ref ble_sec2_verifier. */
    uint32_t remote_unlock_max_ttl_s;  /**< Max remote unlock (exp - iat) in seconds (0 -> Kconfig). */
    uint32_t ble_nonce_ttl_s;          /**< BLE challenge nonce TTL in seconds (0 -> Kconfig). */
} bjq_comms_config_t;

/**
 * @brief Snapshot of current communications manager status.
 */
typedef struct {
    bjq_comms_state_t state; /**< Overall communications state. */
    bool wifi_provisioned;   /**< True if Wi-Fi credentials exist in NVS. */
    bool wifi_connected;     /**< True if STA has obtained an IPv4 address. */
    bool mqtt_connected;     /**< True if MQTTS session is connected to broker. */
    bool ble_prov_active;    /**< True if BLE Security 2 provisioning is active. */
    bool ble_gatt_active;    /**< True if offline BLE GATT unlock service is ready. */
    bool time_synced;        /**< True if UTC time has been synced via SNTP. */
} bjq_comms_status_t;

/**
 * @brief Signed remote lock/unlock command envelope from MQTTS `.../cmd/lock`.
 */
typedef struct {
    char request_id[BJQ_COMMS_REQUEST_ID_MAX_LEN];   /**< Unique UUID/monotonic command ID. */
    char actor_id[BJQ_COMMS_ACTOR_ID_MAX_LEN];       /**< Non-secret requesting user ID. */
    bool unlock;                                     /**< True for unlock, false for lock. */
    uint32_t duration_s;                             /**< Requested unlock duration in seconds (0 = default). */
    int64_t iat_utc;                                 /**< Issued-at UTC epoch timestamp in seconds. */
    int64_t exp_utc;                                 /**< Expiry UTC epoch timestamp in seconds. */
    char signature_b64[BJQ_COMMS_SIGNATURE_MAX_LEN]; /**< Base64 server signature over canonical fields. */
} bjq_comms_remote_unlock_envelope_t;

/**
 * @brief Offline nearby unlock command received over NimBLE GATT challenge-response.
 */
typedef struct {
    char key_id[BJQ_COMMS_BLE_KEY_ID_MAX_LEN]; /**< Identifier of provisioned offline BLE key. */
    bool unlock;                               /**< True for unlock, false for lock. */
    uint32_t duration_s;                       /**< Requested unlock duration in seconds (0 = default). */
    uint8_t auth_tag[BJQ_COMMS_BLE_TAG_LEN];   /**< HMAC-SHA256 / AEAD tag over active nonce and command. */
    size_t auth_tag_len;                       /**< Length in bytes of @ref auth_tag. */
} bjq_comms_ble_unlock_cmd_t;

/**
 * @brief Operation selector parsed from MQTTS `.../cmd/rfid_sync`.
 */
typedef enum {
    BJQ_COMMS_RFID_OP_ENROLL = 0,          /**< Enroll or update a single card record. */
    BJQ_COMMS_RFID_OP_REVOKE,              /**< Revoke an existing card by card_id. */
    BJQ_COMMS_RFID_OP_SYNC,                /**< Atomically replace the local credential table. */
    BJQ_COMMS_RFID_OP_START_ENROLL_WINDOW, /**< Open or close a timed tap-to-enroll window. */
} bjq_comms_rfid_op_t;

/**
 * @brief Parsed RFID card descriptor decoded from `.../cmd/rfid_sync` JSON.
 */
typedef struct {
    char card_id[BJQ_COMMS_RFID_STR_MAX_LEN];  /**< Unique backend card identifier. */
    char label[BJQ_COMMS_RFID_STR_MAX_LEN];    /**< Friendly label. */
    uint8_t uid_hash[BJQ_COMMS_RFID_HASH_LEN]; /**< Optional precomputed SHA-256 UID digest. */
    uint8_t uid[BJQ_COMMS_RFID_UID_MAX_LEN];   /**< Optional raw UID bytes (4, 7, or 10 B). */
    uint8_t uid_len;                           /**< Valid byte count in @ref uid. */
    uint8_t key_version;                       /**< Diversified DESFire key version. */
    uint32_t access_flags;                     /**< Policy bitmask (bit 0 = normal unlock). */
    int64_t valid_from_epoch;                  /**< UTC start epoch in seconds (0 = unbounded). */
    int64_t valid_until_epoch;                 /**< UTC end epoch in seconds (0 = unbounded). */
    bool enabled;                              /**< True when card is active. */
    bool revoked;                              /**< True when card is revoked. */
} bjq_comms_rfid_card_t;

/**
 * @brief Parsed command structure from `.../cmd/rfid_sync`.
 */
typedef struct {
    bjq_comms_rfid_op_t op;                        /**< Requested RFID operation. */
    char request_id[BJQ_COMMS_REQUEST_ID_MAX_LEN]; /**< Correlated command request ID. */
    char card_id[BJQ_COMMS_RFID_STR_MAX_LEN];      /**< Target card_id for revoke op. */
    uint32_t enroll_duration_s;                    /**< Window duration in s for enroll window op. */
    const bjq_comms_rfid_card_t *cards;            /**< Card array for enroll (count=1) or sync. */
    size_t card_count;                             /**< Number of entries in @ref cards. */
} bjq_comms_rfid_cmd_t;

/**
 * @brief Operation selector parsed from MQTTS `.../cmd/ota`.
 */
typedef enum {
    BJQ_COMMS_OTA_OP_AVAILABLE = 0, /**< Firmware update available notification + manifest. */
    BJQ_COMMS_OTA_OP_CONFIRM,       /**< User confirmation or deferral of pending OTA. */
    BJQ_COMMS_OTA_OP_CHECK_NOW,     /**< Trigger immediate manifest poll. */
} bjq_comms_ota_op_t;

/**
 * @brief Parsed command structure from `.../cmd/ota`.
 */
typedef struct {
    bjq_comms_ota_op_t op;                         /**< Requested OTA operation. */
    char request_id[BJQ_COMMS_REQUEST_ID_MAX_LEN]; /**< Correlated command request ID. */
    char version[BJQ_COMMS_OTA_VERSION_MAX_LEN];   /**< Target semantic version string. */
    uint32_t sec_ver;                              /**< Monotonic security version. */
    char firmware_url[BJQ_COMMS_OTA_URL_MAX_LEN];  /**< HTTPS firmware binary URL. */
    char sha256_hex[BJQ_COMMS_OTA_SHA256_HEX_LEN]; /**< Expected SHA-256 hex digest. */
    bool urgent;                                   /**< True for urgent security updates. */
    bool auto_update;                              /**< Manifest-level auto-update hint. */
    bool accept;                                   /**< True to install, false to defer (CONFIRM). */
} bjq_comms_ota_cmd_t;

/**
 * @brief Callback invoked with a parsed RFID command from `.../cmd/rfid_sync`.
 *
 * @param[in] cmd      Parsed RFID command descriptor (valid for callback duration only).
 * @param[in] user_ctx Caller-provided opaque context pointer.
 *
 * @return ESP_OK if applied successfully, non-ESP_OK error code otherwise.
 */
typedef esp_err_t (*bjq_comms_rfid_cmd_cb_t)(const bjq_comms_rfid_cmd_t *cmd, void *user_ctx);

/**
 * @brief Callback invoked with a parsed OTA command from `.../cmd/ota`.
 *
 * @param[in] cmd      Parsed OTA command descriptor (valid for callback duration only).
 * @param[in] user_ctx Caller-provided opaque context pointer.
 *
 * @return ESP_OK if applied successfully, non-ESP_OK error code otherwise.
 */
typedef esp_err_t (*bjq_comms_ota_parsed_cb_t)(const bjq_comms_ota_cmd_t *cmd, void *user_ctx);

/**
 * @brief Callback hook to cryptographically verify a remote unlock command signature.
 *
 * @param[in] envelope Parsed remote unlock envelope to verify.
 * @param[in] user_ctx Caller-provided opaque context pointer.
 *
 * @return ESP_OK if the signature is valid, non-ESP_OK otherwise.
 */
typedef esp_err_t (*bjq_comms_sig_verify_cb_t)(const bjq_comms_remote_unlock_envelope_t *envelope, void *user_ctx);

/**
 * @brief Callback invoked when a WebRTC signaling message arrives on `.../cmd/webrtc_signal`.
 *
 * @param[in] payload     Raw UTF-8 JSON payload (not guaranteed NUL-terminated).
 * @param[in] payload_len Length of @p payload in bytes.
 * @param[in] user_ctx    Caller-provided opaque context pointer.
 */
typedef void (*bjq_comms_webrtc_sig_cb_t)(const char *payload, size_t payload_len, void *user_ctx);

/**
 * @brief Callback invoked when an RFID sync payload arrives on `.../cmd/rfid_sync`.
 *
 * @param[in] payload     Raw UTF-8 JSON payload (not guaranteed NUL-terminated).
 * @param[in] payload_len Length of @p payload in bytes.
 * @param[in] user_ctx    Caller-provided opaque context pointer.
 */
typedef void (*bjq_comms_rfid_sync_cb_t)(const char *payload, size_t payload_len, void *user_ctx);

/**
 * @brief Callback invoked when an OTA command payload arrives on `.../cmd/ota`.
 *
 * @param[in] payload     Raw UTF-8 JSON payload (not guaranteed NUL-terminated).
 * @param[in] payload_len Length of @p payload in bytes.
 * @param[in] user_ctx    Caller-provided opaque context pointer.
 */
typedef void (*bjq_comms_ota_cmd_cb_t)(const char *payload, size_t payload_len, void *user_ctx);

/**
 * @brief Initialize the communications manager, topic buffers, replay cache, and synchronization primitives.
 *
 * @param[in] config Optional runtime configuration (NULL applies Kconfig defaults).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if already initialized
 *      - ESP_ERR_NO_MEM if mutex allocation fails
 */
esp_err_t bjq_comms_mgr_init(const bjq_comms_config_t *config);

/**
 * @brief Deinitialize the communications manager, stopping transports and zeroizing sensitive buffers.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_comms_mgr_deinit(void);

/**
 * @brief Start Wi-Fi, SNTP, BLE provisioning (if unprovisioned), MQTTS client, and domain event listeners.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_STATE if not initialized
 *      - Other ESP-IDF error codes if network/Wi-Fi initialization fails
 */
esp_err_t bjq_comms_mgr_start(void);

/**
 * @brief Stop MQTTS client, BLE provisioning, SNTP, and event subscriptions.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_comms_mgr_stop(void);

/**
 * @brief Retrieve a thread-safe snapshot of current communications status.
 *
 * @param[out] out_status Destination status structure. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_status is NULL.
 */
esp_err_t bjq_comms_mgr_get_status(bjq_comms_status_t *out_status);

/**
 * @brief Check whether the MQTTS client is currently connected to the broker.
 *
 * @return True if connected to MQTTS broker, false otherwise.
 */
bool bjq_comms_mgr_is_mqtt_connected(void);

/**
 * @brief Explicitly start BLE Security 2 Wi-Fi provisioning mode via `espressif/network_provisioning`.
 *
 * @return
 *      - ESP_OK if provisioning started
 *      - ESP_ERR_INVALID_STATE if manager is not initialized or SRP6a parameters are absent
 *      - ESP_ERR_NOT_SUPPORTED if Bluetooth/NimBLE is disabled in Kconfig
 */
esp_err_t bjq_comms_mgr_start_provisioning(void);

/**
 * @brief Stop active BLE provisioning mode and release provisioning manager resources.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_comms_mgr_stop_provisioning(void);

/**
 * @brief Publish a retained shadow state JSON document to `bojaqu/v1/locks/{device_id}/state`.
 *
 * @param[in] json_payload NUL-terminated JSON string. Must not be NULL.
 *
 * @return ESP_OK on queued publish, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_publish_state(const char *json_payload);

/**
 * @brief Publish a non-retained real-time event JSON document to `bojaqu/v1/locks/{device_id}/events`.
 *
 * @param[in] json_payload NUL-terminated JSON string. Must not be NULL.
 *
 * @return ESP_OK on queued publish, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_publish_event(const char *json_payload);

/**
 * @brief Publish a command acknowledgment to `bojaqu/v1/locks/{device_id}/ack`.
 *
 * @param[in] request_id Correlated command request identifier. Must not be NULL.
 * @param[in] status     Result string (e.g., "ok" or "rejected"). Must not be NULL.
 * @param[in] reason     Optional diagnostic reason string (may be NULL).
 *
 * @return ESP_OK on queued publish, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_publish_ack(const char *request_id, const char *status, const char *reason);

/**
 * @brief Publish an outbound WebRTC signaling JSON message to `bojaqu/v1/locks/{device_id}/events/webrtc_signal`.
 *
 * @param[in] json_payload Signaling JSON payload. Must not be NULL.
 * @param[in] payload_len  Length of @p json_payload in bytes (must be > 0).
 *
 * @return ESP_OK on queued publish, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_publish_webrtc_signal(const char *json_payload, size_t payload_len);

/**
 * @brief Register a callback for inbound WebRTC signaling messages.
 *
 * @param[in] cb       Callback function (NULL to unregister).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_webrtc_sig_cb(bjq_comms_webrtc_sig_cb_t cb, void *user_ctx);

/**
 * @brief Register a callback for inbound RFID credential sync commands.
 *
 * @param[in] cb       Callback function (NULL to unregister).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_rfid_sync_cb(bjq_comms_rfid_sync_cb_t cb, void *user_ctx);

/**
 * @brief Register a typed callback for parsed `.../cmd/rfid_sync` JSON commands.
 *
 * @param[in] cb       Callback function (NULL to unregister).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_rfid_cmd_cb(bjq_comms_rfid_cmd_cb_t cb, void *user_ctx);

/**
 * @brief Register a callback for inbound OTA notification/confirmation commands.
 *
 * @param[in] cb       Callback function (NULL to unregister).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_ota_cmd_cb(bjq_comms_ota_cmd_cb_t cb, void *user_ctx);

/**
 * @brief Register a typed callback for parsed `.../cmd/ota` JSON commands.
 *
 * @param[in] cb       Callback function (NULL to unregister).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_ota_parsed_cb(bjq_comms_ota_parsed_cb_t cb, void *user_ctx);

/**
 * @brief Register a cryptographic verifier hook for signed remote unlock envelopes.
 *
 * @param[in] cb       Signature verification callback (NULL resets to fail-closed default).
 * @param[in] user_ctx Opaque user context pointer passed to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_comms_mgr_register_sig_verify_cb(bjq_comms_sig_verify_cb_t cb, void *user_ctx);

/**
 * @brief Validate a remote unlock envelope (UTC exp, replay cache, signature) and dispatch to lock core.
 *
 * Performs fail-closed verification: rejects if UTC clock is unsynchronized, `exp` is in the past,
 * `exp - iat` exceeds configured TTL, `request_id` was already processed in the 32-entry ring buffer,
 * or the cryptographic signature verifier fails/is absent. Emits an MQTT `.../ack` if connected.
 *
 * @param[in]  envelope   Remote unlock command envelope. Must not be NULL.
 * @param[out] out_status Optional detailed validation status (may be NULL).
 *
 * @return
 *      - ESP_OK if verified and submitted to `bjq_lock_core`
 *      - ESP_ERR_INVALID_ARG for malformed fields or invalid TTL window
 *      - ESP_ERR_TIMEOUT if envelope has expired
 *      - ESP_ERR_INVALID_STATE if uninitialized, clock unsynced, replayed, or signature rejected
 */
esp_err_t bjq_comms_mgr_handle_remote_unlock(const bjq_comms_remote_unlock_envelope_t *envelope,
                                             bjq_comms_unlock_status_t *out_status);

/**
 * @brief Parse a `.../cmd/lock` JSON payload and validate/dispatch it via bjq_comms_mgr_handle_remote_unlock().
 *
 * @param[in]  json_payload Raw UTF-8 JSON bytes (not required to be NUL-terminated).
 * @param[in]  payload_len  Length of @p json_payload in bytes.
 * @param[out] out_status   Optional detailed validation status (may be NULL).
 *
 * @return ESP_OK if parsed, verified, and queued to lock core; error code otherwise.
 */
esp_err_t bjq_comms_mgr_handle_lock_cmd_json(const char *json_payload, size_t payload_len,
                                             bjq_comms_unlock_status_t *out_status);

/**
 * @brief Parse a `.../cmd/rfid_sync` JSON payload and dispatch it to the registered typed RFID callback.
 *
 * Emits an MQTT `.../ack` correlated by `request_id` when connected. Zeroizes temporary UID buffers.
 *
 * @param[in] json_payload Raw UTF-8 JSON bytes (not required to be NUL-terminated).
 * @param[in] payload_len  Length of @p json_payload in bytes.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on malformed JSON/fields, or callback error code.
 */
esp_err_t bjq_comms_mgr_handle_rfid_sync_json(const char *json_payload, size_t payload_len);

/**
 * @brief Parse a `.../cmd/ota` JSON payload and dispatch it to the registered typed OTA callback.
 *
 * Emits an MQTT `.../ack` correlated by `request_id` when connected.
 *
 * @param[in] json_payload Raw UTF-8 JSON bytes (not required to be NUL-terminated).
 * @param[in] payload_len  Length of @p json_payload in bytes.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on malformed JSON/fields, or callback error code.
 */
esp_err_t bjq_comms_mgr_handle_ota_cmd_json(const char *json_payload, size_t payload_len);

/**
 * @brief Provision or rotate the device-scoped offline NimBLE GATT unlock key.
 *
 * Previous key material is securely zeroized via mbedtls_platform_zeroize() prior to overwrite.
 *
 * @param[in] key_id  Non-secret key identifier string. Must not be NULL or empty.
 * @param[in] key     Secret key bytes. Must not be NULL.
 * @param[in] key_len Length of @p key in bytes (must equal @ref BJQ_COMMS_BLE_KEY_LEN).
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_set_ble_offline_key(const char *key_id, const uint8_t *key, size_t key_len);

/**
 * @brief Issue a fresh single-use 16-byte CSPRNG challenge nonce for NimBLE GATT offline unlock.
 *
 * @param[out] out_nonce Destination 16-byte buffer. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG or ESP_ERR_INVALID_STATE otherwise.
 */
esp_err_t bjq_comms_mgr_ble_issue_challenge(uint8_t out_nonce[BJQ_COMMS_BLE_NONCE_LEN]);

/**
 * @brief Authenticate a NimBLE GATT offline unlock command against the active single-use challenge nonce.
 *
 * The active nonce is immediately invalidated and zeroized regardless of verification outcome.
 * On valid HMAC-SHA256 verification, submits a `BJQ_UNLOCK_SRC_OFFLINE_BLE` command to `bjq_lock_core`.
 *
 * @param[in] cmd Offline BLE unlock command payload. Must not be NULL.
 *
 * @return
 *      - ESP_OK if verified and dispatched to `bjq_lock_core`
 *      - ESP_ERR_INVALID_ARG if @p cmd is NULL or tag length is invalid
 *      - ESP_ERR_TIMEOUT if challenge nonce has expired
 *      - ESP_ERR_INVALID_STATE if key/nonce not ready or authentication failed
 */
esp_err_t bjq_comms_mgr_ble_handle_unlock_cmd(const bjq_comms_ble_unlock_cmd_t *cmd);

#ifdef __cplusplus
}
#endif
