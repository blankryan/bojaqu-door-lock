# Test Plan

## Test Pyramid
1. **Shared Component Unit Tests (CI in `bjq-esp-component`):**
   - `bjq_pcf8575`: Unity tests for bounds checks, `input_mask` invariant protection, shadow state, and INT attachment.
   - `bjq_mfrc522 v0.3.0`: Unity tests for ISO 14443-3A UID/SAK + ISO-DEP ATS parser, PCB block toggling, chaining, WTX, and Wokwi simulation.
   - `bjq_desfire`: Unity tests against official NXP AN10922 (AES-128 key diversification) and AN12196 (`AuthenticateEV2First` + `CommMode.Full`) test vectors using a mock APDU responder.
2. **Product Unit & Logic Tests (`bojaqu-door-lock/test/`):**
   Standalone ESP-IDF v6.1 Unity test runner (`32` test cases across 6 suites):
   - `test/main/test_lock_fsm.c` (`[lock_fsm]`, 6 tests): Unlock + auto-relock + manual re-lock, door-open -> ajar alarm -> closed settle relock, forced-open alarm blocking unlock until closed + cleared, indoor exit button (`P12`) overriding `LOCKOUT` and `FORCED_OPEN_ALARM`, remote admin lockout override & timer recovery, doorbell & tamper event emission.
   - `test/main/test_solenoid_clamp.c` (`[solenoid_clamp]`, 4 tests): Absolute `15,000 ms` HAL solenoid ceiling + PCF8575 `0xFF00` input mask invariant, HAL solenoid watchdog clamping `GPIO21` LOW + callback, lock-core excessive duration clamp + watchdog forced `LOCKED`, and solenoid clamp while door stays `DOOR_OPEN`.
   - `test/main/test_comms_security.c` (`[comms_security]`, 10 tests): MQTTS remote-unlock fail-closed on unsynced UTC clock, malformed fields / expired `exp` / invalid TTL window, missing or rejecting signature verifier (without polluting replay cache), 32-entry `request_id` replay ring cache, BLE offline PSA Crypto `HMAC-SHA256` verification, single-use nonce invalidation (valid & failed attempts), nonce expiry (`ESP_ERR_TIMEOUT`), and JSON parsers for `cmd/lock`, `cmd/rfid_sync`, and `cmd/ota`.
   - `test/main/test_ota_safety_gate.c` (`[ota_safety_gate]`, 5 tests): OTA reboot safety gate across `LOCKED`/closed/quiet, `UNLOCKED`, `DOOR_OPEN`/`DOOR_AJAR_ALARM`/`FORCED_OPEN_ALARM`, `LOCKOUT`, RFID quiet window, active WebRTC intercom call blocker callback, and manifest notify/confirm/defer/urgent transitions.
   - `test/main/test_access_mgr.c` (`[access_mgr]`, 3 tests): Enroll/grant/unknown/revoke card verification, brute-force lockout exponential backoff & clear, and atomic `sync_cards` replacement.
   - `test/main/test_media_webrtc.c` (`[media_webrtc]`, 4 tests): Bench stub initialization, WebRTC JSON signaling validation (`start`, `hangup`, `candidate`, unknown/malformed payloads), ICE server parsing & clean teardown, and `pause_for_ota()` session termination.
3. **Wokwi Simulation (`dev` preset):**
   - Smoke test verifying `dev` build boots, probes MFRC522 (`VersionReg=0x92`), exercises RFID verification/lockout escalation (`30 s -> 60 s -> 120 s`), and drives `GPIO21` lock indicator LED cleanly.
4. **Hardware-in-the-Loop & End-to-End Integration (Rev A Bench):**
   - See [Hardware Validation](hardware-validation.md) and [Integration Testing](integration-testing.md).

---

## Building & Running Product Unity Tests (`test/`)

The `test/` directory is a standalone ESP-IDF v6.1 Unity project targeting `esp32s3` with `CONFIG_BJQ_HAL_ENABLE_TEST_HOOKS=y` (strictly test-only and compile-time `#error`-blocked under `CONFIG_SECURE_BOOT`).

### Build
```bash
idf.py -C test -B build-outputs/test \
  -D SDKCONFIG="$(pwd)/build-outputs/test/sdkconfig" build
```

On Windows PowerShell:
```powershell
idf.py -C test -B build-outputs/test `
  -D SDKCONFIG="$PWD/build-outputs/test/sdkconfig" build
```

### Run on Bench ESP32-S3 Devkit
```bash
idf.py -C test -B build-outputs/test -p <PORT> flash monitor
```

### Run in Wokwi (VS Code Wokwi Extension)
`test/wokwi.toml` and `test/diagram.json` point directly to `build-outputs/test/flasher_args.json` and `build-outputs/test/bojaqu-door-lock-tests.elf`. Because `CONFIG_BJQ_TEST_AUTORUN=y` is enabled by default in `test/sdkconfig.defaults`, starting Wokwi against `test/` automatically executes all 32 Unity test cases on boot and prints the pass/fail report on UART0 cleanly (enable `CONFIG_BJQ_TEST_ENTER_MENU_AFTER_AUTORUN=y` if you want the interactive Unity tag filter menu for `[lock_fsm]`, `[solenoid_clamp]`, `[comms_security]`, `[ota_safety_gate]`, `[access_mgr]`, or `[media_webrtc]`).
