# Redmi 9A (`dandelion`) Built-in Wi-Fi (MT6765 CONNAC1) on Mainline Linux 7.1

This directory contains the Linux userspace WMT launcher and systemd integration for the MediaTek MT6762G/MT6765 CONNAC1 built-in Wi-Fi stack (`btif_drv`, `connadp`, `wmt_drv`, `wmt_chrdev_wifi`, `wlan_drv_gen4m`) ported to Mainline Linux `7.1.0-mt6765`.

## Build `silex-wmt-init`

```bash
aarch64-linux-gnu-gcc -O2 -Wall -pthread silex_wmt_init.c -o silex-wmt-init
```

## Required SOC1 Firmware (extracted from stock Redmi 9A `vendor` image)

Place under `/opt/silex-wifi/firmware/` (or bake into `/lib/firmware/`):
- `WIFI_RAM_CODE_soc1_0_1_1.bin`
- `WMT_SOC.cfg`
- `soc1_0_patch_mcu_1_1_hdr.bin` (PDA load address `0x0001c000`)
- `soc1_0_ram_mcu_1_1_hdr.bin` (EMI offset `0x000000`)
- `soc1_0_ram_bt_1_1_hdr.bin` (EMI offset `0x080000`)
- `soc1_0_ram_wifi_1_1_hdr.bin` (EMI offset `0x140000`)

## Boot Sequence (`start-wifi.sh`)

1. Point `/sys/module/firmware_class/parameters/path` to `/opt/silex-wifi/firmware`.
2. Load `btif_drv.ko`, `connadp.ko`, `wmt_drv.ko`, `wmt_chrdev_wifi.ko`.
3. Run `silex-wmt-init --detect-only` (`DO_MODULE_INIT` initializes CONNSYS EMI & `mtk_wmt`).
4. Load `wlan_drv_gen4m.ko` (`mtk_axi_probe` registers `mtk_wcn_wmt_wlan_reg`).
5. Run `silex-wmt-init --wifi-on` (sets STP BTIF full mode `0x23`, ROM/PDA patches, powers on `/dev/wmtWifi`, brings up `phy0` + `wlan0`).
