# Phase 0 Contract — Silex Mobile GUI (`silex-comp`)

> Frozen baseline for Redmi 9A (`dandelion`, MT6762G + PowerVR GE8320 BVNC `22.87.104.18` + `mediatek-drm`).
> Aligns strictly with `手机端自研 Linux GUI 工业级研发流程规范 (SOP)`.

## 1. Display & Coordinate System
- **Physical Panel**: `720 × 1600` @ `59.972 Hz` (`DSI-1` on `/dev/dri/card1`), physical size `68 × 151 mm` (~269 DPI).
- **Logical Scale**: `scale = 2` (`360 × 800 dp` logical portrait space; `1 dp = 2 px`).
- **Unified Transform**: Single `struct silex_transform` (`width`, `height`, `scale`, `rotation` ∈ `{0, 90, 180, 270}`) shared identically by GLES rendering NDC projection and `libinput` touch-to-logical inverse mapping.
- **Origin**: Top-left `(0, 0)`, +X right, +Y down in logical/pixel space.

## 2. Six-Layer Z-Order (`enum silex_layer`, bottom to top)
| Level | Enum | Name | Layout & Rules |
|---|---|---|---|
| 0 | `SILEX_LAYER_L0_TERMINAL` | Terminal Base | Replaces desktop; top tab bar (`34 dp`); default focus on unlock |
| 1 | `SILEX_LAYER_L1_APP` | Graphic App | Fullscreen single-task MRU card stack; below L2 |
| 2 | `SILEX_LAYER_L2_KEYBOARD` | Virtual Keyboard | `232 dp` portrait height; squeezes L0/L1 viewport via `xdg_toplevel.configure` |
| 3 | `SILEX_LAYER_L3_OVERLAY` | System Overlays | Notifications / Control Center / Dock (mutually exclusive); stops above L4; 65% dark solid scrim (no real-time blur) |
| 4 | `SILEX_LAYER_L4_NAVBAR` | 3-Key Bottom Nav | `40 dp` exclusive bottom zone; always reachable when unlocked |
| 5 | `SILEX_LAYER_L5_LOCK` | Lock Screen | Absolute top; intercepts all input except Power/Vol; compositor `is_locked` black-screen failsafe |

## 3. Safe Area (Exclusive Zones)
- **Top Global Status Bar**: `26 dp` (`52 px`) — display + dual pull-down hotzone (left 40% Notifications, right 60% Control Center). Zero clickable buttons.
- **Bottom L4 Nav Bar**: `40 dp` (`80 px`) — 3 equal-width keys (`[Overview]` `[Home]` `[Dock]`).
- **Dynamic Keyboard Deduction**: When L2 visible, bottom deduction becomes `L4 (40 dp) + L2 (232 dp) = 272 dp` (`544 px`), leaving `502 dp` (`1004 px`, ~63%) visible for L0/L1.

## 4. Wayland Protocol Set (Phased)
- **Phase 1 (M1 — Graphics Bring-up)**:
  - `wl_compositor` v5, `wl_subcompositor` v1, `wl_shm` v1, `wl_output` v4, `wl_seat` v7
  - `zwp_linux_dmabuf_v1` v4 (with feedback advertising `/dev/dri/renderD129` + `DRM_FORMAT_MOD_LINEAR` for `XRGB8888`, `ARGB8888`, `XBGR8888`, `ABGR8888`)
  - `xdg_wm_base` v5 (`xdg-shell`)
- **Phase 2–3 (M2 — Input + L0/L4/L2)**:
  - `zwlr_layer_shell_v1` v4
  - `zwp_text_input_manager_v3` v1, `zwp_input_method_manager_v2` v1, `zwp_virtual_keyboard_manager_v1` v1
- **Phase 4 (M3 — L1 + Clipboard)**:
  - `wl_data_device_manager` v3
- **Phase 6 (M4 — L5 Lock)**:
  - `ext_session_lock_manager_v1` v1

## 5. Graphics & Sync Contract (Redmi 9A)
- **DRM/KMS**: `/dev/dri/card1` (`mediatek-drm`), Atomic KMS (`DRM_CLIENT_CAP_ATOMIC`), PageFlip event-driven loop, `ACTIVE=0`/`1` true sleep/wake.
- **GPU Render Node**: `/dev/dri/renderD129` (PowerVR GE8320 via `/opt/silex-gpu/pvr-gles2` Mesa 27.0 native `pvr` driver).
- **Direct Scanout**: When a single opaque fullscreen DMA-BUF surface (`720 × 1600`, `DRM_FORMAT_MOD_LINEAR`, `XRGB8888`/`ARGB8888`) covers the screen with no L2–L5 overlays, attach its DRM FB directly to the primary plane, bypassing GLES composition.
- **Damage Tracking**: Compositor tracks `output_dirty`; when `false`, zero Atomic Commits and zero GPU kicks are issued.
