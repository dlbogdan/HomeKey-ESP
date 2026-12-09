#!/bin/sh
# Upload firmware and/or the web UI to a HomeKey-ESP32 over its own web API.
#
#   scripts/ota_upload.sh 192.168.1.50 firmware          # application only
#   scripts/ota_upload.sh 192.168.1.50 firmware -n       # check only, upload nothing
#   scripts/ota_upload.sh 192.168.1.50 both -y           # application + web UI
#
# Options
#   -b FILE   firmware image   (default build/HomeKey-ESP32.bin)
#   -s FILE   web UI image     (default build/spiffs.bin, named littlefs.bin in releases)
#   -n        check only: reachability, sizes, current version and partition
#   -y        skip the prompt that guards the web UI upload
#
# Two things this script exists to get right:
#
# 1. curl sends "Expect: 100-continue" for request bodies over 1 kB. esp_http_server
#    never answers it, and the upload dies with "curl: (1) Received HTTP/0.9 when not
#    allowed" without ever reaching the device's OTA handler. The Expect header is
#    therefore cleared on every upload.
#
# 2. The two uploads have very different failure modes. A firmware upload goes to the
#    inactive app slot and is only selected after esp_ota_end() validates the image, so
#    a failed or interrupted attempt leaves the running firmware untouched. The web UI
#    upload erases the whole spiffs partition before writing anything, with no rollback:
#    an interrupted upload leaves the device running but with no web UI and no captive
#    portal page, recoverable only over serial. So it is refused without a prompt.

set -e

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
FIRMWARE="$ROOT/build/HomeKey-ESP32.bin"
WEBUI="$ROOT/build/spiffs.bin"
CHECK_ONLY=0
ASSUME_YES=0

usage() {
    awk 'NR > 1 && /^#/ { sub(/^# ?/, ""); print; next } NR > 1 { exit }' "$0"
    exit 1
}

# Host and mode may be given in either order.
MODE=""
HOST=""
while [ $# -gt 0 ]; do
    case "$1" in
        -b) FIRMWARE=$2; shift 2 ;;
        -s) WEBUI=$2; shift 2 ;;
        -n) CHECK_ONLY=1; shift ;;
        -y) ASSUME_YES=1; shift ;;
        -h | --help) usage ;;
        firmware | filesystem | littlefs | both) MODE=$1; shift ;;
        *) HOST=$1; shift ;;
    esac
done

if [ -z "$HOST" ] || [ -z "$MODE" ]; then
    echo "Need both a device address and a mode." >&2
    usage
fi

# Partition sizes come from the table this repo ships, so a change there shows up here
# instead of overrunning a slot.
APP_MAX=$(awk -F, '$1=="app0"{gsub(/ /,"");print $5}' "$ROOT/with_ota.csv")
FS_MAX=$(awk -F, '$1=="spiffs"{gsub(/ /,"");print $5}' "$ROOT/with_ota.csv")
# The table is written in hex (0x1E0000); the comparisons below need decimal.
APP_MAX=$(printf '%d' "${APP_MAX:-1966080}" 2>/dev/null || echo 1966080)
FS_MAX=$(printf '%d' "${FS_MAX:-131072}" 2>/dev/null || echo 131072)

TMP=$(mktemp -d)
trap 'rm -rf "$TMP"' EXIT

# Version, running partition and progress come from the WebSocket API. Optional: the
# upload works without it, verification is just weaker.
RUNTIME=""
for c in bun node; do
    if command -v "$c" >/dev/null 2>&1; then RUNTIME=$c; break; fi
done

ask_device() { # ask_device <message> [message...]
    if [ -z "$RUNTIME" ]; then
        echo "  (no bun or node: skipping device queries)"
        return 0
    fi
    cat > "$TMP/q.mjs" <<'JS'
const url = process.argv[2];
const msgs = process.argv.slice(3);
const ws = new WebSocket(url);
ws.onopen = () => msgs.forEach((m) => ws.send(m));
ws.onmessage = (e) => console.log(String(e.data));
setTimeout(() => { ws.close(); process.exit(0); }, 4000);
JS
    "$RUNTIME" "$TMP/q.mjs" "ws://$HOST/ws" "$@" 2>/dev/null |
        grep -aE '"type":"(ota_info|sysinfo|error)"' || true
}

http_code() {
    curl -sS -m 8 -o /dev/null -w '%{http_code}' "http://$HOST/" 2>/dev/null || echo 000
}

