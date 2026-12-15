#!/usr/bin/env python3
"""Bake anti-aliased 8-bit alpha glyph atlases using host libfreetype.so.6."""
import ctypes
import sys

ft = ctypes.CDLL("libfreetype.so.6")

FT_LOAD_RENDER = 1 << 2
FT_LOAD_TARGET_NORMAL = 0

class FT_Vector(ctypes.Structure):
    _fields_ = [("x", ctypes.c_long), ("y", ctypes.c_long)]

class FT_Glyph_Metrics(ctypes.Structure):
    _fields_ = [
        ("width", ctypes.c_long), ("height", ctypes.c_long),
        ("horiBearingX", ctypes.c_long), ("horiBearingY", ctypes.c_long),
        ("horiAdvance", ctypes.c_long),
        ("vertBearingX", ctypes.c_long), ("vertBearingY", ctypes.c_long),
        ("vertAdvance", ctypes.c_long),
    ]

class FT_Bitmap(ctypes.Structure):
    _fields_ = [
        ("rows", ctypes.c_uint), ("width", ctypes.c_uint), ("pitch", ctypes.c_int),
        ("buffer", ctypes.POINTER(ctypes.c_ubyte)),
        ("num_grays", ctypes.c_ushort), ("pixel_mode", ctypes.c_ubyte),
        ("palette_mode", ctypes.c_ubyte), ("palette", ctypes.c_void_p),
    ]

class FT_GlyphSlotRec(ctypes.Structure):
    _fields_ = [
        ("library", ctypes.c_void_p), ("face", ctypes.c_void_p),
        ("next", ctypes.c_void_p), ("glyph_index", ctypes.c_uint),
        ("generic_data", ctypes.c_void_p), ("generic_finalizer", ctypes.c_void_p),
        ("metrics", FT_Glyph_Metrics),
        ("linearHoriAdvance", ctypes.c_long), ("linearVertAdvance", ctypes.c_long),
        ("advance", FT_Vector),
        ("format", ctypes.c_uint),
        ("bitmap", FT_Bitmap),
        ("bitmap_left", ctypes.c_int), ("bitmap_top", ctypes.c_int),
    ]

class FT_FaceRec(ctypes.Structure):
    _fields_ = [
        ("num_faces", ctypes.c_long), ("face_index", ctypes.c_long),
        ("face_flags", ctypes.c_long), ("style_flags", ctypes.c_long),
        ("num_glyphs", ctypes.c_long),
        ("family_name", ctypes.c_char_p), ("style_name", ctypes.c_char_p),
        ("num_fixed_sizes", ctypes.c_int), ("available_sizes", ctypes.c_void_p),
        ("num_charmaps", ctypes.c_int), ("charmaps", ctypes.c_void_p),
        ("generic_data", ctypes.c_void_p), ("generic_finalizer", ctypes.c_void_p),
        ("bbox_xMin", ctypes.c_long), ("bbox_yMin", ctypes.c_long),
        ("bbox_xMax", ctypes.c_long), ("bbox_yMax", ctypes.c_long),
        ("units_per_EM", ctypes.c_ushort),
        ("ascender", ctypes.c_short), ("descender", ctypes.c_short),
        ("height", ctypes.c_short),
        ("max_advance_width", ctypes.c_short), ("max_advance_height", ctypes.c_short),
        ("underline_position", ctypes.c_short), ("underline_thickness", ctypes.c_short),
        ("glyph", ctypes.POINTER(FT_GlyphSlotRec)),
    ]

