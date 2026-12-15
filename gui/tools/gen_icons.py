#!/usr/bin/env python3
"""Generate 4x supersampled anti-aliased 64x64 SF-Symbols-style vector icon atlas."""
import math

ICON_SZ = 64
COLS = 8
ROWS = 3
ATLAS_W = ICON_SZ * COLS  # 512
ATLAS_H = ICON_SZ * ROWS  # 192

def clamp(x, lo, hi):
    return lo if x < lo else (hi if x > hi else x)

def sd_seg(px, py, ax, ay, bx, by):
    pax, pay = px - ax, py - ay
    bax, bay = bx - ax, by - ay
    h = clamp((pax * bax + pay * bay) / (bax * bax + bay * bay + 1e-9), 0.0, 1.0)
    return math.hypot(pax - bax * h, pay - bay * h)

def sd_box(px, py, cx, cy, hx, hy, r=0.0):
    dx = abs(px - cx) - hx + r
    dy = abs(py - cy) - hy + r
    return math.hypot(max(dx, 0.0), max(dy, 0.0)) + min(max(dx, dy), 0.0) - r

def sd_circle(px, py, cx, cy, r):
    return math.hypot(px - cx, py - cy) - r

def icon_sdf(idx, x, y):
    # Normalized coordinates [-1..1]
    if idx == 0 or idx == 1:  # Wi-Fi (0=on, 1=off)
        d = sd_circle(x, y, 0.0, 0.48, 0.10)
        for rad in (0.38, 0.66, 0.94):
            ang = math.atan2(y - 0.48, x)
            if -2.35 <= ang <= -0.79:
                arc = abs(math.hypot(x, y - 0.48) - rad) - 0.065
                d = min(d, arc)
            else:
                # rounded arc caps
                for cap in (-2.35, -0.79):
                    cx, cy = rad * math.cos(cap), 0.48 + rad * math.sin(cap)
                    d = min(d, sd_circle(x, y, cx, cy, 0.065))
        if idx == 1:
            d = min(d, sd_seg(x, y, -0.68, -0.62, 0.68, 0.62) - 0.065)
        return d

    if idx == 2:  # Sun / Brightness
        d = sd_circle(x, y, 0.0, 0.0, 0.30)
        for k in range(8):
            a = k * math.pi / 4.0
            ca, sa = math.cos(a), math.sin(a)
            d = min(d, sd_seg(x, y, ca * 0.48, sa * 0.48, ca * 0.72, sa * 0.72) - 0.065)
        return d

    if idx == 3:  # Crescent Moon / Sleep
        d1 = sd_circle(x, y, 0.02, 0.02, 0.58)
        d2 = sd_circle(x, y, 0.28, -0.22, 0.48)
        return max(d1, -d2)

    if idx == 4:  # Padlock / Lock
        body = sd_box(x, y, 0.0, 0.24, 0.48, 0.38, 0.14)
        # shackle arch
        sh_top = abs(math.hypot(x, y + 0.24) - 0.28) - 0.075 if y < -0.24 else 10.0
        sh_l = sd_seg(x, y, -0.28, -0.24, -0.28, -0.08) - 0.075
        sh_r = sd_seg(x, y,  0.28, -0.24,  0.28, -0.08) - 0.075
        return min(body, sh_top, sh_l, sh_r)

    if idx == 5:  # Keyboard
        outer = abs(sd_box(x, y, 0.0, 0.0, 0.72, 0.46, 0.14)) - 0.055
        d = outer
        for ry in (-0.18, 0.02):
            for rx in (-0.42, -0.14, 0.14, 0.42):
                d = min(d, sd_box(x, y, rx, ry, 0.07, 0.06, 0.02))
        d = min(d, sd_box(x, y, 0.0, 0.23, 0.34, 0.055, 0.02))
        return d

    if idx == 6:  # Shift Up Arrow
        # Hollow crisp upward arrow
        d = min(
            sd_seg(x, y, 0.0, -0.58, -0.52, 0.02) - 0.065,
            sd_seg(x, y, 0.0, -0.58,  0.52, 0.02) - 0.065,
            sd_seg(x, y, -0.52, 0.02, -0.22, 0.02) - 0.065,
            sd_seg(x, y,  0.52, 0.02,  0.22, 0.02) - 0.065,
            sd_seg(x, y, -0.22, 0.02, -0.22, 0.54) - 0.065,
            sd_seg(x, y,  0.22, 0.02,  0.22, 0.54) - 0.065,
            sd_seg(x, y, -0.22, 0.54,  0.22, 0.54) - 0.065,
        )
        return d

    if idx == 7:  # Backspace
        d = min(
            sd_seg(x, y, -0.64, 0.0, -0.26, -0.42) - 0.06,
            sd_seg(x, y, -0.64, 0.0, -0.26,  0.42) - 0.06,
            sd_seg(x, y, -0.26, -0.42, 0.62, -0.42) - 0.06,
            sd_seg(x, y, -0.26,  0.42, 0.62,  0.42) - 0.06,
            sd_seg(x, y,  0.62, -0.42, 0.62,  0.42) - 0.06,
            sd_seg(x, y, -0.02, -0.18, 0.34,  0.18) - 0.06,
            sd_seg(x, y,  0.34, -0.18,-0.02,  0.18) - 0.06,
        )
        return d

    if idx == 8:  # Enter / Return arrow
        return min(
            sd_seg(x, y,  0.52, -0.40,  0.52, 0.14) - 0.065,
            sd_seg(x, y,  0.52,  0.14, -0.46, 0.14) - 0.065,
            sd_seg(x, y, -0.46,  0.14, -0.14,-0.18) - 0.065,
            sd_seg(x, y, -0.46,  0.14, -0.14, 0.46) - 0.065,
        )

    if idx == 9:  # Arrow Left
        return min(
            sd_seg(x, y,  0.46, 0.0, -0.44, 0.0) - 0.065,
            sd_seg(x, y, -0.44, 0.0, -0.06,-0.38) - 0.065,
            sd_seg(x, y, -0.44, 0.0, -0.06, 0.38) - 0.065,
        )

    if idx == 10:  # Arrow Down
        return min(
            sd_seg(x, y, 0.0, -0.46, 0.0, 0.44) - 0.065,
            sd_seg(x, y, 0.0,  0.44,-0.38, 0.06) - 0.065,
            sd_seg(x, y, 0.0,  0.44, 0.38, 0.06) - 0.065,
        )

    if idx == 11:  # Arrow Up
        return min(
            sd_seg(x, y, 0.0,  0.46, 0.0,-0.44) - 0.065,
            sd_seg(x, y, 0.0, -0.44,-0.38,-0.06) - 0.065,
            sd_seg(x, y, 0.0, -0.44, 0.38,-0.06) - 0.065,
        )

    if idx == 12:  # Arrow Right
        return min(
            sd_seg(x, y, -0.46, 0.0, 0.44, 0.0) - 0.065,
            sd_seg(x, y,  0.44, 0.0, 0.06,-0.38) - 0.065,
            sd_seg(x, y,  0.44, 0.0, 0.06, 0.38) - 0.065,
        )

    if idx == 13:  # Close X
        return min(
            sd_seg(x, y, -0.42, -0.42, 0.42, 0.42) - 0.075,
            sd_seg(x, y,  0.42, -0.42,-0.42, 0.42) - 0.075,
        )

    if idx == 14:  # Terminal >_
        return min(
            sd_seg(x, y, -0.52, -0.34, -0.10, 0.0) - 0.07,
            sd_seg(x, y, -0.52,  0.34, -0.10, 0.0) - 0.07,
            sd_seg(x, y,  0.04,  0.34,  0.54, 0.34) - 0.07,
        )

    if idx == 15:  # App Grid 2x2 rounded squares (M3)
        return min(
            sd_box(x, y, -0.32, -0.32, 0.22, 0.22, 0.10),
            sd_box(x, y,  0.32, -0.32, 0.22, 0.22, 0.10),
            sd_box(x, y, -0.32,  0.32, 0.22, 0.22, 0.10),
            sd_box(x, y,  0.32,  0.32, 0.22, 0.22, 0.10),
        )

    if idx == 16 or idx == 17:  # Speaker Volume (16=on, 17=mute)
        # Rounded speaker body + cone
        body = sd_box(x, y, -0.44, 0.0, 0.16, 0.22, 0.07)
        # Tapered horn polygon approximated via SDF union of segments/half-planes
        horn = max(
            x - 0.04,
            -0.38 - x,
            abs(y) - (0.22 + clamp((x + 0.36) / 0.40, 0.0, 1.0) * 0.32)
        ) - 0.04
        d = min(body, horn)
        if idx == 16:
            # 2 crisp rounded sound wave arcs
            ang = math.atan2(y, x - 0.10)
            for rad in (0.30, 0.56):
                if -0.82 <= ang <= 0.82:
                    d = min(d, abs(math.hypot(x - 0.10, y) - rad) - 0.068)
                else:
                    for cap in (-0.82, 0.82):
                        cx, cy = 0.10 + rad * math.cos(cap), rad * math.sin(cap)
                        d = min(d, sd_circle(x, y, cx, cy, 0.068))
        else:
            d = min(d, sd_seg(x, y, 0.22, -0.26, 0.68, 0.26) - 0.068)
            d = min(d, sd_seg(x, y, 0.68, -0.26, 0.22, 0.26) - 0.068)
        return d

    if idx == 18:  # Bluetooth rune (M3 rounded)
        return min(
            sd_seg(x, y,  0.0, -0.66,  0.0,  0.66) - 0.068,
            sd_seg(x, y,  0.0, -0.66,  0.42, -0.30) - 0.068,
            sd_seg(x, y,  0.42, -0.30, -0.38,  0.32) - 0.068,
            sd_seg(x, y,  0.0,  0.66,  0.42,  0.30) - 0.068,
            sd_seg(x, y,  0.42,  0.30, -0.38, -0.32) - 0.068,
        )

    if idx == 19:  # Flashlight / Torch (M3 rounded)
        head = sd_box(x, y, 0.0, -0.46, 0.34, 0.16, 0.08)
        neck = sd_box(x, y, 0.0, -0.22, 0.22, 0.14, 0.06)
        handle = sd_box(x, y, 0.0, 0.24, 0.17, 0.42, 0.09)
        btn = sd_circle(x, y, 0.0, 0.08, 0.07)
        return max(min(head, neck, handle), -btn)

    if idx == 20:  # Eye Care (rounded eye + pupil)
        # Almond eye shape via intersection of two offset circles
        c1 = sd_circle(x, y, 0.0,  0.52, 0.92)
        c2 = sd_circle(x, y, 0.0, -0.52, 0.92)
        eye = max(c1, c2)
        pupil = sd_circle(x, y, 0.0, 0.0, 0.22)
        return max(eye, -pupil)

    if idx == 21:  # Vibrate (phone + side waves)
        phone = abs(sd_box(x, y, 0.0, 0.0, 0.26, 0.48, 0.10)) - 0.065
        w1 = sd_seg(x, y, -0.50, -0.28, -0.50, 0.28) - 0.062
        w2 = sd_seg(x, y, -0.70, -0.16, -0.70, 0.16) - 0.062
        w3 = sd_seg(x, y,  0.50, -0.28,  0.50, 0.28) - 0.062
        w4 = sd_seg(x, y,  0.70, -0.16,  0.70, 0.16) - 0.062
        return min(phone, w1, w2, w3, w4)

    if idx == 22:  # Power symbol
        ang = math.atan2(y, x)
        if ang < -2.10 or ang > -1.04:
            ring = abs(math.hypot(x, y) - 0.50) - 0.072
        else:
            ring = min(
                sd_circle(x, y, 0.50 * math.cos(-2.10), 0.50 * math.sin(-2.10), 0.072),
                sd_circle(x, y, 0.50 * math.cos(-1.04), 0.50 * math.sin(-1.04), 0.072),
            )
        stem = sd_seg(x, y, 0.0, -0.66, 0.0, -0.10) - 0.072
        return min(ring, stem)

    if idx == 23:  # M3 Theme Palette / Sparkle
        outer = sd_circle(x, y, 0.0, 0.0, 0.62)
        cut = sd_circle(x, y, 0.36, 0.36, 0.30)
        d = max(outer, -cut)
        for dx, dy in ((-0.26, -0.18), (0.04, -0.32), (0.28, -0.12), (-0.22, 0.16)):
            d = max(d, -sd_circle(x, y, dx, dy, 0.10))
        return d

    return 1.0

