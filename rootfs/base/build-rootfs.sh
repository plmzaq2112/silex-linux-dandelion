#!/usr/bin/env bash
set -euo pipefail

# Build minimal Ubuntu 24.04 (noble) ARM64 rootfs.sqsh for Redmi 9A (dandelion)
# Enforces:
#   - no snapd
#   - non-root user (dandelion) with hardware group permissions
#   - isolated /opt/silex-gpu Mesa PVR + Zink runtime
#   - zram (2 GiB) + swapfile (/mnt/super/swapfile) systemd units
#   - SquashFS <= 2.5 GiB size limit

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT_DIR="$(cd "$SCRIPT_DIR/../.." && pwd)"

DISTRO="${DISTRO:-noble}"
MIRROR="${MIRROR:-http://ports.ubuntu.com/ubuntu-ports}"
OUT_SQSH="${OUT_SQSH:-$ROOT_DIR/dist/images/rootfs.sqsh}"
GPU_OVERLAY_TAR="${GPU_OVERLAY_TAR:-}"
DEFAULT_USER="${DEFAULT_USER:-dandelion}"
DEFAULT_PASS="${DEFAULT_PASS:-dandelion}"
MAX_SQSH_BYTES=$((2560 * 1024 * 1024)) # 2.5 GiB hard cap

for cmd in mmdebstrap mksquashfs chroot; do
    if ! command -v "$cmd" >/dev/null 2>&1; then
        echo "ERROR: missing required host tool '$cmd' (install mmdebstrap qemu-user-binfmt squashfs-tools)" >&2
        exit 1
    fi
done
if ! command -v qemu-aarch64-static >/dev/null 2>&1 && ! command -v qemu-aarch64 >/dev/null 2>&1; then
    echo "ERROR: missing qemu-aarch64 / qemu-aarch64-static (install qemu-user-binfmt or qemu-user-static)" >&2
    exit 1
fi

if [ "$(id -u)" -ne 0 ]; then
    echo "ERROR: build-rootfs.sh must run as root (or under fakeroot/unshare)" >&2
    exit 1
fi

mapfile -t PKGS < <(grep -vE '^\s*(#|$)' "$SCRIPT_DIR/packages.list")
if [ "${#PKGS[@]}" -eq 0 ]; then
    echo "ERROR: packages.list is empty" >&2
    exit 1
fi

WORK_DIR="$(mktemp -d /var/tmp/silex-rootfs.XXXXXX)"
cleanup() {
    umount -lf "$WORK_DIR/dev/pts" "$WORK_DIR/dev" "$WORK_DIR/proc" "$WORK_DIR/sys" 2>/dev/null || true
    rm -rf "$WORK_DIR"
}
trap cleanup EXIT

echo "[1/5] Bootstrapping Ubuntu $DISTRO (arm64) via mmdebstrap..."
mmdebstrap \
    --arch=arm64 \
    --variant=minbase \
    --components="main,universe" \
    --aptopt='APT::Install-Recommends "false"' \
    --aptopt='APT::Install-Suggests "false"' \
    --include="$(IFS=,; echo "${PKGS[*]}")" \
    "$DISTRO" "$WORK_DIR" "$MIRROR"

echo "[2/5] Applying Silex overlay configs..."
cp -a "$SCRIPT_DIR/overlay/." "$WORK_DIR/"
chmod 0644 \
    "$WORK_DIR/etc/systemd/system/silex-zram.service" \
    "$WORK_DIR/etc/systemd/system/silex-swapfile.service" \
    "$WORK_DIR/etc/greetd/config.toml" \
    "$WORK_DIR/etc/udev/rules.d/99-silex-dandelion.rules" \
    "$WORK_DIR/etc/apt/preferences.d/nosnap.pref" \
    "$WORK_DIR/etc/ld.so.conf.d/00-silex-mesa-pvr.conf" \
    "$WORK_DIR/etc/environment.d/50-silex-gpu.conf" 2>/dev/null || true
chmod 0755 "$WORK_DIR/usr/local/bin/start-plasma-mobile" 2>/dev/null || true

# Remove snapd if pulled indirectly and ensure apt pin blocks it
chroot "$WORK_DIR" apt-get purge -y snapd 2>/dev/null || true

# Isolated GPU driver slot (/opt/silex-gpu)
mkdir -p "$WORK_DIR/opt/silex-gpu/usr/lib/aarch64-linux-gnu" \
         "$WORK_DIR/opt/silex-gpu/usr/share/vulkan/icd.d" \
         "$WORK_DIR/opt/silex-gpu/usr/share/glvnd/egl_vendor.d" \
         "$WORK_DIR/mnt/super" "$WORK_DIR/mnt/userdata" "$WORK_DIR/mnt/ro"

if [ -n "$GPU_OVERLAY_TAR" ] && [ -f "$GPU_OVERLAY_TAR" ]; then
    echo "    Unpacking isolated GPU runtime from $GPU_OVERLAY_TAR..."
    tar -xf "$GPU_OVERLAY_TAR" -C "$WORK_DIR/opt/silex-gpu"
fi

cat > "$WORK_DIR/opt/silex-gpu/usr/share/vulkan/icd.d/powervr_icd.aarch64.json" <<'EOF'
{
  "file_format_version": "1.0.0",
  "ICD": {
    "library_path": "/opt/silex-gpu/usr/lib/aarch64-linux-gnu/libvulkan_powervr_mesa.so",
    "api_version": "1.2.368"
  }
}
EOF

echo "[3/5] Configuring users, permissions, and systemd services..."
chroot "$WORK_DIR" /bin/bash -e <<EOF
echo "silex-dandelion" > /etc/hostname
groupadd -f i2c
groupadd -f render
groupadd -f input
if ! id -u "$DEFAULT_USER" >/dev/null 2>&1; then
    useradd -m -s /bin/bash -G sudo,audio,video,plugdev,input,render,i2c "$DEFAULT_USER"
fi
echo "$DEFAULT_USER:$DEFAULT_PASS" | chpasswd
ldconfig
systemctl enable NetworkManager ssh seatd greetd silex-zram.service silex-swapfile.service || true
EOF

echo "[4/5] Trimming docs, caches, and temp files..."
rm -rf \
    "$WORK_DIR"/var/cache/apt/archives/*.deb \
    "$WORK_DIR"/var/lib/apt/lists/* \
    "$WORK_DIR"/usr/share/doc/* \
    "$WORK_DIR"/usr/share/man/* \
    "$WORK_DIR"/usr/share/info/* \
    "$WORK_DIR"/tmp/* \
    "$WORK_DIR"/var/tmp/*

echo "[5/5] Packing SquashFS image -> $OUT_SQSH..."
mkdir -p "$(dirname "$OUT_SQSH")"
mksquashfs "$WORK_DIR" "$OUT_SQSH" \
    -comp zstd -Xcompression-level 15 -b 262144 \
    -noappend -no-progress

SQSH_BYTES=$(stat -c %s "$OUT_SQSH")
SQSH_HUMAN=$(du -h "$OUT_SQSH" | cut -f1)
echo "Built $OUT_SQSH ($SQSH_HUMAN / $SQSH_BYTES bytes)"

if [ "$SQSH_BYTES" -gt "$MAX_SQSH_BYTES" ]; then
    echo "ERROR: rootfs.sqsh ($SQSH_BYTES bytes) exceeds 2.5 GiB limit ($MAX_SQSH_BYTES bytes)" >&2
    exit 1
fi
