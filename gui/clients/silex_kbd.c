#define _GNU_SOURCE
#include <errno.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <poll.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <wayland-client.h>
#include <wayland-egl.h>
#include <EGL/egl.h>
#include <GLES3/gl3.h>

#include "xdg-shell-client-protocol.h"
#include "m3_theme.h"
#include "font_ios_ui.h"
#include "icons_ios.h"

#define SILEX_VKBD_SOCK_NAME "silex-vkbd.sock"
#define MAX_TOUCH_SLOTS      10
#define MAX_KEYS_PER_ROW     10
#define NUM_ROWS             5

struct silex_vkbd_msg {
   uint32_t type;    /* 1 = key press/release, 2 = modifiers update */
   uint32_t keycode; /* Linux evdev keycode */
   uint32_t state;   /* 1 = pressed, 0 = released */
   uint32_t mods;    /* bit0=Shift, bit1=Ctrl, bit2=Alt */
};

enum key_action {
   ACT_KEY = 0,     /* normal evdev key */
   ACT_SHIFT,
   ACT_CTRL,
   ACT_ALT,
   ACT_SYM,
   ACT_SPACE,
};

enum mod_state {
   MOD_OFF     = 0,
   MOD_ONESHOT = 1,
   MOD_LOCKED  = 2,
};

struct key_def {
   const char *label;      /* primary label */
   const char *shift_lbl;  /* uppercase label when Shift active (NULL = same) */
   const char *up_lbl;     /* swipe-up hint label (NULL = none) */
   float weight;           /* relative width weight in row */
   enum key_action act;
   uint32_t code;          /* primary evdev keycode */
   uint32_t code_mods;     /* forced mods (e.g. Shift for '!') */
   uint32_t up_code;       /* swipe-up evdev keycode (0 = none) */
   uint32_t up_mods;       /* forced mods for swipe-up */
   bool repeatable;        /* Backspace / arrows */
   bool accent;            /* highlight keycap (Enter) */
};

struct row_def {
   int count;
   struct key_def keys[MAX_KEYS_PER_ROW];
};

/* Row 0 Page 1: Terminal Extension Bar */
static const struct row_def g_row0_p1 = {
   .count = 8,
   .keys = {
      { "Esc",  NULL, "~",    1.0f, ACT_KEY,   KEY_ESC,   0, KEY_GRAVE,    1, false, false },
      { "Tab",  NULL, "|",    1.0f, ACT_KEY,   KEY_TAB,   0, KEY_BACKSLASH,1, false, false },
      { "Ctrl", NULL, NULL,   1.0f, ACT_CTRL,  0,         0, 0,            0, false, false },
      { "Alt",  NULL, NULL,   1.0f, ACT_ALT,   0,         0, 0,            0, false, false },
      { "<",    NULL, "Hom",  1.0f, ACT_KEY,   KEY_LEFT,  0, KEY_HOME,     0, true,  false },
      { "v",    NULL, "PgD",  1.0f, ACT_KEY,   KEY_DOWN,  0, KEY_PAGEDOWN, 0, true,  false },
      { "^",    NULL, "PgU",  1.0f, ACT_KEY,   KEY_UP,    0, KEY_PAGEUP,   0, true,  false },
      { ">",    NULL, "End",  1.0f, ACT_KEY,   KEY_RIGHT, 0, KEY_END,      0, true,  false },
   }
};

/* Row 0 Page 2: F1-F12 / Ins / Del */
static const struct row_def g_row0_p2 = {
   .count = 8,
   .keys = {
      { "F1",  NULL, "F7",  1.0f, ACT_KEY, KEY_F1,     0, KEY_F7,  0, false, false },
      { "F2",  NULL, "F8",  1.0f, ACT_KEY, KEY_F2,     0, KEY_F8,  0, false, false },
      { "F3",  NULL, "F9",  1.0f, ACT_KEY, KEY_F3,     0, KEY_F9,  0, false, false },
      { "F4",  NULL, "F10", 1.0f, ACT_KEY, KEY_F4,     0, KEY_F10, 0, false, false },
      { "F5",  NULL, "F11", 1.0f, ACT_KEY, KEY_F5,     0, KEY_F11, 0, false, false },
      { "F6",  NULL, "F12", 1.0f, ACT_KEY, KEY_F6,     0, KEY_F12, 0, false, false },
      { "Ins", NULL, NULL,  1.0f, ACT_KEY, KEY_INSERT, 0, 0,       0, false, false },
      { "Del", NULL, NULL,  1.0f, ACT_KEY, KEY_DELETE, 0, 0,       0, true,  false },
   }
};

