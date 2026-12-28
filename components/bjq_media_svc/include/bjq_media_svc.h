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
 * @file bjq_media_svc.h
 * @brief Public API for OV5640 camera, ES8311/NS4150B audio, HTTPS snapshots, and on-demand WebRTC intercom.
 */

/** @brief Maximum WebRTC session identifier length (including NUL terminator). */
#define BJQ_MEDIA_SESSION_ID_MAX_LEN 48U

/** @brief Maximum snapshot upload URL length (including NUL terminator). */
#define BJQ_MEDIA_SNAPSHOT_URL_MAX_LEN 256U

/** @brief Maximum number of STUN/TURN ICE servers accepted per WebRTC session. */
#define BJQ_MEDIA_MAX_ICE_SERVERS 4U

/** @brief Maximum ICE server URL string length (including NUL terminator). */
#define BJQ_MEDIA_ICE_URL_MAX_LEN 128U

/** @brief Maximum TURN username/credential string length (including NUL terminator). */
#define BJQ_MEDIA_ICE_CRED_MAX_LEN 64U

/**
 * @brief STUN/TURN ICE server configuration passed when starting a WebRTC session.
 */
typedef struct {
    char url[BJQ_MEDIA_ICE_URL_MAX_LEN];         /**< STUN/TURN URL (e.g., "stun:stun.l.google.com:19302"). */
    char username[BJQ_MEDIA_ICE_CRED_MAX_LEN];   /**< Optional TURN username (empty for STUN). */
    char credential[BJQ_MEDIA_ICE_CRED_MAX_LEN]; /**< Optional TURN credential (zeroized on teardown). */
} bjq_media_ice_server_t;

/**
 * @brief Local audio prompts and chimes played via ES8311 + NS4150B.
 */
typedef enum {
    BJQ_MEDIA_PROMPT_NONE = 0,
    BJQ_MEDIA_PROMPT_ACCESS_GRANTED,
    BJQ_MEDIA_PROMPT_ACCESS_DENIED,
    BJQ_MEDIA_PROMPT_DOOR_UNLOCKED,
    BJQ_MEDIA_PROMPT_DOOR_LOCKED,
    BJQ_MEDIA_PROMPT_DOORBELL_CHIME,
    BJQ_MEDIA_PROMPT_ALARM_WARNING,
    BJQ_MEDIA_PROMPT_BLE_PAIRING,
} bjq_media_prompt_id_t;

/**
 * @brief Lifecycle state of the on-demand WebRTC intercom session.
 */
typedef enum {
    BJQ_MEDIA_WEBRTC_IDLE = 0,
    BJQ_MEDIA_WEBRTC_STARTING,
    BJQ_MEDIA_WEBRTC_CONNECTING,
    BJQ_MEDIA_WEBRTC_ACTIVE,
    BJQ_MEDIA_WEBRTC_STOPPING,
    BJQ_MEDIA_WEBRTC_ERROR,
} bjq_media_webrtc_state_t;

/**
 * @brief Outbound WebRTC signaling callback injected by the application/comms adapter.
 *
 * Decouples @c bjq_media_svc from @c bjq_comms_mgr so there is no circular dependency.
 *
 * @param[in] payload     NUL-terminated or raw signaling payload (SDP or ICE candidate).
 * @param[in] payload_len Payload length in bytes.
 * @param[in] user_ctx    Opaque user pointer registered alongside the callback.
 *
 * @return ESP_OK if the signaling payload was queued/published, or error code.
 */
typedef esp_err_t (*bjq_media_webrtc_send_cb_t)(const char *payload, size_t payload_len, void *user_ctx);

/**
 * @brief Runtime configuration for @ref bjq_media_svc_init.
 *
 * Pass NULL to bjq_media_svc_init() or leave numeric fields at 0 (or pointers NULL)
 * to use Kconfig defaults.
 */
typedef struct {
    uint32_t webrtc_idle_timeout_s;  /**< WebRTC idle auto-teardown timeout in seconds (0 -> Kconfig). */
    uint32_t audio_sample_rate_hz;   /**< ES8311 I2S sample rate in Hz (0 -> Kconfig). */
    int audio_default_volume;        /**< Default playback volume 0..100 (<= 0 -> Kconfig). */
    const char *snapshot_upload_url; /**< Default HTTPS snapshot POST URL (NULL -> Kconfig). */
    bool enable_event_hooks;         /**< Subscribe to BJQ_LOCK_EVENT for chimes and OTA pause. */
} bjq_media_config_t;

/**
 * @brief Snapshot of media service hardware and session status.
 */
