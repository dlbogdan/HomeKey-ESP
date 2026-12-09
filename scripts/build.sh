#!/bin/sh
# Build HomeKey-ESP32 with ESP-IDF.
#
#   scripts/build.sh                     # build firmware + web UI
#   scripts/build.sh size
#   scripts/build.sh flash -p /dev/ttyUSB0
#   scripts/build.sh -B build-encrypted \
#       -DSDKCONFIG=sdkconfig.encrypted \
#       -DSDKCONFIG_DEFAULTS="sdkconfig.defaults;sdkconfig.defaults.encrypted"
#
# Any argument is passed straight to idf.py; with no argument the action is "build".
#
# ESP-IDF version: the release workflow pins one, and this script reads that pin from
# .github/workflows/esp32.yml so a local build uses the same toolchain CI does. Set
# IDF_PATH to override it outright, IDF_VERSION to pick a different installed version.
#
# The web UI is not a separate step: main/CMakeLists.txt wires a `webui` target
# (bun install && bun run build) into littlefs_create_partition_image(), so a normal
# build also produces the UI image. That target is skipped when CI is set in the
# environment, because the release workflow builds the UI itself - set CI=true here to
# get the same behaviour.
#
# OTA note: the release artifact *.firmware.ota.bin is build/HomeKey-ESP32.bin renamed,
# which is what /ota/firmware takes. The *.firmware.factory.bin artifact is the merged
# image (bootloader + partition table + app) and must not be uploaded to a device that
# already runs firmware.

set -e

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

WORKFLOW="$ROOT/.github/workflows/esp32.yml"
PIN=""
if [ -f "$WORKFLOW" ]; then
    PIN=$(awk '$1=="esp_idf_version:"{print $2; exit}' "$WORKFLOW")
fi

# The repo's pin wins over an IDF_PATH inherited from the shell, because a project
# built with the wrong toolchain is not the artifact CI ships. IDF_VERSION overrides
# the pin; if nothing matches the pin, IDF_PATH or the newest installed version is used.
# The pin already carries its leading "v" (v5.5.5), matching the install directory name.
WANTED=""
WANTED_VER=${IDF_VERSION-$PIN}
for version in $WANTED_VER; do
    if [ -n "$version" ] && [ -f "$HOME/.espressif/$version/esp-idf/export.sh" ]; then
        WANTED="$HOME/.espressif/$version/esp-idf"
    fi
done

if [ -z "$WANTED" ] && [ -n "${IDF_PATH:-}" ] && [ -f "$IDF_PATH/export.sh" ]; then
    WANTED=$IDF_PATH
fi
if [ -z "$WANTED" ]; then
    WANTED=$(ls -d "$HOME"/.espressif/v*/esp-idf 2>/dev/null | sort -V | tail -1)
fi

if [ -n "${IDF_PATH:-}" ] && [ -n "$WANTED" ] && [ "$IDF_PATH" != "$WANTED" ] &&
    [ -z "${IDF_VERSION:-}" ]; then
    echo "Note: IDF_PATH is $IDF_PATH, but this repo pins IDF ${PIN:-unknown}." >&2
    echo "      Building with $WANTED. Override with IDF_VERSION=<version>." >&2
fi

IDF_PATH=$WANTED

if [ -z "${IDF_PATH:-}" ] || [ ! -f "$IDF_PATH/export.sh" ]; then
    echo "ESP-IDF not found (wanted ${WANTED_VER:-nothing}). Install it, or set IDF_PATH." >&2
    exit 1
fi

echo "Using $IDF_PATH"

# IDF 5.5's export.sh dies with "KeyError: IDF_PATH_OLD" unless IDF_PATH is already in
# the environment when it is sourced, and it picks the wrong venv without
# IDF_PYTHON_ENV_PATH. Both are exported first; the venv under IDF_TOOLS_PATH matches
# the checkout directory name (v5.5.5 -> tools/python/v5.5.5/venv).
TOOLS_PATH=${IDF_TOOLS_PATH:-$HOME/.espressif/tools}
export IDF_PATH
if [ -z "${IDF_PYTHON_ENV_PATH:-}" ]; then
    # The venv directory is named after the IDF checkout's parent: .../v5.5.5/esp-idf
    # corresponds to tools/python/v5.5.5/venv.
    IDF_VER=$(basename "$(dirname "$IDF_PATH")")
    if [ -x "$TOOLS_PATH/python/$IDF_VER/venv/bin/python" ]; then
        export IDF_PYTHON_ENV_PATH="$TOOLS_PATH/python/$IDF_VER/venv"
    fi
fi

# export.sh touches variables that may be unset, so keep -u away from it, and keep its
# own output out of the way unless it fails.
if ! . "$IDF_PATH/export.sh" > "$TMP/export.log" 2>&1; then
    cat "$TMP/export.log" >&2
    echo "Sourcing $IDF_PATH/export.sh failed (see above)." >&2
    echo "Hint: set IDF_PATH and IDF_PYTHON_ENV_PATH by hand, or run the installer's export.sh." >&2
    exit 1
fi

cd "$ROOT"

if [ $# -eq 0 ]; then
    set -- build
fi

# --ccache is what CI passes; only use it when ccache is actually installed.
CCACHE_OPT=""
if command -v ccache >/dev/null 2>&1; then CCACHE_OPT=--ccache; fi

"$IDF_PATH/tools/idf.py" $CCACHE_OPT "$@"

# Point at the two files the OTA endpoint takes, once a build has actually run.
for arg in "$@"; do
    case "$arg" in
        build | all | flash | menuconfig)
            for f in build/HomeKey-ESP32.bin build/spiffs.bin; do
                if [ -f "$f" ]; then
                    printf '%s  %s bytes\n' "$f" "$(wc -c < "$f" | tr -d ' ')"
                fi
            done
            if [ -f build/HomeKey-ESP32.bin ]; then
                # ESP-IDF resolves the version from git at configure time, so an
                # incremental build keeps reporting the version of whenever the build
                # directory was first configured. The version string is how a mounted
                # device is identified, so say when it has gone stale. The app descriptor
                # sits at 0x20 in the image and its version field 8 bytes into that.
                IMAGED_VER=$(dd if=build/HomeKey-ESP32.bin bs=1 skip=40 count=31 2>/dev/null | tr -d '\0')
                HERE_VER=$(git -C "$ROOT" describe --dirty --tags --always 2>/dev/null)
                if [ -n "$IMAGED_VER" ] && [ -n "$HERE_VER" ] && [ "$IMAGED_VER" != "$HERE_VER" ]; then
                    echo "Version in the image is '$IMAGED_VER', this checkout is '$HERE_VER'." >&2
                    echo "Run '$0 reconfigure' to refresh it." >&2
                fi
            fi
            break
            ;;
    esac
done
