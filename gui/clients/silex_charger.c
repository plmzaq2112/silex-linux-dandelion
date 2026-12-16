#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>
#include <xf86drm.h>
#include <xf86drmMode.h>

#include "font_ios_ui.h"
#include "font_clock_hd.h"

static volatile sig_atomic_t g_running = 1;

static void
on_sig(int sig)
{
   (void)sig;
   g_running = 0;
}

static uint64_t
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static bool
read_int(const char *path, int *out)
{
   FILE *f = fopen(path, "r");
   if (!f) return false;
   int v = 0;
   bool ok = (fscanf(f, "%d", &v) == 1);
   fclose(f);
   if (ok) *out = v;
   return ok;
}

static bool
read_str(const char *path, char *buf, size_t sz)
{
   FILE *f = fopen(path, "r");
   if (!f) return false;
   bool ok = (fgets(buf, (int)sz, f) != NULL);
   fclose(f);
   if (ok) {
      char *nl = strpbrk(buf, "\r\n");
      if (nl) *nl = '\0';
   }
   return ok;
}

static void
write_str(const char *path, const char *val)
{
   int fd = open(path, O_WRONLY | O_CLOEXEC);
   if (fd >= 0) {
      ssize_t r = write(fd, val, strlen(val));
      (void)r;
      close(fd);
   }
}

static void
set_backlight(bool on)
{
   if (on) {
      write_str("/sys/class/backlight/panel-backlight/bl_power", "0\n");
      write_str("/sys/class/backlight/panel-backlight/brightness", "720\n");
   } else {
      write_str("/sys/class/backlight/panel-backlight/brightness", "0\n");
      write_str("/sys/class/backlight/panel-backlight/bl_power", "4\n");
   }
}

struct bat_info {
   int pct;
   int mv;
   bool online;
   bool full;
};

static void
poll_battery(struct bat_info *b)
{
   int cap = 50, uv = 0, on_bq = -1;
   if (read_int("/sys/class/power_supply/adc-battery/capacity", &cap) ||
       read_int("/sys/class/power_supply/battery/capacity", &cap)) {
      if (cap < 0) cap = 0;
      if (cap > 100) cap = 100;
      b->pct = cap;
   }
   if (read_int("/sys/class/power_supply/adc-battery/voltage_now", &uv))
      b->mv = uv / 1000;

   /* Trust real hardware BQ256xx charger IC (usb-charger-0 can stay stale at 1!) */
   char st[32] = { 0 };
   bool have_st = read_str("/sys/class/power_supply/bq256xx-charger/status", st, sizeof(st));
   if (read_int("/sys/class/power_supply/bq256xx-charger/online", &on_bq)) {
      b->online = (on_bq > 0);
      if (have_st && (strncmp(st, "Not charging", 12) == 0 || strncmp(st, "Discharging", 11) == 0))
         b->online = false;
   } else {
      int on_usb = 0;
      read_int("/sys/class/power_supply/usb-charger-0/online", &on_usb);
      b->online = (on_usb > 0);
   }
   b->full = have_st && (strncmp(st, "Full", 4) == 0);
   if (b->online && !b->full && b->pct >= 100)
      b->pct = 99; /* CV top-off in progress: only show 100% once BQ256xx reports Full */
   if (b->full)
      b->pct = 100;
}

/* =========================================================================
 * Software Anti-Aliased XRGB8888 Canvas Renderer (Zero GPU/EGL Overhead!)
 * ========================================================================= */
struct fb_canvas {
   uint32_t *px;
   uint32_t w, h, pitch_px;
};

static inline void
blend_px(struct fb_canvas *c, int x, int y, uint8_t r, uint8_t g, uint8_t b, float a)
{
   if ((unsigned)x >= c->w || (unsigned)y >= c->h || a <= 0.004f)
      return;
   if (a >= 0.996f) {
      c->px[(size_t)y * c->pitch_px + (size_t)x] = ((uint32_t)r << 16) | ((uint32_t)g << 8) | b;
      return;
   }
   uint32_t dst = c->px[(size_t)y * c->pitch_px + (size_t)x];
   uint8_t dr = (uint8_t)((dst >> 16) & 0xff);
   uint8_t dg = (uint8_t)((dst >> 8) & 0xff);
   uint8_t db = (uint8_t)(dst & 0xff);
   float ia = 1.0f - a;
   uint8_t nr = (uint8_t)(r * a + dr * ia);
   uint8_t ng = (uint8_t)(g * a + dg * ia);
   uint8_t nb = (uint8_t)(b * a + db * ia);
   c->px[(size_t)y * c->pitch_px + (size_t)x] = ((uint32_t)nr << 16) | ((uint32_t)ng << 8) | nb;
}