typedef struct {
    bool initialized;                                     /**< True after bjq_media_svc_init() succeeds. */
    bool camera_ready;                                    /**< True when OV5640 hardware is initialized. */
    bool camera_streaming;                                /**< True when OV5640 is powered and capturing. */
    bool audio_ready;                                     /**< True when ES8311 codec device is initialized. */
    bool pa_enabled;                                      /**< True when NS4150B PA is currently unmuted. */
    bool webrtc_active;                                   /**< True when a WebRTC intercom session is active. */
    bjq_media_webrtc_state_t webrtc_state;                /**< Detailed WebRTC session state. */
    uint32_t snapshots_captured;                          /**< Total JPEG snapshots captured since boot. */
    uint32_t snapshots_uploaded;                          /**< Total JPEG snapshots uploaded since boot. */
    uint32_t video_frames_sent;                           /**< Total OV5640 MJPEG frames sent over WebRTC. */
    uint32_t audio_frames_sent;                           /**< Total ES8311 G.711A frames sent over WebRTC. */
    uint32_t audio_frames_recv;                           /**< Total remote G.711A frames played over ES8311. */
    uint8_t ice_server_count;                             /**< Number of configured ICE servers for session. */
    char active_session_id[BJQ_MEDIA_SESSION_ID_MAX_LEN]; /**< Current WebRTC session ID, if active. */
} bjq_media_status_t;

/**
 * @brief Initialize the media service, probe audio/camera hardware, and register lock event hooks.
 *
 * Missing camera or audio hardware (e.g. bench devkit or Wokwi simulation) is handled
 * gracefully without failing boot; affected subsystems operate in stubbed mode.
 *
 * @param[in] config Optional runtime configuration (NULL uses Kconfig defaults).
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_NO_MEM if mutex or timer allocation fails
 *      - ESP_ERR_INVALID_STATE if bjq_lock_hal is not initialized
 */
esp_err_t bjq_media_svc_init(const bjq_media_config_t *config);

/**
 * @brief Stop active media sessions, release codec/camera resources, and deinitialize the service.
 *
 * @return ESP_OK on success or error code on failure.
 */
esp_err_t bjq_media_svc_deinit(void);

/**
 * @brief Query current media service hardware and WebRTC session status.
 *
 * @param[out] out_status Destination status structure. Must not be NULL.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG if @p out_status is NULL.
 */
esp_err_t bjq_media_svc_get_status(bjq_media_status_t *out_status);

/**
 * @brief Return whether an on-demand WebRTC intercom call is currently active.
 *
 * @return True if a WebRTC session is starting, connecting, or active; false otherwise.
 */
bool bjq_media_svc_is_intercom_active(void);

/**
 * @brief Power up and initialize the OV5640 camera on shared I2C0 and LCD_CAM DVP pins.
 *
 * @return
 *      - ESP_OK if the camera is ready
 *      - ESP_ERR_NOT_FOUND if OV5640 does not acknowledge on I2C0 (bench/Wokwi)
 *      - ESP_ERR_INVALID_STATE if media service is not initialized
 */
esp_err_t bjq_media_svc_camera_start(void);

/**
 * @brief Deinitialize the OV5640 camera driver and assert CAM_PWDN via PCF8575.
 *
 * @return ESP_OK on success or error code on failure.
 */
esp_err_t bjq_media_svc_camera_stop(void);

/**
 * @brief Capture a single hardware-compressed OV5640 JPEG frame into a newly allocated PSRAM buffer.
 *
 * Caller owns the returned buffer and must release it with @ref bjq_media_svc_free_snapshot.
 *
 * @param[out] out_jpeg_buf Pointer receiving the allocated JPEG buffer. Must not be NULL.
 * @param[out] out_jpeg_len Pointer receiving the JPEG byte length. Must not be NULL.
 *
 * @return
 *      - ESP_OK on success
 *      - ESP_ERR_INVALID_ARG if any output pointer is NULL
 *      - ESP_ERR_INVALID_STATE if service is not initialized
 *      - ESP_ERR_NOT_FOUND if camera hardware is unavailable
 *      - ESP_ERR_NO_MEM if PSRAM/heap allocation fails
 */
esp_err_t bjq_media_svc_capture_snapshot(uint8_t **out_jpeg_buf, size_t *out_jpeg_len);

/**
 * @brief Free a JPEG buffer returned by @ref bjq_media_svc_capture_snapshot.
 *
 * @param[in] jpeg_buf Buffer pointer (NULL is safely ignored).
 */
void bjq_media_svc_free_snapshot(uint8_t *jpeg_buf);