/* Alpha layer rows 1..4 */
static const struct row_def g_alpha_rows[4] = {
   /* Row 1: Q-P (swipe-up 1-0) */
   {
      .count = 10,
      .keys = {
         { "q", "Q", "1", 1.0f, ACT_KEY, KEY_Q, 0, KEY_1, 0, false, false },
         { "w", "W", "2", 1.0f, ACT_KEY, KEY_W, 0, KEY_2, 0, false, false },
         { "e", "E", "3", 1.0f, ACT_KEY, KEY_E, 0, KEY_3, 0, false, false },
         { "r", "R", "4", 1.0f, ACT_KEY, KEY_R, 0, KEY_4, 0, false, false },
         { "t", "T", "5", 1.0f, ACT_KEY, KEY_T, 0, KEY_5, 0, false, false },
         { "y", "Y", "6", 1.0f, ACT_KEY, KEY_Y, 0, KEY_6, 0, false, false },
         { "u", "U", "7", 1.0f, ACT_KEY, KEY_U, 0, KEY_7, 0, false, false },
         { "i", "I", "8", 1.0f, ACT_KEY, KEY_I, 0, KEY_8, 0, false, false },
         { "o", "O", "9", 1.0f, ACT_KEY, KEY_O, 0, KEY_9, 0, false, false },
         { "p", "P", "0", 1.0f, ACT_KEY, KEY_P, 0, KEY_0, 0, false, false },
      }
   },
   /* Row 2: A-L (swipe-up ~ | - / _ : ; " ') */
   {
      .count = 9,
      .keys = {
         { "a", "A", "~",  1.15f, ACT_KEY, KEY_A, 0, KEY_GRAVE,      1, false, false },
         { "s", "S", "|",  1.00f, ACT_KEY, KEY_S, 0, KEY_BACKSLASH,  1, false, false },
         { "d", "D", "-",  1.00f, ACT_KEY, KEY_D, 0, KEY_MINUS,      0, false, false },
         { "f", "F", "/",  1.00f, ACT_KEY, KEY_F, 0, KEY_SLASH,      0, false, false },
         { "g", "G", "_",  1.00f, ACT_KEY, KEY_G, 0, KEY_MINUS,      1, false, false },
         { "h", "H", ":",  1.00f, ACT_KEY, KEY_H, 0, KEY_SEMICOLON,  1, false, false },
         { "j", "J", ";",  1.00f, ACT_KEY, KEY_J, 0, KEY_SEMICOLON,  0, false, false },
         { "k", "K", "\"", 1.00f, ACT_KEY, KEY_K, 0, KEY_APOSTROPHE, 1, false, false },
         { "l", "L", "'",  1.15f, ACT_KEY, KEY_L, 0, KEY_APOSTROPHE, 0, false, false },
      }
   },
   /* Row 3: Shift + Z-M + Backspace */
   {
      .count = 9,
      .keys = {
         { "Shf", NULL, NULL, 1.5f, ACT_SHIFT, 0,             0, 0,            0, false, false },
         { "z",   "Z",  "`",  1.0f, ACT_KEY,   KEY_Z,         0, KEY_GRAVE,    0, false, false },
         { "x",   "X",  "[",  1.0f, ACT_KEY,   KEY_X,         0, KEY_LEFTBRACE,0, false, false },
         { "c",   "C",  "]",  1.0f, ACT_KEY,   KEY_C,         0, KEY_RIGHTBRACE,0,false, false },
         { "v",   "V",  "=",  1.0f, ACT_KEY,   KEY_V,         0, KEY_EQUAL,    0, false, false },
         { "b",   "B",  "+",  1.0f, ACT_KEY,   KEY_B,         0, KEY_EQUAL,    1, false, false },
         { "n",   "N",  ",",  1.0f, ACT_KEY,   KEY_N,         0, KEY_COMMA,    0, false, false },
         { "m",   "M",  ".",  1.0f, ACT_KEY,   KEY_M,         0, KEY_DOT,      0, false, false },
         { "Del", NULL, NULL, 1.5f, ACT_KEY,   KEY_BACKSPACE, 0, 0,            0, true,  false },
      }
   },
   /* Row 4: [Sym] [/] [Space (drag cursor)] [-] [Enter] */
   {
      .count = 5,
      .keys = {
         { "Sym",   NULL, NULL, 1.5f, ACT_SYM,   0,         0, 0,             0, false, false },
         { "/",     NULL, "\\", 1.0f, ACT_KEY,   KEY_SLASH, 0, KEY_BACKSLASH, 0, false, false },
         { "Space", NULL, NULL, 4.5f, ACT_SPACE, KEY_SPACE, 0, 0,             0, false, false },
         { "-",     NULL, "_",  1.0f, ACT_KEY,   KEY_MINUS, 0, KEY_MINUS,     1, false, false },
         { "Enter", NULL, NULL, 2.0f, ACT_KEY,   KEY_ENTER, 0, 0,             0, false, true  },
      }
   }
};

/* Symbol layer rows 1..4 */
static const struct row_def g_sym_rows[4] = {
   /* Row 1: 1-0 */
   {
      .count = 10,
      .keys = {
         { "1", NULL, NULL, 1.0f, ACT_KEY, KEY_1, 0, 0, 0, false, false },
         { "2", NULL, NULL, 1.0f, ACT_KEY, KEY_2, 0, 0, 0, false, false },
         { "3", NULL, NULL, 1.0f, ACT_KEY, KEY_3, 0, 0, 0, false, false },
         { "4", NULL, NULL, 1.0f, ACT_KEY, KEY_4, 0, 0, 0, false, false },
         { "5", NULL, NULL, 1.0f, ACT_KEY, KEY_5, 0, 0, 0, false, false },
         { "6", NULL, NULL, 1.0f, ACT_KEY, KEY_6, 0, 0, 0, false, false },
         { "7", NULL, NULL, 1.0f, ACT_KEY, KEY_7, 0, 0, 0, false, false },
         { "8", NULL, NULL, 1.0f, ACT_KEY, KEY_8, 0, 0, 0, false, false },
         { "9", NULL, NULL, 1.0f, ACT_KEY, KEY_9, 0, 0, 0, false, false },
         { "0", NULL, NULL, 1.0f, ACT_KEY, KEY_0, 0, 0, 0, false, false },
      }
   },
   /* Row 2: ! @ # $ % ^ & * ( ) */
   {
      .count = 10,
      .keys = {
         { "!", NULL, NULL, 1.0f, ACT_KEY, KEY_1, 1, 0, 0, false, false },
         { "@", NULL, NULL, 1.0f, ACT_KEY, KEY_2, 1, 0, 0, false, false },
         { "#", NULL, NULL, 1.0f, ACT_KEY, KEY_3, 1, 0, 0, false, false },
         { "$", NULL, NULL, 1.0f, ACT_KEY, KEY_4, 1, 0, 0, false, false },
         { "%", NULL, NULL, 1.0f, ACT_KEY, KEY_5, 1, 0, 0, false, false },
         { "^", NULL, NULL, 1.0f, ACT_KEY, KEY_6, 1, 0, 0, false, false },
         { "&", NULL, NULL, 1.0f, ACT_KEY, KEY_7, 1, 0, 0, false, false },
         { "*", NULL, NULL, 1.0f, ACT_KEY, KEY_8, 1, 0, 0, false, false },
         { "(", NULL, NULL, 1.0f, ACT_KEY, KEY_9, 1, 0, 0, false, false },
         { ")", NULL, NULL, 1.0f, ACT_KEY, KEY_0, 1, 0, 0, false, false },
      }
   },
   /* Row 3: ~ ` [ ] { } \ | Backspace */
   {
      .count = 9,
      .keys = {
         { "~",   NULL, NULL, 1.0f, ACT_KEY, KEY_GRAVE,      1, 0, 0, false, false },
         { "`",   NULL, NULL, 1.0f, ACT_KEY, KEY_GRAVE,      0, 0, 0, false, false },
         { "[",   NULL, "<",  1.0f, ACT_KEY, KEY_LEFTBRACE,  0, KEY_COMMA, 1, false, false },
         { "]",   NULL, ">",  1.0f, ACT_KEY, KEY_RIGHTBRACE, 0, KEY_DOT,   1, false, false },
         { "{",   NULL, NULL, 1.0f, ACT_KEY, KEY_LEFTBRACE,  1, 0, 0, false, false },
         { "}",   NULL, NULL, 1.0f, ACT_KEY, KEY_RIGHTBRACE, 1, 0, 0, false, false },
         { "\\",  NULL, "?",  1.0f, ACT_KEY, KEY_BACKSLASH,  0, KEY_SLASH, 1, false, false },
         { "|",   NULL, ":",  1.0f, ACT_KEY, KEY_BACKSLASH,  1, KEY_SEMICOLON, 1, false, false },
         { "Del", NULL, NULL, 1.5f, ACT_KEY, KEY_BACKSPACE,  0, 0, 0, true,  false },
      }
   },
   /* Row 4: [ABC] [.] [Space] [=] [Enter] */
   {
      .count = 5,
      .keys = {
         { "ABC",   NULL, NULL, 1.5f, ACT_SYM,   0,         0, 0,         0, false, false },
         { ".",     NULL, ",",  1.0f, ACT_KEY,   KEY_DOT,   0, KEY_COMMA, 0, false, false },
         { "Space", NULL, NULL, 4.5f, ACT_SPACE, KEY_SPACE, 0, 0,         0, false, false },
         { "=",     NULL, "+",  1.0f, ACT_KEY,   KEY_EQUAL, 0, KEY_EQUAL, 1, false, false },
         { "Enter", NULL, NULL, 2.0f, ACT_KEY,   KEY_ENTER, 0, 0,         0, false, true  },
      }
   }
};