static void
draw_ring(struct fb_canvas *c, float cx, float cy, float r_outer, float thick,
          float frac, float pulse, uint8_t ar, uint8_t ag, uint8_t ab)
{
   float r_inner = r_outer - thick;
   float r_mid = (r_outer + r_inner) * 0.5f;
   float half_t = thick * 0.5f;
   int x0 = (int)(cx - r_outer - 24.0f);
   int x1 = (int)(cx + r_outer + 24.0f);
   int y0 = (int)(cy - r_outer - 24.0f);
   int y1 = (int)(cy + r_outer + 24.0f);
   if (x0 < 0) x0 = 0;
   if (y0 < 0) y0 = 0;
   if (x1 >= (int)c->w) x1 = (int)c->w - 1;
   if (y1 >= (int)c->h) y1 = (int)c->h - 1;

   float max_ang = frac * 6.2831853f;
   for (int y = y0; y <= y1; y++) {
      float dy = (float)y - cy;
      for (int x = x0; x <= x1; x++) {
         float dx = (float)x - cx;
         float dist = sqrtf(dx * dx + dy * dy);
         float dr = fabsf(dist - r_mid);

         /* Soft ambient charging glow around active ring */
         if (dr < half_t + 22.0f) {
            float ang = atan2f(dx, -dy); /* 0 at 12 o'clock, clockwise [0..2pi) */
            if (ang < 0.0f) ang += 6.2831853f;

            /* Background track ring */
            float track_a = 0.0f;
            if (dr < half_t + 1.0f) {
               track_a = (half_t + 0.5f - dr);
               if (track_a < 0.0f) track_a = 0.0f;
               if (track_a > 1.0f) track_a = 1.0f;
            }
            if (track_a > 0.0f)
               blend_px(c, x, y, 36, 42, 52, track_a);

            /* Active arc + soft outer aura */
            if (ang <= max_ang) {
               if (dr < half_t + 1.0f) {
                  float a = half_t + 0.5f - dr;
                  if (a < 0.0f) a = 0.0f;
                  if (a > 1.0f) a = 1.0f;
                  float bright = 0.88f + 0.12f * pulse;
                  uint8_t rr = (uint8_t)(ar * bright > 255 ? 255 : ar * bright);
                  uint8_t gg = (uint8_t)(ag * bright > 255 ? 255 : ag * bright);
                  uint8_t bb = (uint8_t)(ab * bright > 255 ? 255 : ab * bright);
                  blend_px(c, x, y, rr, gg, bb, a);
               } else {
                  float g_t = 1.0f - (dr - half_t) / 22.0f;
                  if (g_t > 0.0f)
                     blend_px(c, x, y, ar, ag, ab, g_t * g_t * (0.20f + 0.14f * pulse));
               }
            }
         }
      }
   }
}

static void
draw_hd_digits_1to1(struct fb_canvas *c, float cx, float cy, const char *str,
                    uint8_t r, uint8_t g, uint8_t b)
{
   /* Exact 1:1 native 136px Inter-Variable HD atlas blit (zero scaling -> razor sharp!) */
   float total_w = 0.0f;
   for (size_t i = 0; str[i]; i++) {
      uint8_t ch = (uint8_t)str[i];
      if (ch >= '0' && ch <= ':')
         total_w += silex_clock_font_glyphs[ch - '0'].adv;
   }
   int pen_x = (int)(cx - total_w * 0.5f + 0.5f);
   int base_y = (int)(cy - (float)SILEX_CLOCK_FONT_PX_SIZE * 0.5f + 0.5f);
   for (size_t i = 0; str[i]; i++) {
      uint8_t ch = (uint8_t)str[i];
      if (ch < '0' || ch > ':') continue;
      const struct silex_clock_font_glyph *gl = &silex_clock_font_glyphs[ch - '0'];
      int dst_x0 = pen_x + gl->xoff;
      int dst_y0 = base_y + gl->yoff;
      for (int y = 0; y < gl->h; y++) {
         int sy = gl->y + y;
         if (sy < 0 || sy >= SILEX_CLOCK_FONT_ATLAS_H) continue;
         const uint8_t *row = &silex_clock_font_atlas[sy * SILEX_CLOCK_FONT_ATLAS_W + gl->x];
         for (int x = 0; x < gl->w; x++) {
            uint8_t cov = row[x];
            if (cov > 1)
               blend_px(c, dst_x0 + x, dst_y0 + y, r, g, b, (float)cov / 255.0f);
         }
      }
      pen_x += (int)(gl->adv + 0.5f);
   }
}

