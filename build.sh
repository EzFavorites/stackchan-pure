#!/usr/bin/env bash
# Build the C firmware inside espressif/idf:v5.5.4.
# Usage: ./build.sh [idf.py arguments...]
#   ./build.sh build
#   ./build.sh menuconfig
#   ESP_PORT=/dev/cu.usbmodem1101 ./build.sh -p /dev/ttyUSB0 flash monitor
set -euo pipefail

IMAGE="${IDF_IMAGE:-espressif/idf:v5.5.4}"
PROJECT_DIR="$(cd "$(dirname "$0")" && pwd)"

# --- Locate Docker CLI -------------------------------------------------
# PATH first; fall back to Kiri.app (the current engine on this Mac).
# The old OrbStack symlinks are dead, so do not rely on ~/.orbstack/bin.
resolve_docker() {
    if command -v docker >/dev/null 2>&1; then
        command -v docker
        return
    fi
    local kiri="/Applications/Kiri.app/Contents/Resources/bin/docker"
    if [ -x "$kiri" ]; then
        echo "$kiri"
        return
    fi
    echo "docker CLI not found (checked PATH and $kiri)" >&2
    exit 1
}
DOCKER="$(resolve_docker)"

# --- Stage the web dashboard -------------------------------------------
# The dashboard source lives in ./web and is maintained in this repo; the
# built single-file bundle is tracked at web/dist/index.html so the firmware
# builds without Node. Rebuild it with: (cd web && npm ci && npm run build)
WEB_INDEX="$PROJECT_DIR/web/dist/index.html"
mkdir -p "$PROJECT_DIR/components/app_web"
if [ -f "$WEB_INDEX" ]; then
    python3 "$PROJECT_DIR/tools/gen_web_asset.py" "$WEB_INDEX" \
        "$PROJECT_DIR/components/app_web/web_asset.h"
else
    echo "error: $WEB_INDEX not found; build the dashboard first:" >&2
    echo "       (cd web && npm ci && npm run build)" >&2
    exit 1
fi

# --- Bake PCM phrase assets --------------------------------------------
# Baked phrases are vendored under ./assets/tts (migrated from stackchan-kai).
ASSETS_DIR="$PROJECT_DIR/assets/tts"
if [ -d "$ASSETS_DIR" ]; then
    python3 "$PROJECT_DIR/tools/gen_assets.py" "$ASSETS_DIR" \
        "$PROJECT_DIR/components/app_audio/assets"
else
    echo "warning: $ASSETS_DIR not found; playback asset table will be empty" >&2
    python3 "$PROJECT_DIR/tools/gen_assets.py" "$PROJECT_DIR/components/app_audio/.empty_assets" \
        "$PROJECT_DIR/components/app_audio/assets" || true
fi

# --- Tracker cascade data ----------------------------------------------
# The C table components/app_tracker/tracker_cascade_data.c is checked in.
# If a cascade_data.rs source is dropped at assets/cascade_data.rs, it is
# regenerated on build; otherwise the checked-in table is used as-is.
CASCADE_RS="$PROJECT_DIR/assets/cascade_data.rs"
if [ -f "$CASCADE_RS" ]; then
    python3 "$PROJECT_DIR/tools/gen_cascade_data.py" "$CASCADE_RS" \
        "$PROJECT_DIR/components/app_tracker"
fi

# --- Persistent component cache ----------------------------------------
mkdir -p "$PROJECT_DIR/.idf_components"

# --- Optional serial device passthrough --------------------------------
DEV_ARGS=()
if [ -n "${ESP_PORT:-}" ]; then
    DEV_ARGS+=(--device "$ESP_PORT:/dev/ttyUSB0")
fi

# Any invocation that compiles firmware or drives a CMake configure needs the
# managed DVP driver patch in place first: configure/reconfigure re-extracts
# managed_components/ (gitignored) from the .idf_components cache when the
# project is not configured yet, so the pristine driver is what gets compiled
# and flashed unless the patch runs after that configure and before the build.
#
# Subcommands that compile or configure (verified against IDF 5.5's
# tools/idf_py_actions):
#   - build targets: build/all, app, bootloader, partition-table, efuse-* tables
#   - flash targets (each builds first): flash, app-flash, bootloader-flash,
#     partition-table-flash, encrypted-flash, encrypted-app-flash
#   - targets that depend on `all`: uf2, uf2-app, dfu, dfu-flash, qemu, merge-bin
#   - size/size-components/size-files (size_target runs run_target('all'))
#     and menuconfig (build_target -> ensure_build_directory)
#   - configure commands: reconfigure, set-target, confserver
# Non-compiling subcommands (clean, fullclean, monitor, gdb, erase-flash, ...)
# stay on the bare `idf.py` path.
COMPILES=0
for a in "$@"; do
    case "$a" in
        build|all|app|bootloader|partition-table|\
        efuse-common-table|efuse-custom-table|show-efuse-table|\
        flash|*-flash|uf2|uf2-app|dfu|dfu-flash|qemu|merge-bin|\
        size|size-components|size-files|menuconfig|\
        reconfigure|set-target|confserver)
            COMPILES=1 ;;
    esac
done

docker_run() {
    "$DOCKER" run --rm -i \
        ${DEV_ARGS[@]+"${DEV_ARGS[@]}"} \
        -v "$PROJECT_DIR:/project" \
        -v "$PROJECT_DIR/.idf_components:/root/.cache/idf_components" \
        -w /project \
        -e IDF_COMPONENT_CACHE_PATH=/root/.cache/idf_components \
        "$IMAGE" "$@"
}

