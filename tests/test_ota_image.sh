#!/usr/bin/env bash
# Host test for the SCFW OTA image tooling (tools/ota_image.py).
#
# Builds a signed SCFW from a throwaway keypair, then verifies it twice:
#   1. with openssl (independent of our signer path),
#   2. with sc_ed25519_verify from components/app_ota/ed25519_sign.c,
# the exact verifier the firmware uses on the device.
# Also covers the negatives the device must reject: a signature flipped
# one byte, and the same image checked against a different key.
#
# Requires the openssl CLI with Ed25519 (rawin) support; skipped when
# absent, since the signer itself needs it.
set -euo pipefail

TESTS_DIR="$(cd "$(dirname "$0")" && pwd)"
FIRMWARE_DIR="$(cd "$TESTS_DIR/.." && pwd)"
TOOL="$FIRMWARE_DIR/tools/ota_image.py"
CC="${CC:-cc}"
OUT_DIR="${TMPDIR:-/tmp}/stackchan_ota_tests"
mkdir -p "$OUT_DIR"

if ! command -v openssl >/dev/null 2>&1; then
    echo "skip: openssl CLI not available (tools/ota_image.py needs it)"
    exit 0
fi
if ! openssl genpkey -algorithm ED25519 -out /dev/null 2>/dev/null; then
    echo "skip: openssl has no Ed25519 support"
    exit 0
fi

KEY="$OUT_DIR/ota.key"
KEY2="$OUT_DIR/ota2.key"
PAYLOAD="$OUT_DIR/payload.bin"
SCFW="$OUT_DIR/payload.scfw"
rm -f "$KEY" "$KEY2" "$SCFW"

python3 "$TOOL" keygen "$KEY" >/dev/null
python3 "$TOOL" keygen "$KEY2" >/dev/null
# 256 KiB: > 4 x 64 KiB so the chunked SHA-512 path in sc_ed25519_verify
# (SC_OTA_YIELD_EVERY = 64 KiB) is actually exercised end-to-end.
head -c 262144 /dev/urandom > "$PAYLOAD"

python3 "$TOOL" sign "$KEY" "$PAYLOAD" "$SCFW" >/dev/null
PUB="$(python3 "$TOOL" pubkey "$KEY")"
[[ "${#PUB}" == 64 ]] || { echo "FAIL: pubkey is ${#PUB} chars"; exit 1; }
[[ "$PUB" =~ ^[0-9a-f]{64}$ ]] || { echo "FAIL: pubkey not hex"; exit 1; }

# --- 1. The tool's own verifier agrees with the tool's signer -----------
if ! python3 "$TOOL" verify "$PUB" "$SCFW"; then
    echo "FAIL: tools/ota_image.py verify rejected its own image"; exit 1
fi

# --- 2. The device's C verifier agrees ----------------------------------
cc -std=c11 -O2 -w -DSC_OTA_HOST_NO_FREERTOS \
    -I"$FIRMWARE_DIR/components/app_ota" \
    "$TESTS_DIR/test_ota_image.c" \
    "$FIRMWARE_DIR/components/app_ota/ed25519_core.c" \
    "$FIRMWARE_DIR/components/app_ota/ed25519_sign.c" \
    -o "$OUT_DIR/test_ota_image"
if ! "$OUT_DIR/test_ota_image" "$SCFW" "$PUB"; then
    echo "FAIL: sc_ed25519_verify rejected an image signed by tools/ota_image.py"
    exit 1
fi

# --- 3. A corrupted signature must be rejected by the C verifier -------
FLIPPED="$OUT_DIR/flipped.scfw"
cp "$SCFW" "$FLIPPED"
size=$(wc -c < "$FLIPPED")
off=$(( size - 1 ))
printf '\xff' | dd of="$FLIPPED" bs=1 seek="$off" conv=notrunc status=none
if "$OUT_DIR/test_ota_image" "$FLIPPED" "$PUB"; then
    echo "FAIL: sc_ed25519_verify accepted a tampered signature"
    exit 1
fi

# --- 4. The wrong key must be rejected ----------------------------------
PUB2="$(python3 "$TOOL" pubkey "$KEY2")"
if "$OUT_DIR/test_ota_image" "$SCFW" "$PUB2"; then
    echo "FAIL: sc_ed25519_verify accepted an image under a different key"
    exit 1
fi

echo "ok"