static inline float
sample_ui_bilinear(int gx, int gy, int gw, int gh, float u, float v)
{
   if (u < 0.0f) u = 0.0f;
   if (v < 0.0f) v = 0.0f;
   if (u > (float)(gw - 1)) u = (float)(gw - 1);
   if (v > (float)(gh - 1)) v = (float)(gh - 1);
   int x0 = (int)u, y0 = (int)v;
   int x1 = (x0 + 1 < gw) ? x0 + 1 : x0;
   int y1 = (y0 + 1 < gh) ? y0 + 1 : y0;
   float fx = u - (float)x0, fy = v - (float)y0;
   float c00 = (float)silex_ui_font_atlas[(gy + y0) * SILEX_UI_FONT_ATLAS_W + (gx + x0)];
   float c10 = (float)silex_ui_font_atlas[(gy + y0) * SILEX_UI_FONT_ATLAS_W + (gx + x1)];
   float c01 = (float)silex_ui_font_atlas[(gy + y1) * SILEX_UI_FONT_ATLAS_W + (gx + x0)];
   float c11 = (float)silex_ui_font_atlas[(gy + y1) * SILEX_UI_FONT_ATLAS_W + (gx + x1)];
   float top = c00 + (c10 - c00) * fx;
   float bot = c01 + (c11 - c01) * fx;
   return (top + (bot - top) * fy) / 255.0f;
}

static void
draw_ui_text_centered(struct fb_canvas *c, float cx, float y, float px_h, const char *str,
                      uint8_t r, uint8_t g, uint8_t b, float alpha)
{
   float sc = px_h / (float)SILEX_UI_FONT_PX_SIZE;
   float tw = 0.0f;
   for (size_t i = 0; str[i]; i++) {
      uint8_t ch = (uint8_t)str[i];
      if (ch < 32 || ch > 126) ch = '?';
      tw += silex_ui_font_glyphs[ch - 32].adv * sc;
   }
   float pen_x = cx - tw * 0.5f;
   for (size_t i = 0; str[i]; i++) {
      uint8_t ch = (uint8_t)str[i];
      if (ch < 32 || ch > 126) ch = '?';
      const struct silex_ui_font_glyph *gl = &silex_ui_font_glyphs[ch - 32];
      if (gl->w > 0 && gl->h > 0) {
         float dst_x0 = pen_x + (float)gl->xoff * sc;
         float dst_y0 = y + (float)gl->yoff * sc;
         int dw = (int)ceilf((float)gl->w * sc);
         int dh = (int)ceilf((float)gl->h * sc);
         for (int py = 0; py < dh; py++) {
            float v = ((float)py + 0.5f) / sc - 0.5f;
            for (int px = 0; px < dw; px++) {
               float u = ((float)px + 0.5f) / sc - 0.5f;
               float cov = sample_ui_bilinear(gl->x, gl->y, gl->w, gl->h, u, v);
               if (cov > 0.006f)
                  blend_px(c, (int)dst_x0 + px, (int)dst_y0 + py, r, g, b, cov * alpha);
            }
         }
      }
      pen_x += gl->adv * sc;
   }
}

static void
draw_lightning(struct fb_canvas *c, float cx, float cy, uint8_t r, uint8_t g, uint8_t b, float alpha)
{
   /* Clean crisp bolt polygon via two filled triangles */
   for (int dy = -26; dy <= 26; dy++) {
      float t = (float)(dy + 26) / 52.0f;
      int x0, x1;
      if (dy <= 2) {
         x0 = (int)(cx + 4.0f - t * 28.0f);
         x1 = (int)(cx + 12.0f - t * 14.0f);
      } else {
         float t2 = (float)(dy - 2) / 24.0f;
         x0 = (int)(cx - 2.0f - t2 * 6.0f);
         x1 = (int)(cx + 14.0f - t2 * 22.0f);
      }
      for (int x = x0; x <= x1; x++)
         blend_px(c, x, (int)cy + dy, r, g, b, alpha);
   }
}

