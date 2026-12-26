#!/usr/bin/env bash
# Apply the managed-component DVP driver fix to the local copy that
# `idf.py reconfigure` extracts from .idf_components.
#
# managed_components/ is gitignored but PERSISTS across builds; `idf.py
# reconfigure` does NOT re-extract it from .idf_components when the tree is
# already present (verified: a stale tree is left byte-identical). So the
# patch must be applied after every clean extraction, and a stale tree from
# an OLDER patch version must be REJECTED, not silently accepted.
#
# The target is verified by exact content hash on BOTH sides:
#   - PRISTINE_MD5: never patched -> apply the patch, then confirm the result
#     matches PATCHED_MD5 (fails the build if the patch drifts or fuzzes).
#   - PATCHED_MD5: already carries exactly this patch -> no-op.
#   - anything else (e.g. an older patch product, a half-applied tree, or a
#     different component version): hard ERROR. The caller must delete
#     managed_components/ and let reconfigure re-extract pristine.
#
# Run from the project root, inside the IDF container.
set -euo pipefail

PATCH_FILE="${PWD}/patches/esp_cam_sensor-2.4.0-dvp.patch"
COMPONENT_DIR="${PWD}/managed_components/espressif__esp_cam_sensor"
TARGET="${COMPONENT_DIR}/src/driver_dvp/esp_cam_ctlr_dvp_cam.c"
# Both hashes are pinned on purpose: any legitimate change to the patch or the
# component version MUST update them (otherwise the build hard-fails loudly).
# Recompute after editing patches/esp_cam_sensor-2.4.0-dvp.patch:
#   pristine=$(find .idf_components -name esp_cam_ctlr_dvp_cam.c | head -1)
#   md5sum "$pristine"
#   tmp=$(mktemp -d); cp -r .idf_components/*/espressif__esp_cam_sensor_*/* "$tmp"/
#   patch -p1 -d "$tmp" < patches/esp_cam_sensor-2.4.0-dvp.patch
#   md5sum "$tmp/src/driver_dvp/esp_cam_ctlr_dvp_cam.c"
PRISTINE_MD5="e9c94cece040855016e6af9fca67ac23"
PATCHED_MD5="5099394604dcaf86e37a800c954ced45"

if [ ! -f "${TARGET}" ]; then
    echo "ERROR: DVP driver not found at ${TARGET} (component not downloaded?)" >&2
    exit 1
fi

actual=$(md5sum "${TARGET}" | awk '{print $1}')
if [ "${actual}" = "${PATCHED_MD5}" ]; then
    echo "apply_managed_patches: DVP fix already applied to ${TARGET}"
    exit 0
fi

if [ "${actual}" = "${PRISTINE_MD5}" ]; then
    echo "apply_managed_patches: applying DVP fix to ${TARGET}"
    patch -p1 -d "${COMPONENT_DIR}" < "${PATCH_FILE}"
    after=$(md5sum "${TARGET}" | awk '{print $1}')
    if [ "${after}" != "${PATCHED_MD5}" ]; then
        echo "ERROR: DVP patch applied but produced unexpected md5 ${after} (expected ${PATCHED_MD5})" >&2
        exit 1
    fi
    echo "apply_managed_patches: done"
    exit 0
fi

echo "ERROR: DVP driver ${TARGET} is neither pristine nor the expected patched product (md5=${actual})" >&2
echo "This is likely a stale managed_components/ tree from an older patch version." >&2
echo "Delete it and rebuild so reconfigure re-extracts pristine:" >&2
echo "  rm -rf managed_components && ./build.sh build" >&2
exit 1
