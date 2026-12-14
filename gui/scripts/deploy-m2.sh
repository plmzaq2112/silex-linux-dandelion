#!/bin/sh
# Deploy Silex GUI M2 binaries & launcher to Redmi 9A (dandelion)
set -e

HOST="${1:-dandelion@169.254.12.1}"
PASS="${SILEX_SSH_PASS:-dandelion}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
GUI_DIR="$(cd "$SCRIPT_DIR/.." && pwd)"

SSH_OPTS="-o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o ConnectTimeout=5"

echo "[deploy] Deploying M2 binaries to $HOST:/opt/silex-gui ..."
sshpass -p "$PASS" ssh $SSH_OPTS "$HOST" "echo $PASS | sudo -S mkdir -p /opt/silex-gui && echo $PASS | sudo -S chown dandelion:dandelion /opt/silex-gui"
sshpass -p "$PASS" scp $SSH_OPTS \
   "$GUI_DIR/build/silex-comp" \
   "$GUI_DIR/build/silex-term" \
   "$GUI_DIR/build/silex-kbd" \
   "$GUI_DIR/build/gles3-client" \
   "$GUI_DIR/scripts/start-silex.sh" \
   "$HOST:/opt/silex-gui/"

sshpass -p "$PASS" ssh $SSH_OPTS "$HOST" "
  sed -i 's/\r\$//' /opt/silex-gui/start-silex.sh
  chmod +x /opt/silex-gui/silex-comp /opt/silex-gui/silex-term /opt/silex-gui/silex-kbd /opt/silex-gui/gles3-client /opt/silex-gui/start-silex.sh
  ls -lh /opt/silex-gui/
"
echo "[deploy] Done! Run on device: sudo /opt/silex-gui/start-silex.sh"
