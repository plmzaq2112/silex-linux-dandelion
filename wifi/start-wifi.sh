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
/opt/silex-wifi/silex-wmt-init --wifi-on