struct touch_slot {
   bool active;
   int32_t id;
   int row;
   int col;
   double start_x, start_y;
   double cur_x, cur_y;
   uint64_t down_ms;
   bool dragged;
   bool swipe_up;
   double space_accum_x;
   bool row0_swiped;
};

struct quad_vtx {
   float x, y, u, v, r, g, b, a;
};

struct kbd_app {
   struct wl_display *dpy;
   struct wl_registry *reg;
   struct wl_compositor *comp;
   struct xdg_wm_base *wm_base;
   struct wl_seat *seat;
   struct wl_touch *touch;

   struct wl_surface *surf;
   struct xdg_surface *xdg_surf;
   struct xdg_toplevel *xdg_top;
   struct wl_egl_window *egl_win;
   EGLDisplay egl_dpy;
   EGLContext egl_ctx;
   EGLSurface egl_surf;

   uint32_t width, height;
   bool configured;
   bool dirty;

   /* Virtual keyboard DGRAM socket */
   int vkbd_fd;
   struct sockaddr_un vkbd_addr;
   bool vkbd_ready;

   /* Layout & sticky modifier states */
   bool sym_mode;
   bool row0_page2;
   enum mod_state shift_st;
   enum mod_state ctrl_st;
   enum mod_state alt_st;
   uint64_t shift_tap_ms;
   uint64_t ctrl_tap_ms;
   uint64_t alt_tap_ms;

   /* Touch & auto-repeat */
   struct touch_slot slots[MAX_TOUCH_SLOTS];
   bool repeat_active;
   uint32_t repeat_code;
   uint32_t repeat_mods;
   uint64_t repeat_next_ms;

   /* GLES 3.0 renderer */
   GLuint prog_solid;
   GLuint prog_rrect;
   GLuint prog_glyph;
   GLuint font_tex;
   GLuint icon_tex;
   GLuint vbo;
   struct quad_vtx *verts;
   size_t vcount, vcap;

   /* Material You live theme sync */
   int theme_idx;
   time_t theme_mtime;
};

static volatile sig_atomic_t g_quit = 0;
static void on_sig(int s) { (void)s; g_quit = 1; }

