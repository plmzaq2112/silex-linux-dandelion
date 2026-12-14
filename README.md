# Silex Linux — Redmi 9A (`dandelion`) Mainline Linux 7.1

Redmi 9A（`dandelion` / MediaTek MT6762G / PowerVR GE8320）的主线 Linux 7.1 移植与发行工程工作区，包含内核配置与补丁、Ubuntu 24.04 ARM64 根文件系统（Phosh 日常基线 / Plasma Mobile 与 GNOME Mobile 构建配置）、Mesa PowerVR Vulkan / 自研 Wayland 合成器及 TWRP 刷机包构建脚本。

> 文档总导航见 **[`docs/README.md`](docs/README.md)**；硬件状态事实基线见 **[`docs/STATUS.md`](docs/STATUS.md)**；刷写与救援见 **[`docs/FLASHING.md`](docs/FLASHING.md)**。

## 目录结构

| 目录 | 内容 |
|---|---|
| `kernel/` | `configs/` 内核配置（`dandelion-7.1.config`）、`dts/` 设备树、`patches/` 补丁快照、`modules/` 树外模块、`linux/` 子模块/源码入口 |
| `kernel_7.1_mainline/` | 本地主线 7.1 内核源码树（WSL 对应 `~/AI_Project/Redmi_9A/kernel_7.1_mainline`） |
| `boot/` | `bootimg/`（`cmdline.txt` / AVB 参数）、`initramfs/`、`rescue/` 救援引导 |
| `rootfs/` | `base/`（`build-rootfs.sh`、包清单、`overlay/`）、`initramfs/`（SquashFS + OverlayFS 启动 `init`）、`audio/`、`systemd/`、`ubuntu/` |
| `graphics/` | 图形栈与自研源码：`compositor/`（`vk_wl`/`vk_comp`/`vk_kms2`）、`mesa/`、`pvr64/` |
| `gui/` | **Silex Mobile GUI v0.2.0**：纯 C 原生 Wayland Material You 合成器（`silex-comp`）、Ubuntu 风格终端（`silex-term`）、Gboard 风格虚拟键盘（`silex-kbd`）及动态色彩系统（`common/m3_theme.h`） |
| `firmware/` | 固件提取脚本（`extract.sh`）与校验清单（`manifest.sha256`） |
| `installer/` | `linux/build-twrp-zips.sh` 与 `linux/twrp/`（TWRP 安装包与恢复出厂包） |
| `tools/` | `build/`（bootimg 与各类构建/诊断脚本）、`flash/`（Windows 串口/刷机脚本）、`tests/`（设备端 smoke/Wayland/GPU 回归）、`windows/`（常用 PowerShell 工具） |
| `docs/` | 项目文档总览、`STATUS.md`、`FLASHING.md`、`porting/` 移植档案、`pvr-reverse/` GPU 逆向记录、`audits/` 可行性审计 |
| `releases/` | 版本清单、校验和与变更日志（骨架） |
| `data/` | 静态数据与本地资产（私钥不入库，gitignored） |
| `dist/` | 构建产物：镜像、rootfs.sqsh、TWRP zip（gitignored） |
| `logs/` | 真机运行与诊断日志（gitignored） |
| `archive/` | 历史归档与旧路径映射（如 `REORG-20261123.tsv`） |
| `ubuntu/` | 历史 Ubuntu 资料迁移后的遗留目录（逐步收敛至 `rootfs/`） |

## 常用命令

```bash
make help                                   # 查看可用命令
make check                                  # bash -n 检查脚本语法
sudo bash rootfs/base/build-rootfs.sh       # 构建 Ubuntu 24.04 ARM64 rootfs.sqsh（含 /opt/silex-gpu 隔离槽）
bash installer/linux/build-twrp-zips.sh     # 打包 TWRP 安装包与 factory-reset 包到 dist/releases/
```

## 当前状态（v0.2.0，2026-12-14）

> 详细状态见 **[`docs/STATUS.md`](docs/STATUS.md)**；发行说明见 **[`releases/v0.2.0.md`](releases/v0.2.0.md)**；全项目技术存档见 **[`docs/porting/PROJECT-ARCHIVE.md`](docs/porting/PROJECT-ARCHIVE.md)**。

- 设备：Redmi 9A `dandelion` / MT6762G / PowerVR GE8320（BVNC `22.87.104.18`）
- 内核：主线 7.1，配置 `kernel/configs/dandelion-7.1.config`，Atomic KMS `720×1600@60Hz`
- 显示/触摸/音频/背光/音量键/电源键/双击唤醒（DT2W）/充电基础：已工作
- GPU：开源自研硬化 Mesa Gallium PowerVR 原生 OpenGL ES 3.0 驱动（`/opt/silex-gpu/pvr-gles2`，零闭源用户态 blob）
- 移动桌面（**Silex Mobile GUI v0.2.0**）：纯 C 原生 Wayland Material You (M3) 合成器 `silex-comp` + Ubuntu 风格多标签终端 `silex-term` + Gboard 风格 M3 虚拟键盘 `silex-kbd`，开机通过 `silex-gui.service` 直接拉起
  - 支持 4 套 M3 动态配色（Pixel Blue / Sage Green / Terracotta / Lavender）控制中心一键热切换
  - 支持 `360dp` 逻辑缩放适配 Ubuntu GTK4/Qt/Wayland 应用、预测性返回边缘指示器、锁屏非对称便当盒 CPU/GPU/RAM 硬件监控与 PIN 形变动画、息屏前强制锁屏安全机制

## 下一步建议

1. 固化单一稳定基线的 release manifest，补齐真机自动化 smoke test（v0.1 Developer Phone 门槛）。
2. 用真实 Wayland 客户端（foot/GTK 等）验证 `vk_wl` 键盘、dma-buf 与 damage 行为；按需补 `wl_data_device`/popup。
3. 继续排查 Mesa 3.05 ms vs 厂商 1.96 ms 的剩余性能差距与 `RGXAlignmentCheck` 告警。
4. 系统侧收尾：补 `bq256xx` OTG regulator 打通 USB Host VBUS、加 MT6765 thermal zone、做 suspend/resume PM 审计、音频收敛到 UCM2 并验证麦克风。

## 归档与索引

- `docs/README.md`：全仓库文档总导航
- `docs/项目总览.txt`：项目定位、v0.1 验收标准与发布纪律
- `docs/porting/PROJECT-ARCHIVE.md`：全项目技术存档（权威）
- `docs/porting/COMPOSITOR-PORT.md`：合成器/Wayland 细节与验证记录
- `kernel/patches/`：内核与驱动补丁快照
- `archive/REORG-20261123.tsv`：旧→新路径映射记录