def bake_font(ttf_path, px_size, out_h, prefix, atlas_w, atlas_h, weight=None):
    lib = ctypes.c_void_p()
    assert ft.FT_Init_FreeType(ctypes.byref(lib)) == 0
    face = ctypes.POINTER(FT_FaceRec)()
    assert ft.FT_New_Face(lib, ttf_path.encode(), 0, ctypes.byref(face)) == 0

    if weight is not None:
        # Inter-Variable: axis 0 is 'wght' in 16.16 fixed point
        coords = (ctypes.c_long * 1)(weight << 16)
        ft.FT_Set_Var_Design_Coordinates(face, 1, coords)

    assert ft.FT_Set_Pixel_Sizes(face, 0, px_size) == 0

    atlas = bytearray(atlas_w * atlas_h)
    glyphs = []
    pen_x, pen_y, row_h = 2, 2, 0
    ascender = int(round(px_size * 0.80))

    for code in range(32, 127):
        idx = ft.FT_Get_Char_Index(face, code)
        assert ft.FT_Load_Glyph(face, idx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        bw, bh = int(bm.width), int(bm.rows)
        if pen_x + bw + 2 >= atlas_w:
            pen_x = 2
            pen_y += row_h + 2
            row_h = 0
        assert pen_y + bh + 2 < atlas_h, f"Atlas overflow at char {code} ({chr(code)})"

        for r in range(bh):
            for c in range(bw):
                val = bm.buffer[r * abs(bm.pitch) + c]
                atlas[(pen_y + r) * atlas_w + (pen_x + c)] = val

        adv = slot.advance.x / 64.0
        glyphs.append((pen_x, pen_y, bw, bh, slot.bitmap_left, ascender - slot.bitmap_top, adv))
        pen_x += bw + 2
        if bh > row_h:
            row_h = bh

    ft.FT_Done_Face(face)
    ft.FT_Done_FreeType(lib)

    with open(out_h, "w") as f:
        f.write(f"#ifndef {prefix.upper()}_H\n#define {prefix.upper()}_H\n#include <stdint.h>\n\n")
        f.write(f"#define {prefix.upper()}_ATLAS_W {atlas_w}\n")
        f.write(f"#define {prefix.upper()}_ATLAS_H {atlas_h}\n")
        f.write(f"#define {prefix.upper()}_PX_SIZE {px_size}\n\n")
        f.write(f"struct {prefix}_glyph {{\n")
        f.write("   uint16_t x, y, w, h;\n")
        f.write("   int16_t xoff, yoff;\n")
        f.write("   float adv;\n")
        f.write("};\n\n")
        f.write(f"static const struct {prefix}_glyph {prefix}_glyphs[95] = {{\n")
        for g in glyphs:
            f.write(f"   {{ {g[0]}, {g[1]}, {g[2]}, {g[3]}, {g[4]}, {g[5]}, {g[6]:.2f}f }},\n")
        f.write("};\n\n")
        f.write(f"static const uint8_t {prefix}_atlas[{atlas_w * atlas_h}] = {{\n")
        for i in range(0, len(atlas), 24):
            chunk = ",".join(str(b) for b in atlas[i:i+24])
            f.write(f"   {chunk},\n")
        f.write("};\n\n#endif\n")
    print(f"Generated {out_h}: {atlas_w}x{atlas_h}, used_y={pen_y + row_h}")

def bake_clock_font(ttf_path, px_size, out_h, prefix, atlas_w, atlas_h, weight=600):
    lib = ctypes.c_void_p()
    assert ft.FT_Init_FreeType(ctypes.byref(lib)) == 0
    face = ctypes.POINTER(FT_FaceRec)()
    assert ft.FT_New_Face(lib, ttf_path.encode(), 0, ctypes.byref(face)) == 0
    if weight is not None:
        coords = (ctypes.c_long * 1)(weight << 16)
        ft.FT_Set_Var_Design_Coordinates(face, 1, coords)
    assert ft.FT_Set_Pixel_Sizes(face, 0, px_size) == 0

    atlas = bytearray(atlas_w * atlas_h)
    glyphs = []
    pen_x, pen_y, row_h = 2, 2, 0
    ascender = int(round(px_size * 0.78))

    for code in range(ord('0'), ord(':') + 1):  # '0'..'9', ':' (11 glyphs)
        idx = ft.FT_Get_Char_Index(face, code)
        assert ft.FT_Load_Glyph(face, idx, FT_LOAD_RENDER | FT_LOAD_TARGET_NORMAL) == 0
        slot = face.contents.glyph.contents
        bm = slot.bitmap
        bw, bh = int(bm.width), int(bm.rows)
        if pen_x + bw + 2 >= atlas_w:
            pen_x = 2
            pen_y += row_h + 2
            row_h = 0
        assert pen_y + bh + 2 < atlas_h, f"Clock atlas overflow at {chr(code)}"
        for r in range(bh):
            for c in range(bw):
                atlas[(pen_y + r) * atlas_w + (pen_x + c)] = bm.buffer[r * abs(bm.pitch) + c]
        adv = slot.advance.x / 64.0
        glyphs.append((pen_x, pen_y, bw, bh, slot.bitmap_left, ascender - slot.bitmap_top, adv))
        pen_x += bw + 2
        if bh > row_h:
            row_h = bh

    ft.FT_Done_Face(face)
    ft.FT_Done_FreeType(lib)

    with open(out_h, "w") as f:
        f.write(f"#ifndef {prefix.upper()}_H\n#define {prefix.upper()}_H\n#include <stdint.h>\n\n")
        f.write(f"#define {prefix.upper()}_ATLAS_W {atlas_w}\n")
        f.write(f"#define {prefix.upper()}_ATLAS_H {atlas_h}\n")
        f.write(f"#define {prefix.upper()}_PX_SIZE {px_size}\n\n")
        f.write(f"struct {prefix}_glyph {{\n")
        f.write("   uint16_t x, y, w, h;\n")
        f.write("   int16_t xoff, yoff;\n")
        f.write("   float adv;\n")
        f.write("};\n\n")
        f.write(f"static const struct {prefix}_glyph {prefix}_glyphs[11] = {{\n")
        for g in glyphs:
            f.write(f"   {{ {g[0]}, {g[1]}, {g[2]}, {g[3]}, {g[4]}, {g[5]}, {g[6]:.2f}f }},\n")
        f.write("};\n\n")
        f.write(f"static const uint8_t {prefix}_atlas[{atlas_w * atlas_h}] = {{\n")
        for i in range(0, len(atlas), 24):
            chunk = ",".join(str(b) for b in atlas[i:i+24])
            f.write(f"   {chunk},\n")
        f.write("};\n\n#endif\n")
    print(f"Generated {out_h}: {atlas_w}x{atlas_h}, used_y={pen_y + row_h}")

if __name__ == "__main__":
    bake_font(
        "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-recovery/assets/fonts/Inter-Variable.ttf",
        42,
        "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-dandelion/gui/clients/font_ios_ui.h",
        "silex_ui_font",
        512, 384,
        weight=500,
    )
    bake_clock_font(
        "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-recovery/assets/fonts/Inter-Variable.ttf",
        136,
        "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-dandelion/gui/clients/font_clock_hd.h",
        "silex_clock_font",
        512, 256,
        weight=600,
    )
    bake_font(
        "/usr/share/fonts/truetype/noto/NotoSansMono-Regular.ttf",
        30,
        "/mnt/c/Users/31806/Documents/AI_Project/Redmi_9A/silex-linux-dandelion/gui/clients/font_term_mono.h",
        "silex_term_font",
        512, 256,
        weight=None,
    )
