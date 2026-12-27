#!/usr/bin/env bash
# Apply source patches to the ESP-IDF tree inside the build container.
#
# The IDF image is mounted read-write for the build (docker_run mounts
# /project and the component cache, but /opt/esp/idf is part of the image).
# Each docker_run starts a FRESH container from the image, so /opt/esp/idf is
# pristine at the start of every build. This script therefore always sees a
# clean tree and must apply the patch, then verify the result by content hash.
#
# Idempotence is by exact content hash (same pattern as
# apply_managed_patches.sh):
#   - PRISTINE_MD5: never patched  -> apply, confirm result == PATCHED_MD5.
#   - PATCHED_MD5:  already carries exactly this patch -> no-op.
#   - anything else (drifted image, half-applied tree): hard ERROR.
#
# Run from inside the IDF container (via build.sh docker_run). IDF_PATH is
# /opt/esp/idf in espressif/idf:v5.5.4.
set -euo pipefail

if [ -z "${IDF_PATH:-}" ]; then
    echo "ERROR: IDF_PATH not set; run inside the IDF container" >&2
    exit 1
fi

# Resolve the patch relative to this script, not ${PWD}: build.sh invokes this
# from /project, but a caller that runs it from another cwd must still find it.
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
PATCH_FILE="${SCRIPT_DIR}/../patches/esp_wifi-5.5.4-wifi_netif-tx.patch"
TARGET="${IDF_PATH}/components/esp_wifi/src/wifi_netif.c"
# Pinned to the exact v5.5.4 source in espressif/idf:v5.5.4. A base image
# upgrade must recompute BOTH hashes (see the note at the bottom).
PRISTINE_MD5="3b9e4e5683a265f8793acc8a6c86d35c"
PATCHED_MD5="e307b39ed651cbb6fb69fb9f8e562c02"

if [ ! -f "${PATCH_FILE}" ]; then
    echo "ERROR: ${PATCH_FILE} not found (patch file missing?)" >&2
    exit 1
fi

if [ ! -f "${TARGET}" ]; then
    echo "ERROR: ${TARGET} not found (is IDF_PATH ${IDF_PATH} correct?)" >&2
    exit 1
fi

actual=$(md5sum "${TARGET}" | awk '{print $1}')
if [ "${actual}" = "${PATCHED_MD5}" ]; then
    echo "apply_idf_patches: wifi_netif tx_by_ref fix already applied to ${TARGET}"
    exit 0
fi

if [ "${actual}" = "${PRISTINE_MD5}" ]; then
    echo "apply_idf_patches: applying wifi_netif tx_by_ref fix to ${TARGET}"
    patch -p1 -d "${IDF_PATH}" < "${PATCH_FILE}"
    after=$(md5sum "${TARGET}" | awk '{print $1}')
    if [ "${after}" != "${PATCHED_MD5}" ]; then
        echo "ERROR: wifi_netif patch applied but produced md5 ${after} (expected ${PATCHED_MD5})" >&2
        exit 1
    fi
    echo "apply_idf_patches: done"
    exit 0
fi

echo "ERROR: ${TARGET} is neither pristine nor the expected patched product (md5=${actual})" >&2
echo "This is likely an IDF base-image change (espressif/idf:v5.5.4) or a half-applied tree." >&2
exit 1

# --- Recompute after changing the patch or the base image --------------
# 1. Extract the pristine source from the image:
#      docker run --rm espressif/idf:v5.5.4 \
#        cat /opt/esp/idf/components/esp_wifi/src/wifi_netif.c > /tmp/pristine.c
#      md5sum /tmp/pristine.c            # -> PRISTINE_MD5
# 2. Apply the patch and hash:
#      cp /tmp/pristine.c /tmp/patched.c
#      patch /tmp/patched.c < patches/esp_wifi-5.5.4-wifi_netif-tx.patch
#      md5sum /tmp/patched.c             # -> PATCHED_MD5