static uint64_t
now_ms(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static const struct row_def *
get_row(const struct kbd_app *app, int row)
{
   if (row == 0)
      return app->row0_page2 ? &g_row0_p2 : &g_row0_p1;
   if (row < 1 || row >= NUM_ROWS)
      return NULL;
   return app->sym_mode ? &g_sym_rows[row - 1] : &g_alpha_rows[row - 1];
}

static void
row_y_bounds(const struct kbd_app *app, int row, float *y0, float *y1)
{
   float r0h = (float)app->height * (68.0f / 464.0f);
   if (r0h < 56.0f) r0h = 56.0f;
   float rh = ((float)app->height - r0h) / 4.0f;
   if (row == 0) {
      *y0 = 0.0f;
      *y1 = r0h;
   } else {
      *y0 = r0h + (float)(row - 1) * rh;
      *y1 = *y0 + rh;
   }
}

static void
key_x_bounds(const struct kbd_app *app, const struct row_def *rd, int col, float *x0, float *x1)
{
   float total = 0.0f;
   for (int i = 0; i < rd->count; i++) total += rd->keys[i].weight;
   float acc = 0.0f;
   for (int i = 0; i < col; i++) acc += rd->keys[i].weight;
   *x0 = (acc / total) * (float)app->width;
   *x1 = ((acc + rd->keys[col].weight) / total) * (float)app->width;
}

static bool
hit_test(const struct kbd_app *app, double x, double y, int *out_row, int *out_col)
{
   int row = -1;
   for (int r = 0; r < NUM_ROWS; r++) {
      float y0, y1;
      row_y_bounds(app, r, &y0, &y1);
      if (y >= (double)y0 && (y < (double)y1 || r == NUM_ROWS - 1)) {
         row = r;
         break;
      }
   }
   if (row < 0) return false;
   const struct row_def *rd = get_row(app, row);
   if (!rd) return false;

   for (int c = 0; c < rd->count; c++) {
      float x0, x1;
      key_x_bounds(app, rd, c, &x0, &x1);
      if (x >= (double)x0 && (x < (double)x1 || c == rd->count - 1)) {
         *out_row = row;
         *out_col = c;
         return true;
      }
   }
   return false;
}

/* =========================================================================
 * Virtual keyboard DGRAM sender
 * ========================================================================= */
static void
vkbd_open(struct kbd_app *app)
{
   app->vkbd_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
   if (app->vkbd_fd < 0) return;

   const char *rdir = getenv("XDG_RUNTIME_DIR");
   if (!rdir) rdir = "/tmp";
   memset(&app->vkbd_addr, 0, sizeof(app->vkbd_addr));
   app->vkbd_addr.sun_family = AF_UNIX;
   snprintf(app->vkbd_addr.sun_path, sizeof(app->vkbd_addr.sun_path),
            "%s/%s", rdir, SILEX_VKBD_SOCK_NAME);
   app->vkbd_ready = true;
}

static uint32_t
active_mod_mask(const struct kbd_app *app)
{
   uint32_t m = 0;
   if (app->shift_st != MOD_OFF) m |= 1U;
   if (app->ctrl_st  != MOD_OFF) m |= 2U;
   if (app->alt_st   != MOD_OFF) m |= 4U;
   return m;
}

static void
vkbd_send_key(struct kbd_app *app, uint32_t keycode, uint32_t forced_mods)
{
   if (!app->vkbd_ready || app->vkbd_fd < 0 || keycode == 0) return;
   uint32_t mods = active_mod_mask(app) | forced_mods;
   struct silex_vkbd_msg msg = { .type = 1, .keycode = keycode, .state = 1, .mods = mods };
   ssize_t s1 = sendto(app->vkbd_fd, &msg, sizeof(msg), 0,
                       (struct sockaddr *)&app->vkbd_addr, sizeof(app->vkbd_addr));
   msg.state = 0;
   ssize_t s2 = sendto(app->vkbd_fd, &msg, sizeof(msg), 0,
                       (struct sockaddr *)&app->vkbd_addr, sizeof(app->vkbd_addr));
   (void)s1; (void)s2;
}

static void
consume_oneshot_mods(struct kbd_app *app)
{
   bool changed = false;
   if (app->shift_st == MOD_ONESHOT) { app->shift_st = MOD_OFF; changed = true; }
   if (app->ctrl_st  == MOD_ONESHOT) { app->ctrl_st  = MOD_OFF; changed = true; }
   if (app->alt_st   == MOD_ONESHOT) { app->alt_st   = MOD_OFF; changed = true; }
   if (changed) app->dirty = true;
}

static void
cycle_sticky_mod(enum mod_state *st, uint64_t *last_ms, uint64_t now)
{
   if (*st == MOD_OFF) {
      *st = MOD_ONESHOT;
   } else if (*st == MOD_ONESHOT) {
      if (now - *last_ms < 400ULL)
         *st = MOD_LOCKED;
      else
         *st = MOD_OFF;
   } else {
      *st = MOD_OFF;
   }
   *last_ms = now;
}

/* =========================================================================
 * Touch handling (zero dead-zone, swipe-up, spacebar cursor trackpad, repeat)
 * ========================================================================= */
static struct touch_slot *
find_slot(struct kbd_app *app, int32_t id, bool create)
{
   for (int i = 0; i < MAX_TOUCH_SLOTS; i++) {
      if (app->slots[i].active && app->slots[i].id == id)
         return &app->slots[i];
   }
   if (!create) return NULL;
   for (int i = 0; i < MAX_TOUCH_SLOTS; i++) {
      if (!app->slots[i].active) {
         memset(&app->slots[i], 0, sizeof(app->slots[i]));
         app->slots[i].active = true;
         app->slots[i].id = id;
         app->slots[i].row = -1;
         app->slots[i].col = -1;
         return &app->slots[i];
      }
   }
   return NULL;
}

static void
touch_down(void *d, struct wl_touch *tc, uint32_t ser, uint32_t tm,
           struct wl_surface *sf, int32_t id, wl_fixed_t fx, wl_fixed_t fy)
{
   (void)tc; (void)ser; (void)tm; (void)sf;
   struct kbd_app *app = d;
   double x = wl_fixed_to_double(fx);
   double y = wl_fixed_to_double(fy);

   int row = -1, col = -1;
   if (!hit_test(app, x, y, &row, &col)) return;

   struct touch_slot *sl = find_slot(app, id, true);
   if (!sl) return;
   sl->row = row;
   sl->col = col;
   sl->start_x = sl->cur_x = x;
   sl->start_y = sl->cur_y = y;
   sl->down_ms = now_ms();
   sl->dragged = false;
   sl->swipe_up = false;
   sl->space_accum_x = 0.0;
   sl->row0_swiped = false;

   const struct row_def *rd = get_row(app, row);
   if (rd && col < rd->count && rd->keys[col].repeatable) {
      /* Immediate fire on press for Backspace & arrows + schedule auto-repeat */
      vkbd_send_key(app, rd->keys[col].code, rd->keys[col].code_mods);
      app->repeat_active = true;
      app->repeat_code = rd->keys[col].code;
      app->repeat_mods = rd->keys[col].code_mods;
      app->repeat_next_ms = sl->down_ms + 350ULL;
   }
   app->dirty = true;
}

static void
touch_motion(void *d, struct wl_touch *tc, uint32_t tm, int32_t id, wl_fixed_t fx, wl_fixed_t fy)
{
   (void)tc; (void)tm;
   struct kbd_app *app = d;
   struct touch_slot *sl = find_slot(app, id, false);
   if (!sl || sl->row < 0) return;

   double x = wl_fixed_to_double(fx);
   double y = wl_fixed_to_double(fy);
   double dx_step = x - sl->cur_x;
   sl->cur_x = x;
   sl->cur_y = y;

   double dx = x - sl->start_x;
   double dy = y - sl->start_y;

   const struct row_def *rd = get_row(app, sl->row);
   if (!rd || sl->col >= rd->count) return;
   const struct key_def *kd = &rd->keys[sl->col];

   /* Row 0 horizontal swipe toggles Page 1 <-> Page 2 (F1-F12 / Ins / Del) */
   if (sl->row == 0 && !sl->row0_swiped && fabs(dx) > 56.0 && fabs(dx) > fabs(dy) * 1.5) {
      sl->row0_swiped = true;
      sl->dragged = true;
      app->repeat_active = false;
      app->row0_page2 = !app->row0_page2;
      app->dirty = true;
      return;
   }

   /* Spacebar horizontal drag -> cursor Left/Right trackpad */
   if (kd->act == ACT_SPACE) {
      if (!sl->dragged && fabs(dx) > 22.0) {
         sl->dragged = true;
         sl->space_accum_x = dx;
      } else if (sl->dragged) {
         sl->space_accum_x += dx_step;
      }
      const double step_px = 28.0;
      while (sl->space_accum_x >= step_px) {
         vkbd_send_key(app, KEY_RIGHT, 0);
         sl->space_accum_x -= step_px;
      }
      while (sl->space_accum_x <= -step_px) {
         vkbd_send_key(app, KEY_LEFT, 0);
         sl->space_accum_x += step_px;
      }
      return;
   }

   /* Swipe-up detection for secondary symbol/number/Home/PgUp/etc. */
   if (kd->up_code != 0) {
      bool want_up = (dy < -30.0);
      if (want_up != sl->swipe_up) {
         sl->swipe_up = want_up;
         if (want_up) app->repeat_active = false;
         app->dirty = true;
      }
   }
}

static void
touch_up(void *d, struct wl_touch *tc, uint32_t ser, uint32_t tm, int32_t id)
{
   (void)tc; (void)ser; (void)tm;
   struct kbd_app *app = d;
   struct touch_slot *sl = find_slot(app, id, false);
   if (!sl) return;

   int row = sl->row, col = sl->col;
   bool dragged = sl->dragged;
   bool swipe_up = sl->swipe_up;
   uint64_t held_ms = now_ms() - sl->down_ms;
   sl->active = false;
   app->repeat_active = false;
   app->dirty = true;

   if (row < 0 || dragged) return;
   const struct row_def *rd = get_row(app, row);
   if (!rd || col >= rd->count) return;
   const struct key_def *kd = &rd->keys[col];

   uint64_t tnow = now_ms();
   switch (kd->act) {
   case ACT_SHIFT:
      cycle_sticky_mod(&app->shift_st, &app->shift_tap_ms, tnow);
      return;
   case ACT_CTRL:
      cycle_sticky_mod(&app->ctrl_st, &app->ctrl_tap_ms, tnow);
      return;
   case ACT_ALT:
      cycle_sticky_mod(&app->alt_st, &app->alt_tap_ms, tnow);
      return;
   case ACT_SYM:
      app->sym_mode = !app->sym_mode;
      return;
   case ACT_SPACE:
      vkbd_send_key(app, KEY_SPACE, 0);
      consume_oneshot_mods(app);
      return;
   case ACT_KEY:
      if (kd->repeatable && !swipe_up) {
         /* Already fired on touch_down */
         consume_oneshot_mods(app);
         return;
      }
      if ((swipe_up || held_ms >= 550ULL) && kd->up_code != 0) {
         vkbd_send_key(app, kd->up_code, kd->up_mods);
      } else {
         vkbd_send_key(app, kd->code, kd->code_mods);
      }
      consume_oneshot_mods(app);
      return;
   }
}

static void
touch_frame(void *d, struct wl_touch *tc) { (void)d; (void)tc; }

static void
touch_cancel(void *d, struct wl_touch *tc)
{
   (void)tc;
   struct kbd_app *app = d;
   for (int i = 0; i < MAX_TOUCH_SLOTS; i++)
      app->slots[i].active = false;
   app->repeat_active = false;
   app->dirty = true;
}

static const struct wl_touch_listener g_touch_listener = {
   .down = touch_down,
   .up = touch_up,
   .motion = touch_motion,
   .frame = touch_frame,
   .cancel = touch_cancel,
};

/* =========================================================================
 * Wayland / xdg-shell wiring
 * ========================================================================= */
static void
seat_caps(void *d, struct wl_seat *seat, uint32_t caps)
{
   struct kbd_app *app = d;
   if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !app->touch) {
      app->touch = wl_seat_get_touch(seat);
      wl_touch_add_listener(app->touch, &g_touch_listener, app);
   }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d; (void)s; (void)n; }
