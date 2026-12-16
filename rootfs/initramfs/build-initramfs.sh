#!/usr/bin/env bash
set -euo pipefail

# Build cpio.gz initramfs for Redmi 9A (dandelion) using static ARM64 busybox
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"
OUT_IMAGE="${1:-$ROOT_DIR/dist/images/initramfs-silex.cpio.gz}"
if [ -n "${BUSYBOX_BIN:-}" ]; then
    :
elif [ -f "$SCRIPT_DIR/bin/busybox" ]; then
    BUSYBOX_BIN="$SCRIPT_DIR/bin/busybox"
else
    BUSYBOX_BIN="$ROOT_DIR/archive/wsl-archive/initramfs/initramfs-busybox/bin/busybox"
fi

if [ ! -f "$BUSYBOX_BIN" ]; then
    echo "ERROR: busybox binary not found at $BUSYBOX_BIN" >&2
    exit 1
fi

WORK_DIR="$(mktemp -d)"
trap 'rm -rf "$WORK_DIR"' EXIT

mkdir -p "$WORK_DIR"/{bin,sbin,etc,proc,sys,dev,tmp,mnt/super,mnt/userdata,mnt/ro,newroot}
cp "$BUSYBOX_BIN" "$WORK_DIR/bin/busybox"
chmod 0755 "$WORK_DIR/bin/busybox"
ln -sf busybox "$WORK_DIR/bin/sh"

tr -d '\r' < "$SCRIPT_DIR/init" > "$WORK_DIR/init"
chmod 0755 "$WORK_DIR/init"

mkdir -p "$(dirname "$OUT_IMAGE")"
(
    cd "$WORK_DIR"
    find . -print0 | cpio --null -ov --format=newc 2>/dev/null | gzip -9 > "$OUT_IMAGE"
)

echo "Built initramfs: $OUT_IMAGE ($(du -h "$OUT_IMAGE" | cut -f1))"
