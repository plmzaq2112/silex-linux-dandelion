#ifndef SILEX_M3_THEME_H
#define SILEX_M3_THEME_H

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

/* =========================================================================
 * Material You (Material Design 3) Dark Tonal Color System
 * Zero-cost static HCT tonal palettes + live file sync across L0-L5.
 * ========================================================================= */

struct m3_rgb {
   float r, g, b;
};

struct m3_palette {
   const char *name;

   /* Tonal Surface Elevation Hierarchy (replaces expensive Gaussian blur) */
   struct m3_rgb surface;                   /* Tone 6  */
   struct m3_rgb surface_container_low;     /* Tone 10 */
   struct m3_rgb surface_container;         /* Tone 12 */
   struct m3_rgb surface_container_high;    /* Tone 17 */
   struct m3_rgb surface_container_highest; /* Tone 22 */

   /* Primary Accent */
   struct m3_rgb primary;                   /* Tone 80 */
   struct m3_rgb on_primary;                /* Tone 20 */
   struct m3_rgb primary_container;         /* Tone 30 */
   struct m3_rgb on_primary_container;      /* Tone 90 */

   /* Secondary Accent */
   struct m3_rgb secondary;                 /* Tone 80 */
   struct m3_rgb secondary_container;       /* Tone 30 */
   struct m3_rgb on_secondary_container;    /* Tone 90 */

   /* Tertiary Accent */
   struct m3_rgb tertiary;                  /* Tone 80 */
   struct m3_rgb on_tertiary;               /* Tone 20 */
   struct m3_rgb tertiary_container;        /* Tone 30 */
   struct m3_rgb on_tertiary_container;     /* Tone 90 */

   /* Text & Outlines */
   struct m3_rgb on_surface;                /* Tone 90 */
   struct m3_rgb on_surface_variant;        /* Tone 80 */
   struct m3_rgb outline;                   /* Tone 60 */
   struct m3_rgb outline_variant;           /* Tone 30 */

   /* Error */
   struct m3_rgb error;                     /* Tone 80 */
   struct m3_rgb on_error;                  /* Tone 20 */
   struct m3_rgb error_container;           /* Tone 30 */
   struct m3_rgb on_error_container;        /* Tone 90 */
};

#define M3_THEME_COUNT 4