static const struct wl_seat_listener g_seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t ser) { (void)d; xdg_wm_base_pong(wm, ser); }
static const struct xdg_wm_base_listener g_wm_listener = { .ping = wm_ping };

static void
xdg_surf_cfg(void *d, struct xdg_surface *xs, uint32_t ser)
{
   struct kbd_app *app = d;
   xdg_surface_ack_configure(xs, ser);
   app->configured = true;
   app->dirty = true;
}
static const struct xdg_surface_listener g_xdg_surf_listener = { .configure = xdg_surf_cfg };

static void
xdg_top_cfg(void *d, struct xdg_toplevel *xt, int32_t w, int32_t h, struct wl_array *s)
{
   (void)xt; (void)s;
   struct kbd_app *app = d;
   if (w > 0 && h > 0 && ((uint32_t)w != app->width || (uint32_t)h != app->height)) {
      app->width = (uint32_t)w;
      app->height = (uint32_t)h;
      if (app->egl_win)
         wl_egl_window_resize(app->egl_win, (int)app->width, (int)app->height, 0, 0);
      app->dirty = true;
   }
}
static void xdg_top_close(void *d, struct xdg_toplevel *xt) { (void)d; (void)xt; g_quit = 1; }
static const struct xdg_toplevel_listener g_xdg_top_listener = { .configure = xdg_top_cfg, .close = xdg_top_close };

static void
reg_global(void *d, struct wl_registry *r, uint32_t id, const char *iface, uint32_t ver)
{
   (void)ver;
   struct kbd_app *app = d;
   if (strcmp(iface, wl_compositor_interface.name) == 0)
      app->comp = wl_registry_bind(r, id, &wl_compositor_interface, 4);
   else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
      app->wm_base = wl_registry_bind(r, id, &xdg_wm_base_interface, 1);
      xdg_wm_base_add_listener(app->wm_base, &g_wm_listener, app);
   } else if (strcmp(iface, wl_seat_interface.name) == 0) {
      app->seat = wl_registry_bind(r, id, &wl_seat_interface, 5);
      wl_seat_add_listener(app->seat, &g_seat_listener, app);
   }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t id) { (void)d; (void)r; (void)id; }
static const struct wl_registry_listener g_reg_listener = { .global = reg_global, .global_remove = reg_remove };

/* =========================================================================
 * GLES 3.0 Renderer (batched keycaps + bitmap glyph atlas)
 * ========================================================================= */
static const char *VS_SRC =
   "#version 300 es\n"
   "layout(location=0) in vec2 a_pos;\n"
   "layout(location=1) in vec2 a_uv;\n"
   "layout(location=2) in vec4 a_col;\n"
   "out vec2 v_uv;\n"
   "out vec4 v_col;\n"
   "void main() {\n"
   "   gl_Position = vec4(a_pos, 0.0, 1.0);\n"
   "   v_uv = a_uv;\n"
   "   v_col = a_col;\n"
   "}\n";

static const char *FS_SOLID =
   "#version 300 es\n"
   "precision mediump float;\n"
   "in vec4 v_col;\n"
   "out vec4 o_col;\n"
   "void main() { o_col = v_col; }\n";

/* SDF rounded keycap shader: v_uv encodes local [0..1] in keycap, uniform u_ksize encodes (w, h, radius) */
static const char *FS_RRECT =
   "#version 300 es\n"
   "precision mediump float;\n"
   "in vec2 v_uv;\n"
   "in vec4 v_col;\n"
   "out vec4 o_col;\n"
   "void main() {\n"
   "   vec2 p = abs(v_uv - 0.5) * 2.0;\n"
   "   float r = 0.24;\n"
   "   vec2 q = p - vec2(1.0 - r, 1.0 - r * 1.15);\n"
   "   float d = length(max(q, 0.0)) - r;\n"
   "   float a = smoothstep(0.05, -0.05, d);\n"
   "   if (a < 0.01) discard;\n"
   "   /* Subtle iOS top highlight & bottom depth */\n"
   "   float grad = mix(1.06, 0.94, v_uv.y);\n"
   "   o_col = vec4(v_col.rgb * grad, v_col.a * a);\n"
   "}\n";

