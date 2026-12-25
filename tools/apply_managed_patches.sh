#!/usr/bin/env bash
# Apply the managed-component DVP driver fix to the local copy that
# `idf.py reconfigure` extracts from .idf_components.
#
# managed_components/ is gitignored and re-materialised on every reconfigure,
# so the patch must be re-applied after each reconfigure. The target is
# verified by content hash before patching; an already-patched tree (the
# sentinel is the NULL-guard in dvp_vsync_isr) is skipped silently so a
# rebuild in the same container does not fail.
#
# Run from the project root, inside the IDF container.
set -euo pipefail

PATCH_FILE="${PWD}/patches/esp_cam_sensor-2.4.0-dvp.patch"
COMPONENT_DIR="${PWD}/managed_components/espressif__esp_cam_sensor"
TARGET="${COMPONENT_DIR}/src/driver_dvp/esp_cam_ctlr_dvp_cam.c"
PRISTINE_MD5="e9c94cece040855016e6af9fca67ac23"

if [ ! -f "${TARGET}" ]; then
    echo "ERROR: DVP driver not found at ${TARGET} (component not downloaded?)" >&2
    exit 1
fi

actual=$(md5sum "${TARGET}" | awk '{print $1}')
if [ "${actual}" = "${PRISTINE_MD5}" ]; then
    echo "apply_managed_patches: applying DVP fix to ${TARGET}"
    patch -p1 -d "${COMPONENT_DIR}" < "${PATCH_FILE}"
    echo "apply_managed_patches: done"
    exit 0
fi

if grep -q "dvp->event_queue == NULL" "${TARGET}"; then
    echo "apply_managed_patches: DVP fix already applied to ${TARGET}"
    exit 0
fi

echo "ERROR: patch target ${TARGET} is neither pristine (${PRISTINE_MD5}) nor already patched (md5=${actual})" >&2
exit 1