static const struct m3_palette g_m3_palettes[M3_THEME_COUNT] = {
   /* 0: Pixel Blue (Default Android 14/15 Material You Dark) */
   {
      .name = "Pixel Blue",
      .surface                   = { 0.067f, 0.075f, 0.094f }, /* #111318 */
      .surface_container_low     = { 0.098f, 0.110f, 0.129f }, /* #191C21 */
      .surface_container         = { 0.118f, 0.125f, 0.149f }, /* #1E2026 */
      .surface_container_high    = { 0.157f, 0.165f, 0.192f }, /* #282A31 */
      .surface_container_highest = { 0.200f, 0.212f, 0.243f }, /* #33363E */

      .primary                   = { 0.659f, 0.780f, 0.980f }, /* #A8C7FA */
      .on_primary                = { 0.024f, 0.180f, 0.435f }, /* #062E6F */
      .primary_container         = { 0.000f, 0.290f, 0.467f }, /* #004A77 */
      .on_primary_container      = { 0.827f, 0.890f, 0.992f }, /* #D3E3FD */

      .secondary                 = { 0.745f, 0.776f, 0.863f }, /* #BEC6DC */
      .secondary_container       = { 0.243f, 0.278f, 0.349f }, /* #3E4759 */
      .on_secondary_container    = { 0.855f, 0.886f, 0.976f }, /* #DAE2F9 */

      .tertiary                  = { 0.569f, 0.847f, 0.690f }, /* #91D8B0 */
      .on_tertiary               = { 0.000f, 0.220f, 0.125f }, /* #003820 */
      .tertiary_container        = { 0.125f, 0.314f, 0.224f }, /* #205039 */
      .on_tertiary_container     = { 0.722f, 0.945f, 0.808f }, /* #B8F1CE */

      .on_surface                = { 0.890f, 0.890f, 0.910f }, /* #E3E3E8 */
      .on_surface_variant        = { 0.769f, 0.776f, 0.816f }, /* #C4C6D0 */
      .outline                   = { 0.557f, 0.565f, 0.600f }, /* #8E9099 */
      .outline_variant           = { 0.267f, 0.278f, 0.310f }, /* #44474F */

      .error                     = { 1.000f, 0.706f, 0.671f }, /* #FFB4AB */
      .on_error                  = { 0.412f, 0.000f, 0.020f }, /* #690005 */
      .error_container           = { 0.576f, 0.000f, 0.039f }, /* #93000A */
      .on_error_container        = { 1.000f, 0.855f, 0.839f }, /* #FFDAD6 */
   },
   /* 1: Sage Green (Material You Botanical Dark) */
   {
      .name = "Sage Green",
      .surface                   = { 0.067f, 0.078f, 0.067f }, /* #111411 */
      .surface_container_low     = { 0.098f, 0.114f, 0.098f }, /* #191D19 */
      .surface_container         = { 0.114f, 0.129f, 0.114f }, /* #1D211D */
      .surface_container_high    = { 0.153f, 0.173f, 0.153f }, /* #272C27 */
      .surface_container_highest = { 0.196f, 0.220f, 0.196f }, /* #323832 */

      .primary                   = { 0.651f, 0.827f, 0.627f }, /* #A6D3A0 */
      .on_primary                = { 0.075f, 0.220f, 0.078f }, /* #133814 */
      .primary_container         = { 0.157f, 0.314f, 0.153f }, /* #285027 */
      .on_primary_container      = { 0.761f, 0.937f, 0.733f }, /* #C2EFBB */

      .secondary                 = { 0.737f, 0.800f, 0.725f }, /* #BCCCB9 */
      .secondary_container       = { 0.239f, 0.294f, 0.235f }, /* #3D4B3C */
      .on_secondary_container    = { 0.847f, 0.910f, 0.835f }, /* #D8E8D5 */

      .tertiary                  = { 0.627f, 0.812f, 0.843f }, /* #A0CFD7 */
      .on_tertiary               = { 0.000f, 0.212f, 0.239f }, /* #00363D */
      .tertiary_container        = { 0.122f, 0.302f, 0.329f }, /* #1F4D54 */
      .on_tertiary_container     = { 0.737f, 0.922f, 0.953f }, /* #BCEBF3 */

      .on_surface                = { 0.886f, 0.894f, 0.878f }, /* #E2E4E0 */
      .on_surface_variant        = { 0.761f, 0.784f, 0.753f }, /* #C2C8C0 */
      .outline                   = { 0.549f, 0.576f, 0.541f }, /* #8C938A */
      .outline_variant           = { 0.263f, 0.286f, 0.259f }, /* #434942 */

      .error                     = { 1.000f, 0.706f, 0.671f },
      .on_error                  = { 0.412f, 0.000f, 0.020f },
      .error_container           = { 0.576f, 0.000f, 0.039f },
      .on_error_container        = { 1.000f, 0.855f, 0.839f },
   },
   /* 2: Ubuntu Terracotta (Warm Material You Dark) */
   {
      .name = "Terracotta",
      .surface                   = { 0.094f, 0.071f, 0.067f }, /* #181211 */
      .surface_container_low     = { 0.129f, 0.102f, 0.094f }, /* #211A18 */
      .surface_container         = { 0.149f, 0.118f, 0.110f }, /* #261E1C */
      .surface_container_high    = { 0.192f, 0.157f, 0.145f }, /* #312825 */
      .surface_container_highest = { 0.239f, 0.196f, 0.184f }, /* #3D322F */

      .primary                   = { 1.000f, 0.710f, 0.600f }, /* #FFB599 */
      .on_primary                = { 0.341f, 0.122f, 0.035f }, /* #571F09 */
      .primary_container         = { 0.478f, 0.188f, 0.078f }, /* #7A3014 */
      .on_primary_container      = { 1.000f, 0.859f, 0.804f }, /* #FFDBCD */

      .secondary                 = { 0.906f, 0.745f, 0.690f }, /* #E7BEB0 */
      .secondary_container       = { 0.365f, 0.251f, 0.212f }, /* #5D4036 */
      .on_secondary_container    = { 1.000f, 0.859f, 0.808f }, /* #FFDBCE */

      .tertiary                  = { 0.847f, 0.769f, 0.553f }, /* #D8C48D */
      .on_tertiary               = { 0.231f, 0.184f, 0.031f }, /* #3B2F08 */
      .tertiary_container        = { 0.325f, 0.271f, 0.102f }, /* #53451A */
      .on_tertiary_container     = { 0.961f, 0.878f, 0.655f }, /* #F5E0A7 */

      .on_surface                = { 0.941f, 0.878f, 0.859f }, /* #F0E0DB */
      .on_surface_variant        = { 0.847f, 0.761f, 0.733f }, /* #D8C2BB */
      .outline                   = { 0.627f, 0.549f, 0.522f }, /* #A08C85 */
      .outline_variant           = { 0.325f, 0.267f, 0.247f }, /* #53443F */

      .error                     = { 1.000f, 0.706f, 0.671f },
      .on_error                  = { 0.412f, 0.000f, 0.020f },
      .error_container           = { 0.576f, 0.000f, 0.039f },
      .on_error_container        = { 1.000f, 0.855f, 0.839f },
   },
   /* 3: Lavender (Material You Baseline Purple Dark) */
   {
      .name = "Lavender",
      .surface                   = { 0.078f, 0.071f, 0.094f }, /* #141218 */
      .surface_container_low     = { 0.114f, 0.106f, 0.125f }, /* #1D1B20 */
      .surface_container         = { 0.129f, 0.122f, 0.149f }, /* #211F26 */
      .surface_container_high    = { 0.169f, 0.161f, 0.188f }, /* #2B2930 */
      .surface_container_highest = { 0.212f, 0.204f, 0.231f }, /* #36343B */

      .primary                   = { 0.816f, 0.737f, 1.000f }, /* #D0BCFF */
      .on_primary                = { 0.220f, 0.118f, 0.447f }, /* #381E72 */
      .primary_container         = { 0.310f, 0.216f, 0.545f }, /* #4F378B */
      .on_primary_container      = { 0.918f, 0.867f, 1.000f }, /* #EADDFF */

      .secondary                 = { 0.800f, 0.761f, 0.863f }, /* #CCC2DC */
      .secondary_container       = { 0.290f, 0.267f, 0.345f }, /* #4A4458 */
      .on_secondary_container    = { 0.910f, 0.871f, 0.973f }, /* #E8DEF8 */

      .tertiary                  = { 0.937f, 0.722f, 0.784f }, /* #EFB8C8 */
      .on_tertiary               = { 0.286f, 0.145f, 0.196f }, /* #492532 */
      .tertiary_container        = { 0.388f, 0.231f, 0.282f }, /* #633B48 */
      .on_tertiary_container     = { 1.000f, 0.847f, 0.894f }, /* #FFD8E4 */

      .on_surface                = { 0.902f, 0.878f, 0.914f }, /* #E6E0E9 */
      .on_surface_variant        = { 0.792f, 0.769f, 0.816f }, /* #CAC4D0 */
      .outline                   = { 0.576f, 0.561f, 0.600f }, /* #938F99 */
      .outline_variant           = { 0.286f, 0.271f, 0.310f }, /* #49454F */

      .error                     = { 0.949f, 0.722f, 0.710f }, /* #F2B8B5 */
      .on_error                  = { 0.376f, 0.078f, 0.063f }, /* #601410 */
      .error_container           = { 0.549f, 0.114f, 0.094f }, /* #8C1D18 */
      .on_error_container        = { 0.976f, 0.867f, 0.863f }, /* #F9DEDC */
   },
};