check_image() { # check_image <path> <limit> <label>
    if [ ! -f "$1" ]; then
        echo "Missing $3 image: $1" >&2
        exit 1
    fi
    SIZE=$(wc -c < "$1" | tr -d ' ')
    if [ "$SIZE" -gt "$2" ]; then
        echo "$3 image is $SIZE bytes, the partition holds $2. Refusing to upload." >&2
        exit 1
    fi
    echo "  $3: $1  $SIZE bytes (limit $2)"
}

upload() { # upload <path> <route suffix>
    echo "=== uploading $2: $1"
    # esp_http_server can still be holding the socket of the WebSocket probe above when
    # the upload starts, and then the POST gets a response curl cannot parse ("Received
    # HTTP/0.9 when not allowed"). A failed firmware attempt is safe by construction:
    # the image sits in the inactive slot and is never selected until esp_ota_end() has
    # validated it, so the running firmware is untouched. Retrying is what cleared it.
    attempt=1
    while [ "$attempt" -le 3 ]; do
        if curl -sS -m 900 -H 'Expect:' -X POST --data-binary "@$1" "http://$HOST/ota/$2"; then
            echo
            return 0
        fi
        echo "(attempt $attempt failed)"
        attempt=$((attempt + 1))
        if [ "$attempt" -le 3 ]; then
            sleep 20
            if [ "$(http_code)" != "200" ]; then
                echo "Device stopped answering between attempts." >&2
                return 1
            fi
        fi
    done
    return 1
}

echo "=== device: $HOST"
CODE=$(http_code)
if [ "$CODE" != "200" ]; then
    echo "Device did not answer over HTTP (got $CODE). Aborting." >&2
    exit 1
fi
ask_device '{"type":"sysinfo"}' '{"type":"ota_info"}'

DO_FW=0
DO_FS=0
case "$MODE" in
    firmware) DO_FW=1 ;;
    filesystem | littlefs) DO_FS=1 ;;
    both) DO_FW=1; DO_FS=1 ;;
esac

if [ "$DO_FW" = 1 ]; then
    check_image "$FIRMWARE" "$APP_MAX" firmware
fi
if [ "$DO_FS" = 1 ]; then
    check_image "$WEBUI" "$FS_MAX" "web UI"
    if [ "$CHECK_ONLY" = 0 ] && [ "$ASSUME_YES" = 0 ]; then
        echo
        echo "The web UI upload erases the whole spiffs partition before writing. If the"
        echo "transfer is interrupted the device keeps running but loses its web UI and"
        echo "captive portal, and can only be repaired over serial."
        printf 'Upload the web UI image? [y/N] '
        REPLY=$(head -n 1 2>/dev/null || echo "")
        case "$REPLY" in
            [yY] | [yY][eE][sS]) ;;
            *) DO_FS=0; echo "Web UI upload skipped." ;;
        esac
    fi
fi

if [ "$CHECK_ONLY" = 1 ]; then
    echo "Check only, nothing uploaded."
    exit 0
fi

if [ "$DO_FS" = 1 ]; then
    echo
    echo "WARNING: spiffs is erased before the web UI image is written. Keep the device"
    echo "powered and the network up until the upload reports Update Complete."
fi

if [ "$DO_FW" = 1 ]; then
    upload "$FIRMWARE" firmware
fi
if [ "$DO_FS" = 1 ]; then
    upload "$WEBUI" littlefs
fi

echo "=== waiting for the device to come back"
sleep 20
i=0
while [ "$i" -lt 30 ]; do
    i=$((i + 1))
    CODE=$(http_code)
    if [ "$CODE" = "200" ]; then break; fi
    sleep 5
done
if [ "$CODE" != "200" ]; then
    echo "Device still not answering after $((20 + i * 5)) s." >&2
    exit 1
fi

echo "=== after"
ask_device '{"type":"sysinfo"}' '{"type":"ota_info"}'

# A web UI upload is only proven by the bundles the device now serves, so compare them
# against the ones this checkout built.
if [ "$DO_FS" = 1 ] && [ -f "$ROOT/data/dist/index.html.gz" ]; then
    echo "=== assets served by the device"
    curl -sS -m 10 --compressed "http://$HOST/" | grep -aoE '(src|href)="[^"]+"' | sort -u
    echo "=== assets built here"
    gunzip -c "$ROOT/data/dist/index.html.gz" | grep -aoE '(src|href)="[^"]+"' | sort -u
fi
