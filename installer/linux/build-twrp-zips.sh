#!/usr/bin/env bash
set -euo pipefail

# Build TWRP flashable zip packages for Silex Linux (Redmi 9A / dandelion)
# Outputs:
#   1. dist/releases/silex-linux-dandelion-installer.zip  (boot + sqsh images)
#   2. dist/releases/silex-linux-dandelion-factory-reset.zip

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
TWRP_META="$SCRIPT_DIR/twrp/META-INF"
IMG_DIR="${IMG_DIR:-$ROOT_DIR/dist/images}"
OUT_DIR="${OUT_DIR:-$ROOT_DIR/dist/releases}"
FORMAT_SUPER="${FORMAT_SUPER:-0}"
FORMAT_USERDATA="${FORMAT_USERDATA:-0}"

if ! command -v zip >/dev/null 2>&1; then
    echo "ERROR: 'zip' command is required" >&2
    exit 1
fi

mkdir -p "$OUT_DIR"

build_factory_reset_zip() {
    local work out_zip
    work="$(mktemp -d)"
    out_zip="$OUT_DIR/silex-linux-dandelion-factory-reset.zip"
    mkdir -p "$work/META-INF/com/google/android"
    tr -d '\r' < "$TWRP_META/com/google/android/update-binary" > "$work/META-INF/com/google/android/update-binary"
    cp "$TWRP_META/com/google/android/updater-script" "$work/META-INF/com/google/android/updater-script"
    chmod 0755 "$work/META-INF/com/google/android/update-binary"
    touch "$work/silex-factory-reset"
    rm -f "$out_zip"
    (cd "$work" && zip -r9 "$out_zip" . >/dev/null)
    rm -rf "$work"
    echo "Built: $out_zip ($(du -h "$out_zip" | cut -f1))"
}

build_installer_zip() {
    local work out_zip has_payload=0
    work="$(mktemp -d)"
    out_zip="$OUT_DIR/silex-linux-dandelion-installer.zip"
    mkdir -p "$work/META-INF/com/google/android" "$work/images"
    tr -d '\r' < "$TWRP_META/com/google/android/update-binary" > "$work/META-INF/com/google/android/update-binary"
    cp "$TWRP_META/com/google/android/updater-script" "$work/META-INF/com/google/android/updater-script"
    chmod 0755 "$work/META-INF/com/google/android/update-binary"

    for f in boot.img rootfs.sqsh modules.sqsh firmware.sqsh; do
        if [ -f "$IMG_DIR/$f" ]; then
            cp "$IMG_DIR/$f" "$work/images/$f"
            has_payload=1
        fi
    done

    if [ "$has_payload" -eq 0 ]; then
        rm -rf "$work"
        echo "SKIP installer zip: no images found in $IMG_DIR (expected boot.img / *.sqsh)"
        return 0
    fi

    [ "$FORMAT_SUPER" = "1" ] && touch "$work/silex-format-super"
    [ "$FORMAT_USERDATA" = "1" ] && touch "$work/silex-format-userdata"
    touch "$work/silex-init-userdata"

    rm -f "$out_zip"
    # Store already-compressed .sqsh without recompressing (-0) or fast deflate
    (cd "$work" && zip -r0 "$out_zip" . >/dev/null)
    rm -rf "$work"
    echo "Built: $out_zip ($(du -h "$out_zip" | cut -f1))"
}

build_factory_reset_zip
build_installer_zip