/**
 * @brief Upload a JPEG snapshot via HTTPS POST using the ESP-IDF certificate bundle.
 *
 * @param[in] upload_url Target HTTPS endpoint URL (NULL uses configured default URL).
 * @param[in] jpeg_buf   JPEG payload bytes. Must not be NULL.
 * @param[in] jpeg_len   JPEG payload length in bytes. Must be > 0.
 *
 * @return
 *      - ESP_OK on HTTP 2xx upload success
 *      - ESP_ERR_INVALID_ARG on invalid buffer/length or missing URL
 *      - ESP_ERR_INVALID_STATE if service is not initialized
 *      - Underlying esp_http_client error code on transport failure
 */
esp_err_t bjq_media_svc_upload_snapshot(const char *upload_url, const uint8_t *jpeg_buf, size_t jpeg_len);

/**
 * @brief Convenience helper to capture a JPEG snapshot and upload it to the configured endpoint.
 *
 * @param[in] reason_tag Optional non-secret event reason tag for diagnostics (may be NULL).
 *
 * @return ESP_OK on success, or error code if capture or upload fails.
 */
esp_err_t bjq_media_svc_capture_and_upload_snapshot(const char *reason_tag);

/**
 * @brief Play a local voice prompt or chime via ES8311 + NS4150B.
 *
 * Automatically unmutes the NS4150B amplifier (PCF8575 P00) before playback and mutes
 * it immediately afterward. Skips playback if a full-duplex WebRTC intercom call is active.
 *
 * @param[in] prompt_id Prompt identifier to play.
 *
 * @return ESP_OK on success (including graceful stub when codec hardware is absent),
 *         ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_media_svc_play_prompt(bjq_media_prompt_id_t prompt_id);

/**
 * @brief Set ES8311 speaker playback volume.
 *
 * @param[in] volume_pct Volume percentage clamped to 0..100.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_media_svc_set_volume(int volume_pct);

/**
 * @brief Register the outbound WebRTC signaling transport callback.
 *
 * @param[in] cb       Callback invoked when esp_peer emits local SDP or ICE candidates (NULL clears).
 * @param[in] user_ctx Opaque user pointer forwarded to @p cb.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_media_svc_register_webrtc_send_cb(bjq_media_webrtc_send_cb_t cb, void *user_ctx);

/**
 * @brief Start an on-demand WebRTC intercom session using @c espressif/esp_peer.
 *
 * Arms the idle auto-teardown timer and spawns the Core 0 peer processing task.
 *
 * @param[in] session_id Optional session correlation identifier (may be NULL).
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized or already active,
 *         or ESP_FAIL on esp_peer open error.
 */
esp_err_t bjq_media_svc_start_webrtc(const char *session_id);

/**
 * @brief Start an on-demand WebRTC intercom session with explicit STUN/TURN servers and ICE role.
 *
 * Copies ICE server URLs and credentials into session storage (zeroized on teardown).
 *
 * @param[in] session_id       Optional session correlation identifier (may be NULL).
 * @param[in] ice_servers      Optional array of STUN/TURN server descriptors (may be NULL).
 * @param[in] ice_server_count Number of entries in @p ice_servers (capped at BJQ_MEDIA_MAX_ICE_SERVERS).
 * @param[in] controlling      True for ICE controlling (offerer), false for controlled (answerer).
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized or already active,
 *         or ESP_FAIL on esp_peer open error.
 */
esp_err_t bjq_media_svc_start_webrtc_with_ice(const char *session_id, const bjq_media_ice_server_t *ice_servers,
                                              size_t ice_server_count, bool controlling);

/**
 * @brief Gracefully stop and tear down the active WebRTC intercom session.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_STATE if not initialized.
 */
esp_err_t bjq_media_svc_stop_webrtc(void);

/**
 * @brief Handle an inbound WebRTC signaling message (Bojaqu JSON envelope or raw SDP/ICE string).
 *
 * Supports Bojaqu JSON signaling commands (`start`, `offer`, `answer`, `candidate`, `hangup`/`stop`)
 * with ICE server configuration and candidate arrays, as well as legacy raw SDP/ICE payloads.
 * Resets the idle timeout when a valid signaling payload is accepted.
 *
 * @param[in] payload     Signaling payload bytes (JSON envelope or raw SDP/ICE string). Must not be NULL.
 * @param[in] payload_len Payload byte length. Must be > 0.
 *
 * @return ESP_OK on success, ESP_ERR_INVALID_ARG on bad input/JSON, ESP_ERR_NOT_SUPPORTED on unknown type,
 *         ESP_ERR_INVALID_STATE if no WebRTC session is open, or ESP_FAIL on peer error.
 */
esp_err_t bjq_media_svc_handle_webrtc_signal(const char *payload, size_t payload_len);

/**
 * @brief Pause/stop active WebRTC and camera streaming before OTA flash writes.
 *
 * @return ESP_OK on success.
 */
esp_err_t bjq_media_svc_pause_for_ota(void);

#ifdef __cplusplus
}
#endif
