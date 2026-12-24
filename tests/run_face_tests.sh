#!/usr/bin/env bash
# Host-side golden test for the pure C face renderer.
# Compiles components/app_face directly with the system C compiler (no device,
# no ESP-IDF) and compares every labelled frame CRC32 against Rust.
#
# Usage:
#   ./run_face_tests.sh            # compile + compare all labels
#   ./run_face_tests.sh --regen    # regenerate golden from Rust first
#   ./run_face_tests.sh --dump DIR # also write raw RGB565 frames to DIR
set -euo pipefail

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
FIRMWARE_DIR="$(cd "$TESTS_DIR/.." && pwd)"
REPO_DIR="$(cd "$FIRMWARE_DIR/.." && pwd)"
GOLDEN="$TESTS_DIR/golden/face_golden.txt"
OUT="${TMPDIR:-/tmp}/stackchan_face_test"

if [ "${1:-}" = "--regen" ]; then
    shift
    (cd "$REPO_DIR" && cargo run -q -p stackchan-sim --bin face_golden -- "$GOLDEN")
fi

CC="${CC:-cc}"
"$CC" -std=c11 -O2 -Wall -Wextra \
    -I"$FIRMWARE_DIR/components/app_face/include" \
    -I"$FIRMWARE_DIR/components/app_face" \
    "$FIRMWARE_DIR/components/app_face/app_face.c" \
    "$FIRMWARE_DIR/components/app_face/face_prim.c" \
    "$FIRMWARE_DIR/components/app_face/face_style.c" \
    "$FIRMWARE_DIR/components/app_face/face_draw.c" \
    "$TESTS_DIR/test_face_render.c" \
    -lm -o "$OUT"

if [ "${1:-}" = "--dump" ] && [ -n "${2:-}" ]; then
    mkdir -p "$2"
    exec "$OUT" "$GOLDEN" --dump "$2"
fi
exec "$OUT" "$GOLDEN"