# --- sdkconfig drift guard ----------------------------------------------
# sdkconfig is generated ONCE from sdkconfig.defaults; running
# `idf.py reconfigure` does NOT re-apply a defaults line for an option that is
# already present in sdkconfig. So editing sdkconfig.defaults silently keeps
# the stale value until sdkconfig is deleted and re-derived. Without this the
# build (and flash) happily ships firmware that doesn't carry the requested
# config. Options that exist in sdkconfig.defaults but not in sdkconfig (e.g.
# target-specific) are reported as a warning only; a genuine value mismatch is
# fatal.
if [ "$COMPILES" = 1 ] && [ -f "$PROJECT_DIR/sdkconfig" ] && [ -f "$PROJECT_DIR/sdkconfig.defaults" ]; then
    awk '
        # Canonical value per key: "KEY=VALUE" for a set option, "KEY=off"
        # for a not-set option. `KEY=n` and `# KEY is not set` are the same
        # semantic state in Kconfig, so both normalise to "KEY=off".
        function canon(line,   key) {
            if (line ~ /^# [A-Za-z_][A-Za-z0-9_]* is not set$/) {
                key = line; sub(/^# /, "", key); sub(/ is not set$/, "", key)
                return key "=off"
            }
            if (line ~ /^[A-Za-z_][A-Za-z0-9_]*=/) {
                key = line; sub(/=.*/, "", key)
                if (line ~ /^[A-Za-z_][A-Za-z0-9_]*=n$/) return key "=off"
                return line
            }
            return ""
        }
        {
            c = canon($0)
            if (c == "") next
            k = c; sub(/=.*/, "", k)
            # Compare by filename, not NR==FNR: an empty defaults file would
            # otherwise make every sdkconfig line look like a defaults line.
            if (FILENAME == ARGV[1]) want[k] = c
            else                      have[k] = c
        }
        END {
            for (k in want) {
                if (k in have) {
                    if (have[k] != want[k])
                        print "MISMATCH\t" k "\tdefaults " want[k] "\tgenerated " have[k]
                } else {
                    print "ABSENT\t" want[k]
                }
            }
        }
    ' "$PROJECT_DIR/sdkconfig.defaults" "$PROJECT_DIR/sdkconfig" > /tmp/.sdkcfg_drift.$$

    ABSENT=$(grep '^ABSENT' /tmp/.sdkcfg_drift.$$ || true)
    MISMATCH=$(grep '^MISMATCH' /tmp/.sdkcfg_drift.$$ || true)
    rm -f /tmp/.sdkcfg_drift.$$

    if [ -n "$ABSENT" ]; then
        echo "warning: sdkconfig.defaults option(s) not present in sdkconfig:" >&2
        echo "$ABSENT" | awk -F '\t' '{ printf "  %s\n", $2 }' >&2
        echo "(they will be derived on the next clean configure)" >&2
    fi
    if [ -n "$MISMATCH" ]; then
        echo "sdkconfig drift: sdkconfig.defaults and the generated sdkconfig disagree:" >&2
        echo "$MISMATCH" | awk -F '\t' '{ printf "  %-52s %s\n", $2, $3 " vs " $4 }' >&2
        echo "" >&2
        echo "reconfigure will NOT fix this; sdkconfig is gitignored, delete it and" >&2
        echo "rebuild so it is re-derived from sdkconfig.defaults:" >&2
        echo "  rm sdkconfig && ./build.sh build" >&2
        exit 1
    fi
fi

if [ "$COMPILES" = 1 ]; then
    # reconfigure (may re-extract managed_components/) -> apply the patch ->
    # run the requested idf.py actions. The patch script verifies its target
    # by content hash: pristine -> apply, already patched -> no-op, anything
    # else (stale tree / drifted patch) -> hard-fail (exit 1), so this is safe
    # for `build`, `flash`, and `build flash` alike. The explicit reconfigure
    # also guarantees the later `flash` sees no pending reconfigure that could
    # re-extract the pristine component.
    docker_run bash -c '
        set -euo pipefail
        idf.py reconfigure
        bash /project/tools/apply_managed_patches.sh
        # IDF source patch: /opt/esp/idf is part of the container image and
        # pristine at the start of every docker_run (fresh container), so the
        # apply script is idempotent by content hash. Must run after
        # reconfigure and before the build so the compiled wifi_netif.c
        # carries the tx_by_ref->copy fix.
        bash /project/tools/apply_idf_patches.sh
        idf.py "$@"
    ' _ "$@"
else
    # Non-compiling invocations (clean, fullclean, monitor, gdb, erase-flash,
    # ...) run idf.py as-is. menuconfig/size/size-components/size-files are
    # COMPILES=1: they drive a configure or the `all` target, so they need the
    # patches applied first.
    docker_run idf.py "$@"
fi

# --- Internal RAM budget guard ------------------------------------------
# After any compiling invocation, verify the static internal DRAM budget on
# the host (the container mounts $PROJECT_DIR as /project, so build/ is
# visible here). See docs/MEMORY.md.
if [ "$COMPILES" = 1 ]; then
    ELF="$PROJECT_DIR/build/stackchan-pure.elf"
    if [ -f "$ELF" ]; then
        python3 "$PROJECT_DIR/tools/check_mem_budget.py" "$ELF"
    else
        echo "warning: $ELF not found; skipping mem budget guard" >&2
    fi
fi