static const char *FS_GLYPH =
   "#version 300 es\n"
   "precision mediump float;\n"
   "uniform sampler2D u_tex;\n"
   "in vec2 v_uv;\n"
   "in vec4 v_col;\n"
   "out vec4 o_col;\n"
   "void main() {\n"
   "   float a = texture(u_tex, v_uv).r;\n"
   "   o_col = vec4(v_col.rgb, v_col.a * a);\n"
   "}\n";

static GLuint
build_prog(const char *vs, const char *fs)
{
   GLuint v = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(v, 1, &vs, NULL);
   glCompileShader(v);
   GLuint f = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(f, 1, &fs, NULL);
   glCompileShader(f);
   GLuint p = glCreateProgram();
   glAttachShader(p, v);
   glAttachShader(p, f);
   glLinkProgram(p);
   glDeleteShader(v);
   glDeleteShader(f);
   return p;
}

static void
push_quad(struct kbd_app *app, float x0, float y0, float x1, float y1,
          float u0, float v0, float u1, float v1,
          float r, float g, float b, float a)
{
   if (app->vcount + 6 > app->vcap) {
      app->vcap = app->vcap ? app->vcap * 2 : 4096;
      app->verts = realloc(app->verts, app->vcap * sizeof(*app->verts));
   }
   float nx0 = (x0 / (float)app->width)  * 2.0f - 1.0f;
   float nx1 = (x1 / (float)app->width)  * 2.0f - 1.0f;
   float ny0 = 1.0f - (y0 / (float)app->height) * 2.0f;
   float ny1 = 1.0f - (y1 / (float)app->height) * 2.0f;
   struct quad_vtx *q = &app->verts[app->vcount];
   q[0] = (struct quad_vtx){ nx0, ny0, u0, v0, r, g, b, a };
   q[1] = (struct quad_vtx){ nx1, ny0, u1, v0, r, g, b, a };
   q[2] = (struct quad_vtx){ nx0, ny1, u0, v1, r, g, b, a };
   q[3] = (struct quad_vtx){ nx1, ny0, u1, v0, r, g, b, a };
   q[4] = (struct quad_vtx){ nx1, ny1, u1, v1, r, g, b, a };
   q[5] = (struct quad_vtx){ nx0, ny1, u0, v1, r, g, b, a };
   app->vcount += 6;
}

static void
push_text(struct kbd_app *app, float cx, float cy, float px_h,
          const char *str, float r, float g, float b, float a)
{
   if (!str || !*str) return;
   float sc = px_h / (float)SILEX_UI_FONT_PX_SIZE;
   float total_w = 0.0f;
   for (const char *p = str; *p; p++) {
      uint8_t c = (uint8_t)*p;
      if (c < 32 || c > 126) c = '?';
      total_w += silex_ui_font_glyphs[c - 32].adv * sc;
   }
   float pen_x = cx - total_w * 0.5f;
   float y0 = cy - px_h * 0.50f;

   for (const char *p = str; *p; p++) {
      uint8_t c = (uint8_t)*p;
      if (c < 32 || c > 126) c = '?';
      const struct silex_ui_font_glyph *glp = &silex_ui_font_glyphs[c - 32];
      if (glp->w > 0 && glp->h > 0) {
         float u0 = (float)glp->x / (float)SILEX_UI_FONT_ATLAS_W;
         float v0 = (float)glp->y / (float)SILEX_UI_FONT_ATLAS_H;
         float u1 = (float)(glp->x + glp->w) / (float)SILEX_UI_FONT_ATLAS_W;
         float v1 = (float)(glp->y + glp->h) / (float)SILEX_UI_FONT_ATLAS_H;
         float px0 = pen_x + (float)glp->xoff * sc;
         float py0 = y0 + (float)glp->yoff * sc;
         push_quad(app, px0, py0, px0 + (float)glp->w * sc, py0 + (float)glp->h * sc,
                   u0, v0, u1, v1, r, g, b, a);
      }
      pen_x += glp->adv * sc;
   }
}

static void
flush_batch(struct kbd_app *app, GLuint prog)
{
   if (app->vcount == 0) return;
   glUseProgram(prog);
   glBindBuffer(GL_ARRAY_BUFFER, app->vbo);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(app->vcount * sizeof(*app->verts)),
                app->verts, GL_STREAM_DRAW);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct quad_vtx), (void *)0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct quad_vtx), (void *)8);
   glEnableVertexAttribArray(2);
   glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct quad_vtx), (void *)16);
   glDrawArrays(GL_TRIANGLES, 0, (GLsizei)app->vcount);
   app->vcount = 0;
}

