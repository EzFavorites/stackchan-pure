#!/usr/bin/env bash
# Host-side unit tests for the pure C algorithms in firmware-c
# (no device, no ESP-IDF):
#   - face renderer golden CRCs vs Rust  (run_face_tests.sh)
#   - WakeNet audio framing / ring       (wake_framer.c)
#   - speech priority queue / eviction   (audio_queue.c)
#   - sidecar 16k -> 24k TTS resampler   (audio_resample.c)
#   - web bearer compare + auth policy table (app_web_auth.c)
#   - auth static guards over components/ and web/src (test_auth_policy.sh)
set -euo pipefail

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
FIRMWARE_DIR="$(cd "$TESTS_DIR/.." && pwd)"
CC="${CC:-cc}"
OUT_DIR="${TMPDIR:-/tmp}/stackchan_host_tests"
mkdir -p "$OUT_DIR"

echo "== face golden =="
"$TESTS_DIR/run_face_tests.sh"

echo "== face dirty-band blit =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_face/include" \
    -I"$FIRMWARE_DIR/components/app_face" \
    "$TESTS_DIR/test_face_dirty.c" \
    "$FIRMWARE_DIR/components/app_face/face_dirty.c" \
    "$FIRMWARE_DIR/components/app_face/face_prim.c" \
    "$FIRMWARE_DIR/components/app_face/face_style.c" \
    "$FIRMWARE_DIR/components/app_face/face_draw.c" \
    "$FIRMWARE_DIR/components/app_face/app_face.c" \
    -lm -o "$OUT_DIR/test_face_dirty"
"$OUT_DIR/test_face_dirty"
echo "== display band copy (dirty-band stride) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/bsp_cores3/include" \
    "$TESTS_DIR/test_display_band.c" \
    -o "$OUT_DIR/test_display_band"
"$OUT_DIR/test_display_band"

echo "== bsp_power vbat raw->mV (AXP2101 14-bit ADC) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/bsp_cores3/include" \
    "$TESTS_DIR/test_bsp_power_vbat.c" \
    "$FIRMWARE_DIR/components/bsp_cores3/bsp_power_vbat.c" \
    -o "$OUT_DIR/test_bsp_power_vbat"
"$OUT_DIR/test_bsp_power_vbat"
echo "== wake_framer =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_wake_word" \
    "$TESTS_DIR/test_wake_framer.c" \
    "$FIRMWARE_DIR/components/app_wake_word/wake_framer.c" \
    -o "$OUT_DIR/test_wake_framer"
"$OUT_DIR/test_wake_framer"

echo "== audio_queue =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_audio/include" \
    "$TESTS_DIR/test_audio_queue.c" \
    "$FIRMWARE_DIR/components/app_audio/audio_queue.c" \
    "$FIRMWARE_DIR/components/app_audio/audio_priority.c" \
    -o "$OUT_DIR/test_audio_queue"
"$OUT_DIR/test_audio_queue"

echo "== audio_resample (16k -> 24k sidecar TTS) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_sidecar/include" \
    "$TESTS_DIR/test_audio_resample.c" \
    "$FIRMWARE_DIR/components/app_sidecar/audio_resample.c" \
    -lm -o "$OUT_DIR/test_audio_resample"
"$OUT_DIR/test_audio_resample"

echo "== esp_now_proto =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_esp_now/include" \
    "$TESTS_DIR/test_esp_now_proto.c" \
    "$FIRMWARE_DIR/components/app_esp_now/esp_now_proto.c" \
    -lm -o "$OUT_DIR/test_esp_now_proto"
"$OUT_DIR/test_esp_now_proto"

echo "== blufi protocol =="
"$CC" -std=c11 -O2 -Wall -Wextra     -I"$FIRMWARE_DIR/components/app_blufi/include"     "$TESTS_DIR/test_blufi.c"     "$FIRMWARE_DIR/components/app_blufi/app_blufi.c"     -o "$OUT_DIR/test_blufi"
"$OUT_DIR/test_blufi"

echo "== camera_frame =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_camera/include" \
    -I"$TESTS_DIR/host_stubs" \
    "$TESTS_DIR/test_camera_frame.c" \
    "$FIRMWARE_DIR/components/app_camera/camera_frame.c" \
    "$FIRMWARE_DIR/components/app_camera/camera_pace.c" \
    "$FIRMWARE_DIR/components/app_camera/camera_follow.c" \
    -o "$OUT_DIR/test_camera_frame"
"$OUT_DIR/test_camera_frame"

echo "== tracker (motion + cascade) =="
"$CC" -std=c11 -O2 -Wall -Wextra -Wno-unused-function \
    -I"$FIRMWARE_DIR/components/app_tracker/include" \
    "$TESTS_DIR/test_tracker.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_luma.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_track.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_cascade.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_cascade_data.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_latch.c" \
    "$FIRMWARE_DIR/components/app_tracker/tracker_engage.c" \
    -lm -o "$OUT_DIR/test_tracker"
"$OUT_DIR/test_tracker"

echo "== desktop render =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_desktop_ctrl/include" \
    -I"$FIRMWARE_DIR/components/app_desktop/include" \
    "$TESTS_DIR/test_desktop_render.c" \
    "$FIRMWARE_DIR/components/app_desktop_ctrl/desktop_render.c" \
    -o "$OUT_DIR/test_desktop_render"
"$OUT_DIR/test_desktop_render"