static void
render_charger_frame(struct fb_canvas *c, const struct bat_info *b, float phase, const char *status_msg)
{
   /* Pure black background */
   memset(c->px, 0, (size_t)c->h * c->pitch_px * 4U);

   float cx = (float)c->w * 0.5f;
   float cy = (float)c->h * 0.44f;
   float pulse = 0.5f + 0.5f * sinf(phase);

   uint8_t ar = 52, ag = 211, ab = 132; /* emerald green */
   if (b->pct < 20) {
      ar = 242; ag = 78; ab = 90;       /* coral red */
   } else if (b->pct < 50) {
      ar = 245; ag = 178; ab = 48;      /* warm amber */
   }

   float frac = (float)b->pct / 100.0f;
   if (frac < 0.03f) frac = 0.03f;
   draw_ring(c, cx, cy, 196.0f, 18.0f, frac, b->full ? 1.0f : pulse, ar, ag, ab);

   char num[8];
   snprintf(num, sizeof(num), "%d", b->pct);
   draw_hd_digits_1to1(c, cx, cy - 8.0f, num, 246, 248, 252);
   draw_ui_text_centered(c, cx, cy + 78.0f, 36.0f, "%", 180, 190, 205, 0.90f);

   if (!b->full && b->online)
      draw_lightning(c, cx, cy - 118.0f, ar, ag, ab, 0.75f + 0.25f * pulse);

   char sub[64];
   if (status_msg && status_msg[0]) {
      snprintf(sub, sizeof(sub), "%s", status_msg);
   } else if (b->full) {
      snprintf(sub, sizeof(sub), "Charged  %d.%02d V", b->mv / 1000, (b->mv % 1000) / 10);
   } else {
      snprintf(sub, sizeof(sub), "Charging  %d.%02d V", b->mv / 1000, (b->mv % 1000) / 10);
   }
   draw_ui_text_centered(c, cx, cy + 244.0f, 32.0f, sub, ar, ag, ab, 0.95f);
   draw_ui_text_centered(c, cx, (float)c->h - 110.0f, 24.0f,
                         "Hold Power button to start Silex OS", 150, 160, 175, 0.72f);
}

/* =========================================================================
 * Main Offline Charging Loop (DRM Dumb Buffer + Power Key + Auto-Sleep)
 * ========================================================================= */