static bool
gl_init(struct kbd_app *app)
{
   app->egl_dpy = eglGetDisplay((EGLNativeDisplayType)app->dpy);
   if (app->egl_dpy == EGL_NO_DISPLAY || !eglInitialize(app->egl_dpy, NULL, NULL))
      return false;
   eglBindAPI(EGL_OPENGL_ES_API);

   EGLint cfg_attr[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
      EGL_BUFFER_SIZE, 32,
      EGL_NONE
   };
   EGLConfig cfgs[32], cfg = NULL;
   EGLint n = 0;
   if (!eglChooseConfig(app->egl_dpy, cfg_attr, cfgs, 32, &n) || n == 0)
      return false;
   for (EGLint i = 0; i < n; i++) {
      EGLint r = 0, g = 0, b = 0, a = 0;
      eglGetConfigAttrib(app->egl_dpy, cfgs[i], EGL_RED_SIZE, &r);
      eglGetConfigAttrib(app->egl_dpy, cfgs[i], EGL_GREEN_SIZE, &g);
      eglGetConfigAttrib(app->egl_dpy, cfgs[i], EGL_BLUE_SIZE, &b);
      eglGetConfigAttrib(app->egl_dpy, cfgs[i], EGL_ALPHA_SIZE, &a);
      if (r == 8 && g == 8 && b == 8 && a == 8) { cfg = cfgs[i]; break; }
   }
   if (!cfg) cfg = cfgs[0];

   EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   app->egl_ctx = eglCreateContext(app->egl_dpy, cfg, EGL_NO_CONTEXT, ctx_attr);
   app->egl_win = wl_egl_window_create(app->surf, (int)app->width, (int)app->height);
   app->egl_surf = eglCreateWindowSurface(app->egl_dpy, cfg, (EGLNativeWindowType)app->egl_win, NULL);
   if (!app->egl_ctx || !app->egl_surf) return false;
   eglMakeCurrent(app->egl_dpy, app->egl_surf, app->egl_surf, app->egl_ctx);
   eglSwapInterval(app->egl_dpy, 0);

   app->prog_solid = build_prog(VS_SRC, FS_SOLID);
   app->prog_rrect = build_prog(VS_SRC, FS_RRECT);
   app->prog_glyph = build_prog(VS_SRC, FS_GLYPH);
   glGenBuffers(1, &app->vbo);

   /* Upload anti-aliased Inter Medium glyph atlas */
   glGenTextures(1, &app->font_tex);
   glBindTexture(GL_TEXTURE_2D, app->font_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_UI_FONT_ATLAS_W, SILEX_UI_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_ui_font_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   /* Upload anti-aliased SF-style icon atlas */
   glGenTextures(1, &app->icon_tex);
   glBindTexture(GL_TEXTURE_2D, app->icon_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_ICON_ATLAS_W, SILEX_ICON_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_icon_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   return true;
}

static bool
is_key_pressed(const struct kbd_app *app, int row, int col, bool *out_up)
{
   for (int i = 0; i < MAX_TOUCH_SLOTS; i++) {
      if (app->slots[i].active && app->slots[i].row == row && app->slots[i].col == col) {
         if (out_up) *out_up = app->slots[i].swipe_up;
         return true;
      }
   }
   if (out_up) *out_up = false;
   return false;
}

static int
key_icon_id(const struct key_def *kd)
{
   if (kd->act == ACT_SHIFT) return ICON_SHIFT;
   if (kd->code == KEY_BACKSPACE) return ICON_BACKSPACE;
   if (kd->code == KEY_ENTER) return ICON_ENTER;
   if (kd->code == KEY_LEFT) return ICON_LEFT;
   if (kd->code == KEY_DOWN) return ICON_DOWN;
   if (kd->code == KEY_UP) return ICON_UP;
   if (kd->code == KEY_RIGHT) return ICON_RIGHT;
   return -1;
}

static void
push_icon(struct kbd_app *app, int icon_id, float cx, float cy, float sz,
          float r, float g, float b, float a)
{
   int gx = (icon_id % SILEX_ICON_COLS) * SILEX_ICON_SZ;
   int gy = (icon_id / SILEX_ICON_COLS) * SILEX_ICON_SZ;
   float u0 = (float)gx / (float)SILEX_ICON_ATLAS_W;
   float v0 = (float)gy / (float)SILEX_ICON_ATLAS_H;
   float u1 = (float)(gx + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_W;
   float v1 = (float)(gy + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_H;
   push_quad(app, cx - sz * 0.5f, cy - sz * 0.5f, cx + sz * 0.5f, cy + sz * 0.5f,
             u0, v0, u1, v1, r, g, b, a);
}

static void
render(struct kbd_app *app)
{
   const struct m3_palette *p = m3_theme_get(app->theme_idx);

   glViewport(0, 0, (GLsizei)app->width, (GLsizei)app->height);
   /* Material You Gboard backdrop (surface_container_low) */
   glClearColor(p->surface_container_low.r, p->surface_container_low.g, p->surface_container_low.b, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);
   glDisable(GL_BLEND);

   /* Row 0 Terminal Extension Bar (M3 surface) */
   app->vcount = 0;
   float r0y0, r0y1;
   row_y_bounds(app, 0, &r0y0, &r0y1);
   push_quad(app, 0, 0, (float)app->width, r0y1, 0, 0, 0, 0,
             p->surface.r, p->surface.g, p->surface.b, 1.0f);
   push_quad(app, 0, 0, (float)app->width, 1.5f, 0, 0, 0, 0,
             p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.85f);
   push_quad(app, 0, r0y1 - 1.0f, (float)app->width, r0y1, 0, 0, 0, 0,
             p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.55f);
   flush_batch(app, app->prog_solid);

   /* Pass 1: Material You Gboard Rounded Keycaps */
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   app->vcount = 0;

   const float pad_x = 5.0f;
   const float pad_y = 6.0f;
   for (int r = 0; r < NUM_ROWS; r++) {
      const struct row_def *rd = get_row(app, r);
      float y0, y1;
      row_y_bounds(app, r, &y0, &y1);
      for (int c = 0; c < rd->count; c++) {
         const struct key_def *kd = &rd->keys[c];
         float x0, x1;
         key_x_bounds(app, rd, c, &x0, &x1);
         bool sw_up = false;
         bool pressed = is_key_pressed(app, r, c, &sw_up);

         /* M3 Gboard Tonal Keycap Mapping */
         bool is_fn = (r == 0 || kd->act == ACT_SHIFT || kd->act == ACT_SYM ||
                       kd->code == KEY_BACKSPACE);
         struct m3_rgb kc = is_fn ? p->secondary_container : p->surface_container_high;
         if (kd->accent) kc = p->primary_container; /* M3 Capsule Enter key */

         enum mod_state ms = MOD_OFF;
         if (kd->act == ACT_SHIFT) ms = app->shift_st;
         else if (kd->act == ACT_CTRL) ms = app->ctrl_st;
         else if (kd->act == ACT_ALT)  ms = app->alt_st;
         if (ms == MOD_ONESHOT) kc = p->primary;
         else if (ms == MOD_LOCKED) kc = p->tertiary;

         if (pressed) {
            kc = sw_up ? p->primary : p->surface_container_highest;
         }

         /* Subtle tonal lip */
         push_quad(app, x0 + pad_x, y0 + pad_y + 2.0f, x1 - pad_x, y1 - pad_y + 2.0f,
                   0.0f, 0.0f, 1.0f, 1.0f, p->surface.r, p->surface.g, p->surface.b, 0.75f);
         /* Keycap body */
         push_quad(app, x0 + pad_x, y0 + pad_y, x1 - pad_x, y1 - pad_y,
                   0.0f, 0.0f, 1.0f, 1.0f, kc.r, kc.g, kc.b, 1.0f);
      }
   }
   flush_batch(app, app->prog_rrect);

   /* Pass 2: Vector Icons for special keys */
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, app->icon_tex);
   app->vcount = 0;
   for (int r = 0; r < NUM_ROWS; r++) {
      const struct row_def *rd = get_row(app, r);
      float y0, y1;
      row_y_bounds(app, r, &y0, &y1);
      for (int c = 0; c < rd->count; c++) {
         const struct key_def *kd = &rd->keys[c];
         int ico = key_icon_id(kd);
         if (ico < 0) continue;
         bool sw_up = false;
         bool pressed = is_key_pressed(app, r, c, &sw_up);
         if (pressed && sw_up && kd->up_lbl) continue;
         float x0, x1;
         key_x_bounds(app, rd, c, &x0, &x1);
         float cx = (x0 + x1) * 0.5f;
         float cy = (y0 + y1) * 0.5f + (kd->up_lbl ? 6.0f : 0.0f);
         float sz = (r == 0) ? 30.0f : 38.0f;

         struct m3_rgb fg = kd->accent ? p->on_primary_container : p->on_secondary_container;
         if (kd->act == ACT_SHIFT && app->shift_st == MOD_ONESHOT) fg = p->on_primary;
         else if (kd->act == ACT_SHIFT && app->shift_st == MOD_LOCKED) fg = p->on_tertiary;
         push_icon(app, ico, cx, cy, sz, fg.r, fg.g, fg.b, 1.0f);
      }
   }
   flush_batch(app, app->prog_glyph);

   /* Pass 3: Crisp Inter Medium Key labels & swipe-up hints */
   glBindTexture(GL_TEXTURE_2D, app->font_tex);
   app->vcount = 0;
   for (int r = 0; r < NUM_ROWS; r++) {
      const struct row_def *rd = get_row(app, r);
      float y0, y1;
      row_y_bounds(app, r, &y0, &y1);
      for (int c = 0; c < rd->count; c++) {
         const struct key_def *kd = &rd->keys[c];
         float x0, x1;
         key_x_bounds(app, rd, c, &x0, &x1);
         bool sw_up = false;
         bool pressed = is_key_pressed(app, r, c, &sw_up);
         int ico = key_icon_id(kd);

         bool is_fn = (r == 0 || kd->act == ACT_SHIFT || kd->act == ACT_SYM ||
                       kd->code == KEY_BACKSPACE);
         struct m3_rgb fg = is_fn ? p->on_secondary_container : p->on_surface;
         enum mod_state ms = MOD_OFF;
         if (kd->act == ACT_SHIFT) ms = app->shift_st;
         else if (kd->act == ACT_CTRL) ms = app->ctrl_st;
         else if (kd->act == ACT_ALT)  ms = app->alt_st;
         if (ms == MOD_ONESHOT) fg = p->on_primary;
         else if (ms == MOD_LOCKED) fg = p->on_tertiary;
         if (pressed && sw_up) fg = p->on_primary;

         if (ico < 0 || (pressed && sw_up && kd->up_lbl)) {
            const char *lbl = kd->label;
            if (app->shift_st != MOD_OFF && kd->shift_lbl)
               lbl = kd->shift_lbl;
            if (pressed && sw_up && kd->up_lbl)
               lbl = kd->up_lbl;

            float cx = (x0 + x1) * 0.5f;
            float cy = (y0 + y1) * 0.5f + (kd->up_lbl ? 7.0f : 0.0f);
            float fpx = (r == 0 || strlen(lbl) >= 3) ? 28.0f : 44.0f;
            push_text(app, cx, cy, fpx, lbl, fg.r, fg.g, fg.b, 1.0f);
         }

         /* Top-right swipe-up hint */
         if (kd->up_lbl && !(pressed && sw_up)) {
            float hx = x1 - pad_x - (float)strlen(kd->up_lbl) * 6.0f - 8.0f;
            float hy = y0 + pad_y + 13.0f;
            push_text(app, hx, hy, 20.0f, kd->up_lbl,
                      p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, 0.85f);
         }
      }
   }
   flush_batch(app, app->prog_glyph);

   eglSwapBuffers(app->egl_dpy, app->egl_surf);
   app->dirty = false;
}

int
main(void)
{
   signal(SIGINT, on_sig);
   signal(SIGTERM, on_sig);

   struct kbd_app app = { .width = 720, .height = 500, .vkbd_fd = -1, .dirty = true };
   vkbd_open(&app);

   app.dpy = wl_display_connect(NULL);
   if (!app.dpy) {
      fprintf(stderr, "[silex-kbd] Failed to connect to Wayland display\n");
      return 1;
   }
   app.reg = wl_display_get_registry(app.dpy);
   wl_registry_add_listener(app.reg, &g_reg_listener, &app);
   wl_display_roundtrip(app.dpy);

   app.surf = wl_compositor_create_surface(app.comp);
   app.xdg_surf = xdg_wm_base_get_xdg_surface(app.wm_base, app.surf);
   xdg_surface_add_listener(app.xdg_surf, &g_xdg_surf_listener, &app);
   app.xdg_top = xdg_surface_get_toplevel(app.xdg_surf);
   xdg_toplevel_add_listener(app.xdg_top, &g_xdg_top_listener, &app);
   xdg_toplevel_set_app_id(app.xdg_top, "silex.keyboard");
   xdg_toplevel_set_title(app.xdg_top, "Silex Keyboard");
   wl_surface_commit(app.surf);

   while (!app.configured && wl_display_dispatch(app.dpy) != -1) {}

   if (!gl_init(&app)) {
      fprintf(stderr, "[silex-kbd] GLES3 init failed\n");
      return 1;
   }
   fprintf(stderr, "[silex-kbd] Ready (%ux%u)\n", app.width, app.height);

   int wl_fd = wl_display_get_fd(app.dpy);
   int init_th = m3_theme_load_idx(&app.theme_mtime);
   if (init_th >= 0) app.theme_idx = init_th;

   while (!g_quit) {
      int new_th = m3_theme_load_idx(&app.theme_mtime);
      if (new_th >= 0 && new_th != app.theme_idx) {
         app.theme_idx = new_th;
         app.dirty = true;
      }
      if (app.dirty) render(&app);
      wl_display_flush(app.dpy);

      int timeout = 500; /* lightweight 2Hz stat check for live Material You theme switches */
      if (app.repeat_active) {
         uint64_t t = now_ms();
         if (t >= app.repeat_next_ms) {
            vkbd_send_key(&app, app.repeat_code, app.repeat_mods);
            app.repeat_next_ms = t + 36ULL; /* ~28 Hz */
         }
         timeout = (int)(app.repeat_next_ms > t ? app.repeat_next_ms - t : 1);
      }

      struct pollfd pfd = { .fd = wl_fd, .events = POLLIN };
      int ret = poll(&pfd, 1, timeout);
      if (ret > 0 && (pfd.revents & POLLIN)) {
         if (wl_display_dispatch(app.dpy) < 0)
            break;
      }
   }

   if (app.vkbd_fd >= 0) close(app.vkbd_fd);
   free(app.verts);
   eglDestroySurface(app.egl_dpy, app.egl_surf);
   eglDestroyContext(app.egl_dpy, app.egl_ctx);
   eglTerminate(app.egl_dpy);
   wl_egl_window_destroy(app.egl_win);
   wl_display_disconnect(app.dpy);
   return 0;
}