echo "== desktop permission =="
"$CC" -std=c11 -O2 -Wall -Wextra     -I"$FIRMWARE_DIR/components/app_desktop_ctrl/include"     "$TESTS_DIR/test_desktop_permission.c"     "$FIRMWARE_DIR/components/app_desktop_ctrl/desktop_permission.c"     -o "$OUT_DIR/test_desktop_permission"
"$OUT_DIR/test_desktop_permission"
echo "== web auth policy + bearer compare =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_web/include" \
    "$TESTS_DIR/test_web_auth.c" \
    "$FIRMWARE_DIR/components/app_web/app_web_auth.c" \
    -o "$OUT_DIR/test_web_auth"
"$OUT_DIR/test_web_auth"

echo "== desktop queue item =="
"$CC" -std=c11 -O2 -Wall -Wextra     -I"$FIRMWARE_DIR/components/app_desktop/include"     "$TESTS_DIR/test_desktop_queue_item.c"     -o "$OUT_DIR/test_desktop_queue_item"
"$OUT_DIR/test_desktop_queue_item"

echo "== desktop protocol =="
"$CC" -std=c11 -O2 -Wall -Wextra -Wno-unused-function \
    -I"$FIRMWARE_DIR/components/app_desktop/include" \
    "$TESTS_DIR/test_desktop_protocol.c" \
    "$FIRMWARE_DIR/components/app_desktop/stackchan_desktop_protocol.c" \
    -lm -o "$OUT_DIR/test_desktop_protocol"
"$OUT_DIR/test_desktop_protocol"

echo "== led/settings (new behavior controls) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_settings/include" \
    -I"$FIRMWARE_DIR/components/app_settings" \
    -I"$FIRMWARE_DIR/components/app_avatar/include" \
    -I"$TESTS_DIR/host_stubs" \
    -DCONFIG_AUDIO_DEFAULT_VOLUME_PCT=70 \
    "$TESTS_DIR/test_led_settings.c" \
    "$FIRMWARE_DIR/components/app_settings/settings_ron.c" \
    "$FIRMWARE_DIR/components/app_avatar/led_ring.c" \
    -lm -o "$OUT_DIR/test_led_settings"
"$OUT_DIR/test_led_settings"

echo "== ble uuids (128-bit wire order vs Rust reference) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_ble/include" \
    "$TESTS_DIR/test_ble_uuids.c" \
    -o "$OUT_DIR/test_ble_uuids"
"$OUT_DIR/test_ble_uuids"

echo "== boot crash-streak accounting =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$TESTS_DIR/host_stubs" \
    -I"$FIRMWARE_DIR/components/app_boot/include" \
    "$TESTS_DIR/test_boot_streak.c" \
    -o "$OUT_DIR/test_boot_streak"
"$OUT_DIR/test_boot_streak"

echo "== core settings gate (B4: app_core_init/apply_settings servo gate) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$TESTS_DIR/host_stubs_core" \
    -I"$TESTS_DIR/host_stubs" \
    -I"$FIRMWARE_DIR/managed_components/espressif__cjson/cJSON" \
    -I"$FIRMWARE_DIR/components/app_core/include" \
    -I"$FIRMWARE_DIR/components/app_audio/include" \
    -I"$FIRMWARE_DIR/components/app_avatar/include" \
    -I"$FIRMWARE_DIR/components/app_boot/include" \
    -I"$FIRMWARE_DIR/components/app_ota/include" \
    -I"$FIRMWARE_DIR/components/app_head/include" \
    -I"$FIRMWARE_DIR/components/app_health/include" \
    -I"$FIRMWARE_DIR/components/app_runtime/include" \
    -I"$FIRMWARE_DIR/components/app_sensors/include" \
    -I"$FIRMWARE_DIR/components/app_settings/include" \
    -I"$FIRMWARE_DIR/components/app_sidecar/include" \
    -I"$FIRMWARE_DIR/components/app_time/include" \
    -I"$FIRMWARE_DIR/components/bsp_cores3/include" \
    "$TESTS_DIR/test_core_gate.c" \
    "$FIRMWARE_DIR/components/app_core/app_core.c" \
    "$FIRMWARE_DIR/managed_components/espressif__cjson/cJSON/cJSON.c" \
    -lm -o "$OUT_DIR/test_core_gate"
"$OUT_DIR/test_core_gate"

echo "== head_planner (jerk-limited S-curve) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_head/include" \
    "$TESTS_DIR/test_head_planner.c" \
    "$FIRMWARE_DIR/components/app_head/head_planner.c" \
    -lm -o "$OUT_DIR/test_head_planner"
"$OUT_DIR/test_head_planner"

echo "== servo anchor goal (no-clamp, out-of-range) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/bsp_cores3/include" \
    "$TESTS_DIR/test_servo_anchor.c" \
    -o "$OUT_DIR/test_servo_anchor"
"$OUT_DIR/test_servo_anchor"

echo "== head rail recovery predicate =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_head/include" \
    "$TESTS_DIR/test_head_rail.c" \
    -o "$OUT_DIR/test_head_rail"
"$OUT_DIR/test_head_rail"

echo "== head lock (idempotent set_enabled + boot-hold contract) =="
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$TESTS_DIR/host_stubs" \
    -I"$FIRMWARE_DIR/components/app_head/include" \
    -I"$FIRMWARE_DIR/components/app_head" \
    "$TESTS_DIR/test_head_lock.c" \
    "$FIRMWARE_DIR/components/app_head/head_planner.c" \
    -lm -o "$OUT_DIR/test_head_lock"
"$OUT_DIR/test_head_lock"

echo "== device ops (device.sh / serial_guard) =="
"$TESTS_DIR/test_device_ops.sh"
echo "== auth policy static guards =="
"$TESTS_DIR/test_auth_policy.sh"
echo "== ota image tooling (tools/ota_image.py vs sc_ed25519_verify) =="
"$TESTS_DIR/test_ota_image.sh"

echo "all host tests passed"