static inline void
m3_theme_path(char *out, size_t sz)
{
   const char *rdir = getenv("XDG_RUNTIME_DIR");
   if (!rdir || !rdir[0]) rdir = "/tmp";
   snprintf(out, sz, "%s/silex-theme.conf", rdir);
}

static inline int
m3_theme_load_idx(time_t *inout_mtime)
{
   char path[256];
   m3_theme_path(path, sizeof(path));
   struct stat st;
   if (stat(path, &st) != 0)
      return -1;
   if (inout_mtime && *inout_mtime == st.st_mtime)
      return -1;
   if (inout_mtime)
      *inout_mtime = st.st_mtime;

   FILE *f = fopen(path, "r");
   if (!f) return -1;
   int idx = 0;
   char line[64];
   while (fgets(line, sizeof(line), f)) {
      if (strncmp(line, "theme_idx=", 10) == 0) {
         idx = atoi(line + 10);
         break;
      }
   }
   fclose(f);
   if (idx < 0 || idx >= M3_THEME_COUNT) idx = 0;
   return idx;
}

static inline void
m3_theme_save_idx(int idx)
{
   if (idx < 0 || idx >= M3_THEME_COUNT) idx = 0;
   char path[256];
   m3_theme_path(path, sizeof(path));
   FILE *f = fopen(path, "w");
   if (!f) return;
   fprintf(f, "theme_idx=%d\nname=%s\n", idx, g_m3_palettes[idx].name);
   fclose(f);
}

static inline const struct m3_palette *
m3_theme_get(int idx)
{
   if (idx < 0 || idx >= M3_THEME_COUNT) idx = 0;
   return &g_m3_palettes[idx];
}

#endif /* SILEX_M3_THEME_H */
