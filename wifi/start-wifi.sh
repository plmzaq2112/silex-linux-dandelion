#!/bin/bash
set -e
echo -n /opt/silex-wifi/firmware > /sys/module/firmware_class/parameters/path
for m in btif_drv connadp wmt_drv wmt_chrdev_wifi; do
  lsmod | grep -qw "$m" || insmod /opt/silex-wifi/$m.ko
done
/opt/silex-wifi/silex-wmt-init --detect-only
sleep 1
lsmod | grep -qw wlan_drv_gen4m || insmod /opt/silex-wifi/wlan_drv_gen4m.ko
sleep 1
for attempt in 1 2 3; do
  if /opt/silex-wifi/silex-wmt-init --wifi-on; then
    break
  fi
  echo "[start-wifi] attempt $attempt failed, retrying in 2s..."
  sleep 2
done
lsmod | grep -qw bt_mtk_stp || insmod /opt/silex-wifi/bt_mtk_stp.ko
lsmod | grep -qw gps_mtk_stp || insmod /opt/silex-wifi/gps_mtk_stp.ko