int
main(int argc, char **argv)
{
   bool demo_mode = (argc > 1 && strcmp(argv[1], "--demo") == 0);
   signal(SIGINT, on_sig);
   signal(SIGTERM, on_sig);

   int drm_fd = open("/dev/dri/card1", O_RDWR | O_CLOEXEC);
   if (drm_fd < 0) drm_fd = open("/dev/dri/card0", O_RDWR | O_CLOEXEC);
   if (drm_fd < 0) {
      perror("[silex-charger] open /dev/dri/card");
      return 1;
   }
   drmSetMaster(drm_fd);

   drmModeRes *res = drmModeGetResources(drm_fd);
   if (!res) { close(drm_fd); return 1; }

   drmModeConnector *conn = NULL;
   for (int i = 0; i < res->count_connectors; i++) {
      drmModeConnector *c = drmModeGetConnector(drm_fd, res->connectors[i]);
      if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
         conn = c;
         break;
      }
      if (c) drmModeFreeConnector(c);
   }
   if (!conn) { drmModeFreeResources(res); close(drm_fd); return 1; }

   uint32_t crtc_id = res->crtcs[0];
   if (conn->encoder_id) {
      drmModeEncoder *enc = drmModeGetEncoder(drm_fd, conn->encoder_id);
      if (enc) {
         if (enc->crtc_id) crtc_id = enc->crtc_id;
         drmModeFreeEncoder(enc);
      }
   }
   drmModeModeInfo mode = conn->modes[0];

   /* Double-buffered dumb framebuffers */
   uint32_t handles[2] = { 0 }, fbs[2] = { 0 }, pitch = 0;
   uint64_t size = 0;
   uint32_t *maps[2] = { NULL, NULL };
   for (int i = 0; i < 2; i++) {
      struct drm_mode_create_dumb creq = { .width = mode.hdisplay, .height = mode.vdisplay, .bpp = 32 };
      if (ioctl(drm_fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0) return 1;
      handles[i] = creq.handle;
      pitch = creq.pitch;
      size = creq.size;
      if (drmModeAddFB(drm_fd, mode.hdisplay, mode.vdisplay, 24, 32, pitch, handles[i], &fbs[i]) != 0)
         return 1;
      struct drm_mode_map_dumb mreq = { .handle = handles[i] };
      if (ioctl(drm_fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0) return 1;
      maps[i] = mmap(NULL, (size_t)size, PROT_READ | PROT_WRITE, MAP_SHARED, drm_fd, (off_t)mreq.offset);
      if (maps[i] == MAP_FAILED) return 1;
   }

   /* Open Power key (event1) for wake / long-press boot (no touch wake to save power) */
   int pwr_fd = open("/dev/input/event1", O_RDONLY | O_NONBLOCK | O_CLOEXEC);

   struct bat_info bat = { .pct = 50, .mv = 3900, .online = true, .full = false };
   poll_battery(&bat);

   bool screen_on = true;
   uint64_t screen_on_ms = now_ms();
   uint64_t pwr_down_ms = 0;
   uint64_t unplug_since_ms = 0;
   uint64_t last_bat_ms = 0;
   uint64_t start_ms = now_ms();
   int cur_fb = 0;
   float phase = 0.0f;

   set_backlight(true);
   struct fb_canvas cv = { .px = maps[0], .w = mode.hdisplay, .h = mode.vdisplay, .pitch_px = pitch / 4U };
   render_charger_frame(&cv, &bat, phase, NULL);
   drmModeSetCrtc(drm_fd, crtc_id, fbs[0], 0, 0, &conn->connector_id, 1, &mode);

   while (g_running) {
      uint64_t t = now_ms();
      if (demo_mode && (t - start_ms >= 5000ULL))
         break;

      if (t - last_bat_ms >= 500ULL) {
         last_bat_ms = t;
         poll_battery(&bat);
         if (!demo_mode) {
            if (!bat.online) {
               if (!unplug_since_ms) unplug_since_ms = t;
               if (t - unplug_since_ms >= 1500ULL) {
                  /* Charger unplugged -> show message briefly & power off cleanly */
                  set_backlight(true);
                  cv.px = maps[cur_fb];
                  render_charger_frame(&cv, &bat, 0.0f, "Charger unplugged");
                  drmModeSetCrtc(drm_fd, crtc_id, fbs[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
                  usleep(700000);
                  set_backlight(false);
                  sync();
                  reboot(RB_POWER_OFF);
                  break;
               }
            } else {
               unplug_since_ms = 0;
            }
         }
      }

      /* Long-press Power button (>= 1.5s) -> boot into full Silex OS */
      if (!demo_mode && pwr_down_ms && (t - pwr_down_ms >= 1500ULL)) {
         set_backlight(true);
         cv.px = maps[cur_fb];
         render_charger_frame(&cv, &bat, 0.0f, "Booting Silex OS...");
         drmModeSetCrtc(drm_fd, crtc_id, fbs[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
         usleep(500000);
         sync();
         reboot(RB_AUTOBOOT);
         break;
      }

      /* Auto screen-off after 8 seconds to keep charging cool & ultra-low-power */
      if (!demo_mode && screen_on && (t - screen_on_ms >= 8000ULL)) {
         screen_on = false;
         set_backlight(false);
      }

      if (screen_on) {
         cur_fb ^= 1;
         cv.px = maps[cur_fb];
         phase += 0.14f;
         render_charger_frame(&cv, &bat, phase, NULL);
         drmModeSetCrtc(drm_fd, crtc_id, fbs[cur_fb], 0, 0, &conn->connector_id, 1, &mode);
      }

      struct pollfd pfds[1];
      int nfds = 0;
      if (pwr_fd >= 0) { pfds[nfds].fd = pwr_fd; pfds[nfds].events = POLLIN; nfds++; }
      int timeout_ms = screen_on ? 50 : 1000;
      if (poll(pfds, (nfds_t)nfds, timeout_ms) > 0) {
         struct input_event ev;
         while (read(pwr_fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev)) {
            if (ev.type == EV_KEY && ev.code == KEY_POWER) {
               if (ev.value == 1) {
                  pwr_down_ms = now_ms();
                  if (!screen_on) {
                     screen_on = true;
                     screen_on_ms = pwr_down_ms;
                     set_backlight(true);
                  } else {
                     screen_on_ms = pwr_down_ms;
                  }
                  if (demo_mode) g_running = 0;
               } else if (ev.value == 0) {
                  pwr_down_ms = 0;
               }
            }
         }
      }
   }

   if (pwr_fd >= 0) close(pwr_fd);
   for (int i = 0; i < 2; i++) {
      munmap(maps[i], (size_t)size);
      drmModeRmFB(drm_fd, fbs[i]);
      struct drm_mode_destroy_dumb dreq = { .handle = handles[i] };
      ioctl(drm_fd, DRM_IOCTL_MODE_DESTROY_DUMB, &dreq);
   }
   drmModeFreeConnector(conn);
   drmModeFreeResources(res);
   close(drm_fd);
   return 0;
}
