#!/bin/sh
# Silex Mobile GUI launcher for Redmi 9A (dandelion, PowerVR GE8320 native GLES 3.0)
set -e

SILEX_DIR="${SILEX_DIR:-/opt/silex-gui}"
PVR_DIR="${PVR_DIR:-/opt/silex-gpu/pvr-gles2}"

export XDG_RUNTIME_DIR="${XDG_RUNTIME_DIR:-/tmp/silex-runtime}"
mkdir -p "$XDG_RUNTIME_DIR"
chmod 755 "$XDG_RUNTIME_DIR"

export LD_LIBRARY_PATH="$PVR_DIR:${LD_LIBRARY_PATH:-}"
export LIBGL_DRIVERS_PATH="$PVR_DIR"
export GBM_BACKENDS_PATH="$PVR_DIR/gbm"
export LIBGBM_DRIVERS_PATH="$PVR_DIR/gbm"
export __EGL_VENDOR_LIBRARY_FILENAMES="$PVR_DIR/50_mesa.json"
export HOME="${HOME:-/home/dandelion}"
unset EGL_PLATFORM

# Stop conflicting display managers if running
systemctl stop greetd phosh gdm3 lightdm 2>/dev/null || true

# Launch compositor (GBM/DRM) with L0 terminal + L2 virtual keyboard (Wayland)
exec "$SILEX_DIR/silex-comp" -e "
  export EGL_PLATFORM=wayland
  $SILEX_DIR/silex-term &
  TERM_PID=\$!
  sleep 0.25
  $SILEX_DIR/silex-kbd &
  KBD_PID=\$!
  trap 'kill \$TERM_PID \$KBD_PID 2>/dev/null || true' EXIT INT TERM
  wait \$TERM_PID
"