def main():
    atlas = bytearray(ATLAS_W * ATLAS_H)
    px_scale = 2.0 / ICON_SZ
    for idx in range(COLS * ROWS):
        gx = (idx % COLS) * ICON_SZ
        gy = (idx // COLS) * ICON_SZ
        for py in range(ICON_SZ):
            for px in range(ICON_SZ):
                # 3x3 supersampling for razor-sharp AA
                acc = 0.0
                for sy in (-0.33, 0.0, 0.33):
                    for sx in (-0.33, 0.0, 0.33):
                        nx = ((px + 0.5 + sx) / ICON_SZ) * 2.0 - 1.0
                        ny = ((py + 0.5 + sy) / ICON_SZ) * 2.0 - 1.0
                        d = icon_sdf(idx, nx, ny)
                        cov = clamp(0.5 - d / (px_scale * 1.15), 0.0, 1.0)
                        acc += cov
                atlas[(gy + py) * ATLAS_W + (gx + px)] = int(round((acc / 9.0) * 255.0))

    out = "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-dandelion/gui/clients/icons_ios.h"
    with open(out, "w") as f:
        f.write("#ifndef SILEX_ICONS_IOS_H\n#define SILEX_ICONS_IOS_H\n#include <stdint.h>\n\n")
        f.write(f"#define SILEX_ICON_SZ {ICON_SZ}\n")
        f.write(f"#define SILEX_ICON_COLS {COLS}\n")
        f.write(f"#define SILEX_ICON_ATLAS_W {ATLAS_W}\n")
        f.write(f"#define SILEX_ICON_ATLAS_H {ATLAS_H}\n\n")
        f.write("enum silex_icon_id {\n")
        names = [
            "ICON_WIFI", "ICON_WIFI_OFF", "ICON_SUN", "ICON_MOON",
            "ICON_LOCK", "ICON_KEYBOARD", "ICON_SHIFT", "ICON_BACKSPACE",
            "ICON_ENTER", "ICON_LEFT", "ICON_DOWN", "ICON_UP",
            "ICON_RIGHT", "ICON_CLOSE", "ICON_TERMINAL", "ICON_GRID",
            "ICON_VOLUME", "ICON_VOLUME_MUTE", "ICON_BLUETOOTH", "ICON_TORCH",
            "ICON_EYE_CARE", "ICON_VIBRATE", "ICON_POWER", "ICON_PALETTE",
        ]
        for i, n in enumerate(names):
            f.write(f"   {n} = {i},\n")
        f.write("};\n\n")
        f.write(f"static const uint8_t silex_icon_atlas[{ATLAS_W * ATLAS_H}] = {{\n")
        for i in range(0, len(atlas), 24):
            f.write("   " + ",".join(str(b) for b in atlas[i:i+24]) + ",\n")
        f.write("};\n\n#endif\n")
    print(f"Generated {out}: {ATLAS_W}x{ATLAS_H} ({len(atlas)} bytes)")

if __name__ == "__main__":
    main()
