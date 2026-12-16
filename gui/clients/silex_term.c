#define _GNU_SOURCE
#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <poll.h>
#include <pty.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <math.h>
#include <termios.h>
#include <unistd.h>
#include <wayland-client.h>
#include <wayland-egl.h>
#include <xkbcommon/xkbcommon.h>

#include "xdg-shell-client-protocol.h"
#include "font_term_mono.h"
#include "font_ios_ui.h"
#include "icons_ios.h"

#define MAX_TABS   8
#define MAX_COLS   80
#define MAX_ROWS   80
#define SB_LINES   500
#define CELL_W     18 /* Native 30px NotoSansMono advance */
#define CELL_H     36 /* Crisp 36px line height */
#define PAD_X      12 /* Clean left/right Ubuntu terminal margin */
#define PAD_Y      8  /* Clean top margin below tab bar */
#define TAB_BAR_H  72 /* 36dp capsule tab bar */

struct term_cell {
   uint8_t ch;
   uint8_t fg;
   uint8_t bg;
   uint8_t attrs; /* bit0=bold, bit1=reverse */
};

struct term_tab {
   bool active;
   int pty_fd;
   pid_t pid;
   int cols, rows;
   int cx, cy;
   int scroll_top, scroll_bot;
   bool pending_wrap;
   bool cursor_visible;
   uint8_t fg, bg, attrs;
   struct term_cell grid[MAX_ROWS][MAX_COLS];
   struct term_cell alt_grid[MAX_ROWS][MAX_COLS];
   struct term_cell sb[SB_LINES][MAX_COLS];
   int sb_head;      /* next write index in ring */
   int sb_count;     /* valid lines in ring (0..SB_LINES) */
   int scroll_off;   /* 0 = live bottom, >0 = scrolled up N lines */
   int saved_cx, saved_cy;
   bool alt_screen;

   /* ANSI escape parser state */
   int esc_state; /* 0=normal, 1=ESC, 2=CSI, 3=OSC, 4=charset, 5=ST */
   char csi_buf[64];
   int csi_len;
   char osc_buf[96];
   int osc_len;
   char title[32];
   float anim_x;     /* smooth browser-style horizontal tab slide X */
   bool anim_x_init;
};

/* Authentic Ubuntu GNOME Terminal (Tango / Aubergine) 16-color palette */
static const float g_pal[16][3] = {
   {0.188f, 0.039f, 0.141f}, /* 0 default bg: Ubuntu Aubergine #300A24 */
   {0.800f, 0.000f, 0.000f}, /* 1 red #CC0000 */
   {0.306f, 0.604f, 0.024f}, /* 2 green #4E9A06 */
   {0.769f, 0.627f, 0.000f}, /* 3 yellow #C4A000 */
   {0.204f, 0.396f, 0.643f}, /* 4 blue #3465A4 */
   {0.459f, 0.314f, 0.482f}, /* 5 magenta #75507B */
   {0.024f, 0.596f, 0.604f}, /* 6 cyan #06989A */
   {0.933f, 0.933f, 0.925f}, /* 7 white #EEEEEC */
   {0.333f, 0.341f, 0.325f}, /* 8 bright black #555753 */
   {0.937f, 0.161f, 0.161f}, /* 9 bright red #EF2929 */
   {0.541f, 0.886f, 0.204f}, /* 10 bright green #8AE234 */
   {0.988f, 0.914f, 0.310f}, /* 11 bright yellow #FCE94F */
   {0.447f, 0.624f, 0.812f}, /* 12 bright blue #729FCF */
   {0.678f, 0.498f, 0.659f}, /* 13 bright magenta #AD7FA8 */
   {0.204f, 0.886f, 0.886f}, /* 14 bright cyan #34E2E2 */
   {0.973f, 0.973f, 0.969f}, /* 15 bright white #F8F8F7 */
};

/* Batched vertex: pos(2) + uv(2) + fg(4) + bg(4) */
struct glyph_vtx {
   float x, y, u, v;
   float r, g, b, a;
};

#define MAX_BATCH_VERTS (MAX_COLS * MAX_ROWS * 12 + 4096)

struct app_state {
   struct wl_display *display;
   struct wl_compositor *compositor;
   struct wl_seat *seat;
   struct wl_keyboard *keyboard;
   struct wl_touch *touch;
   struct xdg_wm_base *wm_base;
   struct wl_surface *surface;
   struct xdg_surface *xdg_surface;
   struct xdg_toplevel *xdg_toplevel;
   struct wl_egl_window *egl_win;

   EGLDisplay egl_dpy;
   EGLContext egl_ctx;
   EGLSurface egl_surf;

   GLuint prog_solid, prog_rrect, prog_glyph;
   GLuint atlas_tex, ui_font_tex, icon_tex;
   GLuint vbo, vbo_rrect, vbo_glyph, vbo_ui_text, vbo_icon;
   struct glyph_vtx *verts;

   struct xkb_context *xkb_ctx;
   struct xkb_keymap *xkb_keymap;
   struct xkb_state *xkb_state;

   int width, height;
   bool configured;
   bool running;
   bool dirty;

   struct term_tab tabs[MAX_TABS];
   int cur_tab;

   /* Touch vertical scrollback tracking */
   bool scrolling;
   int32_t scroll_touch_id;
   double scroll_last_y;
   double scroll_accum;

   /* Compositor keyboard toggle DGRAM socket */
   int vkbd_fd;
   struct sockaddr_un vkbd_addr;
};

static void
term_toggle_keyboard(struct app_state *st)
{
   if (st->vkbd_fd < 0) {
      st->vkbd_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
      const char *rdir = getenv("XDG_RUNTIME_DIR");
      if (!rdir) rdir = "/tmp";
      memset(&st->vkbd_addr, 0, sizeof(st->vkbd_addr));
      st->vkbd_addr.sun_family = AF_UNIX;
      snprintf(st->vkbd_addr.sun_path, sizeof(st->vkbd_addr.sun_path), "%s/silex-vkbd.sock", rdir);
   }
   if (st->vkbd_fd >= 0) {
      uint32_t pkt[4] = { 3, 0, 0, 0 }; /* type=3 -> toggle L2 keyboard */
      ssize_t r = sendto(st->vkbd_fd, pkt, sizeof(pkt), 0,
                         (struct sockaddr *)&st->vkbd_addr, sizeof(st->vkbd_addr));
      (void)r;
   }
}

static bool
term_tick_tab_anim(struct app_state *st)
{
   bool moving = false;
   float tx = 14.0f;
   for (int i = 0; i < MAX_TABS; i++) {
      if (!st->tabs[i].active) continue;
      bool sel = (i == st->cur_tab);
      float tw = sel ? 196.0f : 128.0f;
      if (!st->tabs[i].anim_x_init) {
         st->tabs[i].anim_x = tx;
         st->tabs[i].anim_x_init = true;
      } else {
         float diff = tx - st->tabs[i].anim_x;
         if (fabsf(diff) > 0.8f) {
            st->tabs[i].anim_x += diff * 0.28f;
            moving = true;
         } else {
            st->tabs[i].anim_x = tx;
         }
      }
      tx += tw + 8.0f;
   }
   if (moving) st->dirty = true;
   return moving;
}

/* =========================================================================
 * Terminal Tab PTY + Ubuntu xterm-256color Emulator
 * ========================================================================= */
static void
tab_clear_row(struct term_tab *t, int r)
{
   for (int c = 0; c < MAX_COLS; c++) {
      t->grid[r][c].ch = ' ';
      t->grid[r][c].fg = 7;
      t->grid[r][c].bg = 0;
      t->grid[r][c].attrs = 0;
   }
}

static void
tab_clear_grid(struct term_tab *t)
{
   for (int r = 0; r < MAX_ROWS; r++)
      tab_clear_row(t, r);
}

static void
tab_scroll_region_up(struct term_tab *t, int top, int bot, int n)
{
   if (top < 0) top = 0;
   if (bot >= t->rows) bot = t->rows - 1;
   if (top >= bot || n <= 0) return;
   for (int k = 0; k < n; k++) {
      /* Save scrolled-off top row into scrollback ring when scrolling full normal screen */
      if (!t->alt_screen && top == 0 && bot == t->rows - 1) {
         memcpy(t->sb[t->sb_head], t->grid[0], sizeof(t->grid[0]));
         t->sb_head = (t->sb_head + 1) % SB_LINES;
         if (t->sb_count < SB_LINES) t->sb_count++;
      }
      memmove(&t->grid[top], &t->grid[top + 1], sizeof(t->grid[0]) * (size_t)(bot - top));
      tab_clear_row(t, bot);
   }
}

static void
tab_scroll_region_down(struct term_tab *t, int top, int bot, int n)
{
   if (top < 0) top = 0;
   if (bot >= t->rows) bot = t->rows - 1;
   if (top >= bot || n <= 0) return;
   for (int k = 0; k < n; k++) {
      memmove(&t->grid[top + 1], &t->grid[top], sizeof(t->grid[0]) * (size_t)(bot - top));
      tab_clear_row(t, top);
   }
}

static void
tab_scroll_up(struct term_tab *t)
{
   tab_scroll_region_up(t, t->scroll_top, t->scroll_bot, 1);
}

static void
tab_resize_pty(struct term_tab *t, int cols, int rows)
{
   if (cols < 10) cols = 10;
   if (cols > MAX_COLS) cols = MAX_COLS;
   if (rows < 4) rows = 4;
   if (rows > MAX_ROWS) rows = MAX_ROWS;
   t->cols = cols;
   t->rows = rows;
   t->scroll_top = 0;
   t->scroll_bot = rows - 1;
   t->pending_wrap = false;
   if (t->cx >= cols) t->cx = cols - 1;
   if (t->cy >= rows) t->cy = rows - 1;
   if (t->pty_fd >= 0) {
      struct winsize ws = { .ws_row = (unsigned short)rows, .ws_col = (unsigned short)cols };
      ioctl(t->pty_fd, TIOCSWINSZ, &ws);
   }
}

static bool
tab_spawn(struct term_tab *t, int cols, int rows, int idx)
{
   memset(t, 0, sizeof(*t));
   t->pty_fd = -1;
   t->fg = 7;
   t->bg = 0;
   t->cols = cols > 0 ? cols : 38;
   t->rows = rows > 0 ? rows : 26;
   t->scroll_top = 0;
   t->scroll_bot = t->rows - 1;
   t->cursor_visible = true;
   tab_clear_grid(t);
   snprintf(t->title, sizeof(t->title), "bash");

   struct winsize ws = { .ws_row = (unsigned short)t->rows, .ws_col = (unsigned short)t->cols };
   struct termios tio;
   memset(&tio, 0, sizeof(tio));
   tio.c_iflag = ICRNL | IXON | IUTF8;
   tio.c_oflag = OPOST | ONLCR;
   tio.c_cflag = CREAD | CS8 | B38400;
   tio.c_lflag = ISIG | ICANON | ECHO | ECHOE | ECHOK | IEXTEN;
   tio.c_cc[VINTR] = 3;
   tio.c_cc[VQUIT] = 28;
   tio.c_cc[VERASE] = 127;
   tio.c_cc[VKILL] = 21;
   tio.c_cc[VEOF] = 4;
   tio.c_cc[VMIN] = 1;
   tio.c_cc[VTIME] = 0;

   pid_t pid = forkpty(&t->pty_fd, NULL, &tio, &ws);
   if (pid < 0)
      return false;
   if (pid == 0) {
      /* Drop from root to normal user dandelion so root stays locked behind su/sudo! */
      if (getuid() == 0) {
         struct passwd *pw = getpwnam("dandelion");
         if (pw) {
            (void)initgroups(pw->pw_name, pw->pw_gid);
            if (setgid(pw->pw_gid) == 0 && setuid(pw->pw_uid) == 0) {
               setenv("HOME", pw->pw_dir, 1);
               setenv("USER", pw->pw_name, 1);
               setenv("LOGNAME", pw->pw_name, 1);
            }
         }
      }
      setenv("TERM", "xterm-256color", 1);
      setenv("COLORTERM", "truecolor", 1);
      setenv("LANG", "C.UTF-8", 1);
      setenv("PATH", "/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", 1);
      setenv("force_color_prompt", "yes", 1);
      setenv("PS1", "\\[\\033[01;32m\\]\\u@\\h\\[\\033[00m\\]:\\[\\033[01;34m\\]\\w\\[\\033[00m\\]\\$ ", 1);
      const char *home = getenv("HOME");
      if (!home || !home[0]) home = "/home/dandelion";
      if (chdir(home) != 0) { int r = chdir("/"); (void)r; }
      execl("/bin/bash", "bash", "--norc", "-i", (char *)NULL);
      execl("/bin/sh", "sh", "-i", (char *)NULL);
      _exit(127);
   }
   int fl = fcntl(t->pty_fd, F_GETFL, 0);
   fcntl(t->pty_fd, F_SETFL, fl | O_NONBLOCK);
   t->pid = pid;
   t->active = true;
   return true;
}

static void
tab_close(struct term_tab *t)
{
   if (!t->active) return;
   if (t->pty_fd >= 0) { close(t->pty_fd); t->pty_fd = -1; }
   if (t->pid > 0) {
      kill(t->pid, SIGHUP);
      waitpid(t->pid, NULL, WNOHANG);
      t->pid = 0;
   }
   t->active = false;
}

static void
tab_handle_csi(struct term_tab *t, char cmd)
{
   t->csi_buf[t->csi_len] = '\0';
   bool priv = (t->csi_buf[0] == '?');
   const char *p = priv ? t->csi_buf + 1 : t->csi_buf;
   int params[8] = { 0 };
   int np = 0;
   if (*p) {
      while (*p && np < 8) {
         params[np++] = atoi(p);
         while (*p && *p != ';') p++;
         if (*p == ';') p++;
      }
   }

   if (priv) {
      if ((cmd == 'h' || cmd == 'l') && np > 0) {
         if (params[0] == 25) {
            t->cursor_visible = (cmd == 'h');
            return;
         }
         if (params[0] == 1049 || params[0] == 47) {
            bool enter = (cmd == 'h');
            if (enter && !t->alt_screen) {
               memcpy(t->alt_grid, t->grid, sizeof(t->grid));
               t->saved_cx = t->cx; t->saved_cy = t->cy;
               tab_clear_grid(t);
               t->cx = 0; t->cy = 0; t->scroll_off = 0;
               t->scroll_top = 0; t->scroll_bot = t->rows - 1;
               t->alt_screen = true;
            } else if (!enter && t->alt_screen) {
               memcpy(t->grid, t->alt_grid, sizeof(t->grid));
               t->cx = t->saved_cx; t->cy = t->saved_cy;
               t->scroll_top = 0; t->scroll_bot = t->rows - 1;
               t->alt_screen = false;
            }
         }
      }
      return;
   }

   int p0 = (np >= 1 && params[0] > 0) ? params[0] : 1;
   int p1 = (np >= 2 && params[1] > 0) ? params[1] : 1;
   t->pending_wrap = false;

   switch (cmd) {
   case 'A': t->cy = (t->cy - p0 < 0) ? 0 : t->cy - p0; break;
   case 'B': t->cy = (t->cy + p0 >= t->rows) ? t->rows - 1 : t->cy + p0; break;
   case 'C': t->cx = (t->cx + p0 >= t->cols) ? t->cols - 1 : t->cx + p0; break;
   case 'D': t->cx = (t->cx - p0 < 0) ? 0 : t->cx - p0; break;
   case 'G': t->cx = (p0 - 1 < t->cols) ? (p0 - 1) : t->cols - 1; break;
   case 'd': t->cy = (p0 - 1 < t->rows) ? (p0 - 1) : t->rows - 1; break;
   case 'H':
   case 'f':
      t->cy = (p0 - 1 < t->rows) ? (p0 - 1) : t->rows - 1;
      t->cx = (p1 - 1 < t->cols) ? (p1 - 1) : t->cols - 1;
      break;
   case 'r': /* DECSTBM scroll region */
      t->scroll_top = (np >= 1 && params[0] > 0) ? params[0] - 1 : 0;
      t->scroll_bot = (np >= 2 && params[1] > 0) ? params[1] - 1 : t->rows - 1;
      if (t->scroll_top < 0) t->scroll_top = 0;
      if (t->scroll_bot >= t->rows) t->scroll_bot = t->rows - 1;
      if (t->scroll_top >= t->scroll_bot) { t->scroll_top = 0; t->scroll_bot = t->rows - 1; }
      t->cx = 0; t->cy = 0;
      break;
   case 'L': tab_scroll_region_down(t, t->cy, t->scroll_bot, p0); break;
   case 'M': tab_scroll_region_up(t, t->cy, t->scroll_bot, p0); break;
   case 'S': tab_scroll_region_up(t, t->scroll_top, t->scroll_bot, p0); break;
   case 'T': tab_scroll_region_down(t, t->scroll_top, t->scroll_bot, p0); break;
   case 'J': {
      int mode = np > 0 ? params[0] : 0;
      if (mode == 2 || mode == 3) {
         tab_clear_grid(t);
      } else if (mode == 0) {
         for (int c = t->cx; c < t->cols; c++) { t->grid[t->cy][c].ch = ' '; t->grid[t->cy][c].bg = t->bg; }
         for (int r = t->cy + 1; r < t->rows; r++)
            for (int c = 0; c < t->cols; c++) { t->grid[r][c].ch = ' '; t->grid[r][c].bg = t->bg; }
      }
      break;
   }
   case 'K': {
      int mode = np > 0 ? params[0] : 0;
      int c0 = (mode == 0) ? t->cx : 0;
      int c1 = (mode == 1) ? t->cx + 1 : t->cols;
      for (int c = c0; c < c1 && c < t->cols; c++) {
         t->grid[t->cy][c].ch = ' ';
         t->grid[t->cy][c].fg = t->fg;
         t->grid[t->cy][c].bg = t->bg;
         t->grid[t->cy][c].attrs = 0;
      }
      break;
   }
   case 'P': { /* Delete characters */
      for (int c = t->cx; c < t->cols; c++) {
         if (c + p0 < t->cols)
            t->grid[t->cy][c] = t->grid[t->cy][c + p0];
         else {
            t->grid[t->cy][c].ch = ' ';
            t->grid[t->cy][c].fg = t->fg;
            t->grid[t->cy][c].bg = t->bg;
            t->grid[t->cy][c].attrs = 0;
         }
      }
      break;
   }
   case '@': { /* Insert characters */
      for (int c = t->cols - 1; c >= t->cx; c--) {
         if (c - p0 >= t->cx)
            t->grid[t->cy][c] = t->grid[t->cy][c - p0];
         else {
            t->grid[t->cy][c].ch = ' ';
            t->grid[t->cy][c].fg = t->fg;
            t->grid[t->cy][c].bg = t->bg;
            t->grid[t->cy][c].attrs = 0;
         }
      }
      break;
   }
   case 'X': { /* Erase characters */
      for (int c = t->cx; c < t->cx + p0 && c < t->cols; c++) {
         t->grid[t->cy][c].ch = ' ';
         t->grid[t->cy][c].bg = t->bg;
      }
      break;
   }
   case 's': t->saved_cx = t->cx; t->saved_cy = t->cy; break;
   case 'u': t->cx = t->saved_cx; t->cy = t->saved_cy; break;
   case 'm': {
      if (np == 0) { t->fg = 7; t->bg = 0; t->attrs = 0; break; }
      for (int i = 0; i < np; i++) {
         int v = params[i];
         if (v == 0) { t->fg = 7; t->bg = 0; t->attrs = 0; }
         else if (v == 1) t->attrs |= 1;
         else if (v == 7) t->attrs |= 2;
         else if (v == 27) t->attrs &= ~2;
         else if (v == 38 || v == 48) {
            /* Skip 256-color (38;5;N) or truecolor (38;2;R;G;B) sub-params cleanly */
            if (i + 1 < np && params[i + 1] == 5) i += 2;
            else if (i + 1 < np && params[i + 1] == 2) i += 4;
         }
         else if (v >= 30 && v <= 37) t->fg = (uint8_t)(v - 30);
         else if (v == 39) t->fg = 7;
         else if (v >= 40 && v <= 47) t->bg = (uint8_t)(v - 40);
         else if (v == 49) t->bg = 0;
         else if (v >= 90 && v <= 97) t->fg = (uint8_t)(v - 90 + 8);
         else if (v >= 100 && v <= 107) t->bg = (uint8_t)(v - 100 + 8);
      }
      break;
   }
   default:
      break;
   }
}

static void
tab_finish_osc(struct term_tab *t)
{
   t->osc_buf[t->osc_len] = '\0';
   if ((strncmp(t->osc_buf, "0;", 2) == 0 || strncmp(t->osc_buf, "2;", 2) == 0) && t->osc_len > 2) {
      const char *s = t->osc_buf + 2;
      /* Prefer the short path after ':' if present (e.g. "user@host: ~/dir" -> "~/dir") */
      const char *colon = strchr(s, ':');
      if (colon && colon[1]) {
         s = colon + 1;
         while (*s == ' ') s++;
      }
      if (*s)
         snprintf(t->title, sizeof(t->title), "%.14s", s);
   }
   t->osc_len = 0;
}

static void
tab_feed_byte(struct term_tab *t, uint8_t ch)
{
   if (t->esc_state == 1) {
      if (ch == '[') { t->esc_state = 2; t->csi_len = 0; return; }
      if (ch == ']') { t->esc_state = 3; t->osc_len = 0; return; }
      if (ch == '(' || ch == ')' || ch == '*' || ch == '+') { t->esc_state = 4; return; }
      if (ch == 'M') { /* Reverse Index */
         if (t->cy == t->scroll_top)
            tab_scroll_region_down(t, t->scroll_top, t->scroll_bot, 1);
         else if (t->cy > 0)
            t->cy--;
      }
      t->esc_state = 0;
      return;
   }
   if (t->esc_state == 2) {
      if (ch >= 0x40 && ch <= 0x7e) {
         tab_handle_csi(t, (char)ch);
         t->esc_state = 0;
      } else if (t->csi_len < (int)sizeof(t->csi_buf) - 1) {
         t->csi_buf[t->csi_len++] = (char)ch;
      }
      return;
   }
   if (t->esc_state == 3) {
      if (ch == '\a') { tab_finish_osc(t); t->esc_state = 0; return; }
      if (ch == 0x1b) { tab_finish_osc(t); t->esc_state = 5; return; }
      if (t->osc_len < (int)sizeof(t->osc_buf) - 1)
         t->osc_buf[t->osc_len++] = (char)ch;
      return;
   }
   if (t->esc_state == 4) { t->esc_state = 0; return; }
   if (t->esc_state == 5) { t->esc_state = 0; return; }

   /* Ignore UTF-8 continuation bytes; map leading multi-byte cleanly to '?' */
   if (ch >= 0x80 && ch < 0xc0) return;
   if (ch >= 0xc0) ch = '?';

   if (ch == 0x1b) { t->esc_state = 1; return; }
   if (ch == '\r') { t->cx = 0; t->pending_wrap = false; return; }
   if (ch == '\n') {
      t->pending_wrap = false;
      if (t->cy == t->scroll_bot) {
         tab_scroll_up(t);
      } else if (t->cy < t->rows - 1) {
         t->cy++;
      }
      return;
   }
   if (ch == '\b' || ch == 0x7f) {
      t->pending_wrap = false;
      if (t->cx > 0) t->cx--;
      return;
   }
   if (ch == '\t') {
      t->pending_wrap = false;
      int next = (t->cx + 8) & ~7;
      t->cx = (next < t->cols) ? next : t->cols - 1;
      return;
   }
   if (ch >= 32 && ch < 127) {
      if (t->pending_wrap) {
         t->cx = 0;
         t->pending_wrap = false;
         if (t->cy == t->scroll_bot)
            tab_scroll_up(t);
         else if (t->cy < t->rows - 1)
            t->cy++;
      }
      struct term_cell *c = &t->grid[t->cy][t->cx];
      c->ch = ch;
      c->fg = (t->attrs & 1) && t->fg < 8 ? (uint8_t)(t->fg + 8) : t->fg;
      c->bg = t->bg;
      c->attrs = t->attrs;
      if (t->cx + 1 >= t->cols)
         t->pending_wrap = true;
      else
         t->cx++;
   }
}

static void
app_ensure_non_empty(struct app_state *st)
{
   for (int i = 0; i < MAX_TABS; i++) {
      if (st->tabs[i].active) {
         if (!st->tabs[st->cur_tab].active)
            st->cur_tab = i;
         return;
      }
   }
   /* Never empty: auto-spawn default shell tab */
   int cols = (st->width - PAD_X * 2) / CELL_W;
   int rows = (st->height - TAB_BAR_H - PAD_Y) / CELL_H;
   tab_spawn(&st->tabs[0], cols, rows, 0);
   st->cur_tab = 0;
   st->dirty = true;
}

/* =========================================================================
 * GLES 3.0 Renderer (Batched Quads + 8x16 Font Atlas)
 * ========================================================================= */
static GLuint
make_prog(const char *vs_s, const char *fs_s)
{
   GLuint vs = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(vs, 1, &vs_s, NULL); glCompileShader(vs);
   GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(fs, 1, &fs_s, NULL); glCompileShader(fs);
   GLuint p = glCreateProgram();
   glAttachShader(p, vs); glAttachShader(p, fs); glLinkProgram(p);
   glDeleteShader(vs); glDeleteShader(fs);
   return p;
}

static void
init_gl_resources(struct app_state *st)
{
   const char *vs_s =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "layout(location=1) in vec2 a_uv;\n"
      "layout(location=2) in vec4 a_col;\n"
      "out vec2 v_uv; out vec4 v_col;\n"
      "void main(){ gl_Position=vec4(a_pos,0.0,1.0); v_uv=a_uv; v_col=a_col; }\n";
   const char *fs_solid =
      "#version 300 es\n"
      "precision mediump float; in vec4 v_col; out vec4 o;\n"
      "void main(){ o=v_col; }\n";
   const char *fs_rrect =
      "#version 300 es\n"
      "precision mediump float; in vec2 v_uv; in vec4 v_col; out vec4 o;\n"
      "void main(){\n"
      "  vec2 p = abs(v_uv - 0.5) * 2.0;\n"
      "  float r = 0.36;\n"
      "  vec2 q = p - vec2(1.0 - r * 0.5, 1.0 - r);\n"
      "  float d = length(max(q, 0.0)) - r * 0.5;\n"
      "  float a = smoothstep(0.06, -0.06, d);\n"
      "  if (a < 0.01) discard;\n"
      "  o = vec4(v_col.rgb, v_col.a * a);\n"
      "}\n";
   const char *fs_glyph =
      "#version 300 es\n"
      "precision mediump float; uniform sampler2D u_atlas; in vec2 v_uv; in vec4 v_col; out vec4 o;\n"
      "void main(){ float a=texture(u_atlas, v_uv).r; o=vec4(v_col.rgb, v_col.a * a); }\n";

   st->prog_solid = make_prog(vs_s, fs_solid);
   st->prog_rrect = make_prog(vs_s, fs_rrect);
   st->prog_glyph = make_prog(vs_s, fs_glyph);

   /* Upload anti-aliased 30px NotoSansMono R8 glyph atlas */
   glGenTextures(1, &st->atlas_tex);
   glBindTexture(GL_TEXTURE_2D, st->atlas_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_TERM_FONT_ATLAS_W, SILEX_TERM_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_term_font_atlas);

   /* Upload Inter Medium UI font for crisp GNOME/Ubuntu headerbar tabs */
   glGenTextures(1, &st->ui_font_tex);
   glBindTexture(GL_TEXTURE_2D, st->ui_font_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_UI_FONT_ATLAS_W, SILEX_UI_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_ui_font_atlas);

   /* Upload SF/GNOME anti-aliased vector icon atlas */
   glGenTextures(1, &st->icon_tex);
   glBindTexture(GL_TEXTURE_2D, st->icon_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_ICON_ATLAS_W, SILEX_ICON_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_icon_atlas);

   glGenBuffers(1, &st->vbo);
   glGenBuffers(1, &st->vbo_rrect);
   glGenBuffers(1, &st->vbo_glyph);
   glGenBuffers(1, &st->vbo_ui_text);
   glGenBuffers(1, &st->vbo_icon);
   st->verts = malloc(sizeof(struct glyph_vtx) * MAX_BATCH_VERTS);
}

static void
push_quad(struct glyph_vtx *buf, int *n, int W, int H,
          float x, float y, float w, float h,
          float u0, float v0, float u1, float v1,
          float r, float g, float b, float a)
{
   if (*n + 6 > MAX_BATCH_VERTS) return;
   float x0 = (x / (float)W) * 2.0f - 1.0f;
   float x1 = ((x + w) / (float)W) * 2.0f - 1.0f;
   float y0 = 1.0f - (y / (float)H) * 2.0f;
   float y1 = 1.0f - ((y + h) / (float)H) * 2.0f;
   struct glyph_vtx *v = buf + *n;
   v[0] = (struct glyph_vtx){x0,y0, u0,v0, r,g,b,a};
   v[1] = (struct glyph_vtx){x1,y0, u1,v0, r,g,b,a};
   v[2] = (struct glyph_vtx){x0,y1, u0,v1, r,g,b,a};
   v[3] = (struct glyph_vtx){x1,y0, u1,v0, r,g,b,a};
   v[4] = (struct glyph_vtx){x1,y1, u1,v1, r,g,b,a};
   v[5] = (struct glyph_vtx){x0,y1, u0,v1, r,g,b,a};
   *n += 6;
}

static void
push_glyph(struct glyph_vtx *buf, int *n, int W, int H, float x, float y,
           int ch, float r, float g, float b)
{
   if (ch <= 32 || ch > 126) return;
   const struct silex_term_font_glyph *glp = &silex_term_font_glyphs[ch - 32];
   if (glp->w == 0 || glp->h == 0) return;
   float u0 = (float)glp->x / (float)SILEX_TERM_FONT_ATLAS_W;
   float v0 = (float)glp->y / (float)SILEX_TERM_FONT_ATLAS_H;
   float u1 = (float)(glp->x + glp->w) / (float)SILEX_TERM_FONT_ATLAS_W;
   float v1 = (float)(glp->y + glp->h) / (float)SILEX_TERM_FONT_ATLAS_H;
   push_quad(buf, n, W, H, x + (float)glp->xoff, y + (float)glp->yoff + 2.0f,
             (float)glp->w, (float)glp->h, u0, v0, u1, v1, r, g, b, 1.0f);
}

static void
push_ui_text(struct glyph_vtx *buf, int *n, int W, int H, float x, float y, float px_h,
             const char *str, float r, float g, float b)
{
   float sc = px_h / (float)SILEX_UI_FONT_PX_SIZE;
   float pen_x = x;
   for (; *str; str++) {
      uint8_t c = (uint8_t)*str;
      if (c < 32 || c > 126) c = '?';
      const struct silex_ui_font_glyph *glp = &silex_ui_font_glyphs[c - 32];
      if (glp->w > 0 && glp->h > 0) {
         float u0 = (float)glp->x / (float)SILEX_UI_FONT_ATLAS_W;
         float v0 = (float)glp->y / (float)SILEX_UI_FONT_ATLAS_H;
         float u1 = (float)(glp->x + glp->w) / (float)SILEX_UI_FONT_ATLAS_W;
         float v1 = (float)(glp->y + glp->h) / (float)SILEX_UI_FONT_ATLAS_H;
         push_quad(buf, n, W, H, pen_x + (float)glp->xoff * sc, y + (float)glp->yoff * sc,
                   (float)glp->w * sc, (float)glp->h * sc, u0, v0, u1, v1, r, g, b, 1.0f);
      }
      pen_x += glp->adv * sc;
   }
}

static void
push_icon(struct glyph_vtx *buf, int *n, int W, int H, int icon_id, float cx, float cy, float sz,
          float r, float g, float b, float a)
{
   int gx = (icon_id % SILEX_ICON_COLS) * SILEX_ICON_SZ;
   int gy = (icon_id / SILEX_ICON_COLS) * SILEX_ICON_SZ;
   float u0 = (float)gx / (float)SILEX_ICON_ATLAS_W;
   float v0 = (float)gy / (float)SILEX_ICON_ATLAS_H;
   float u1 = (float)(gx + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_W;
   float v1 = (float)(gy + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_H;
   push_quad(buf, n, W, H, cx - sz * 0.5f, cy - sz * 0.5f, sz, sz, u0, v0, u1, v1, r, g, b, a);
}

static const struct term_cell *
tab_view_row(const struct term_tab *t, int r)
{
   if (t->alt_screen || t->scroll_off <= 0)
      return t->grid[r];
   int off = t->scroll_off;
   if (off > t->sb_count) off = t->sb_count;
   int idx = r - off;
   if (idx >= 0)
      return t->grid[idx];
   /* Fetch from scrollback ring buffer */
   int sb_idx = (t->sb_head + idx + SB_LINES * 2) % SB_LINES;
   return t->sb[sb_idx];
}

static void
render_terminal(struct app_state *st)
{
   int W = st->width, H = st->height;
   struct term_tab *t = &st->tabs[st->cur_tab];
   if (!t->active) return;

   glViewport(0, 0, W, H);
   /* Authentic Ubuntu Aubergine #300A24 background */
   glClearColor(g_pal[0][0], g_pal[0][1], g_pal[0][2], 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   /* Pass 1a: Solid backgrounds (Ubuntu Yaru dark headerbar + cell backgrounds + cursor + scrollbar) */
   int nv = 0;
   push_quad(st->verts, &nv, W, H, 0, 0, (float)W, TAB_BAR_H, 0,0,0,0, 0.133f, 0.133f, 0.149f, 1.0f);
   push_quad(st->verts, &nv, W, H, 0, TAB_BAR_H - 1, (float)W, 1, 0,0,0,0, 0.24f, 0.24f, 0.27f, 1.0f);

   /* Non-default cell backgrounds + Ubuntu cursor block */
   for (int r = 0; r < t->rows; r++) {
      const struct term_cell *row = tab_view_row(t, r);
      for (int c = 0; c < t->cols; c++) {
         const struct term_cell *cell = &row[c];
         uint8_t bg = (cell->attrs & 2) ? cell->fg : cell->bg;
         bool is_cur = (t->scroll_off == 0 && t->cursor_visible && r == t->cy && c == t->cx);
         if (bg != 0 || is_cur) {
            float cr = is_cur ? 0.933f : g_pal[bg & 15][0];
            float cg = is_cur ? 0.933f : g_pal[bg & 15][1];
            float cb = is_cur ? 0.925f : g_pal[bg & 15][2];
            push_quad(st->verts, &nv, W, H,
                      (float)(PAD_X + c * CELL_W), (float)(TAB_BAR_H + PAD_Y + r * CELL_H),
                      CELL_W, CELL_H, 0,0,0,0, cr, cg, cb, 1.0f);
         }
      }
   }

   /* Right-edge scrollbar thumb when scrolled up in history */
   if (!t->alt_screen && t->sb_count > 0 && t->scroll_off > 0) {
      float body_h = (float)(H - TAB_BAR_H - 16);
      float thumb_h = body_h * ((float)t->rows / (float)(t->rows + t->sb_count));
      if (thumb_h < 48.0f) thumb_h = 48.0f;
      float frac = 1.0f - ((float)t->scroll_off / (float)t->sb_count);
      float ty = (float)(TAB_BAR_H + 8) + frac * (body_h - thumb_h);
      push_quad(st->verts, &nv, W, H, (float)(W - 8), ty, 5.0f, thumb_h,
                0,0,0,0, 0.914f, 0.329f, 0.125f, 0.85f);
   }

   float plus_cy = (float)TAB_BAR_H * 0.5f;

   glDisable(GL_BLEND);
   glUseProgram(st->prog_solid);
   glBindBuffer(GL_ARRAY_BUFFER, st->vbo);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * (int)sizeof(struct glyph_vtx)), st->verts, GL_STREAM_DRAW);
   glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)0);
   glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)8);
   glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)16);
   glDrawArrays(GL_TRIANGLES, 0, nv);

   /* Pass 1b: Browser-Style Rounded Tabs, Circular Close Badge, Keyboard & '+' Buttons */
   nv = 0;
   float max_tab_x = (float)(W - 142);
   for (int i = 0; i < MAX_TABS; i++) {
      if (!st->tabs[i].active) continue;
      bool sel = (i == st->cur_tab);
      float tw = sel ? 196.0f : 128.0f;
      float tx = st->tabs[i].anim_x;
      if (tx + tw > max_tab_x) continue;
      if (sel) {
         /* Connected browser-tab shape: Ubuntu Aubergine body + Ubuntu Orange top accent */
         push_quad(st->verts, &nv, W, H, tx, 10, tw, TAB_BAR_H - 10, 0,0,1,1,
                   g_pal[0][0], g_pal[0][1], g_pal[0][2], 1.0f);
         push_quad(st->verts, &nv, W, H, tx + 14, 10, tw - 28, 3.5f, 0,0,1,1,
                   0.914f, 0.329f, 0.125f, 1.0f);
         /* Subtle circular close-button pill on right of active tab */
         push_quad(st->verts, &nv, W, H, tx + tw - 40, 21, 30, 30, 0,0,1,1,
                   1.0f, 1.0f, 1.0f, 0.14f);
      } else {
         push_quad(st->verts, &nv, W, H, tx, 14, tw, TAB_BAR_H - 22, 0,0,1,1,
                   0.18f, 0.18f, 0.21f, 1.0f);
      }
   }
   /* Rounded Keyboard Toggle button (left of '+') */
   push_quad(st->verts, &nv, W, H, (float)(W - 126), 12, 52, TAB_BAR_H - 24, 0,0,1,1,
             0.22f, 0.22f, 0.26f, 1.0f);
   /* Rounded Yaru '+' button on right */
   push_quad(st->verts, &nv, W, H, (float)(W - 64), 12, 52, TAB_BAR_H - 24, 0,0,1,1,
             0.22f, 0.22f, 0.26f, 1.0f);
   /* Crisp vector '+' cross arms inside '+' button */
   float plus_cx2 = (float)(W - 38);
   push_quad(st->verts, &nv, W, H, plus_cx2 - 11.0f, plus_cy - 1.5f, 22.0f, 3.0f, 0,0,1,1, 0.95f, 0.95f, 0.97f, 1.0f);
   push_quad(st->verts, &nv, W, H, plus_cx2 - 1.5f, plus_cy - 11.0f, 3.0f, 22.0f, 0,0,1,1, 0.95f, 0.95f, 0.97f, 1.0f);

   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glUseProgram(st->prog_rrect);
   glBindBuffer(GL_ARRAY_BUFFER, st->vbo_rrect);
   glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * (int)sizeof(struct glyph_vtx)), st->verts, GL_STREAM_DRAW);
   glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)0);
   glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)8);
   glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)16);
   glDrawArrays(GL_TRIANGLES, 0, nv);

   /* Pass 2a: Vector Icons on Tabs + Keyboard Toggle Button */
   nv = 0;
   for (int i = 0; i < MAX_TABS; i++) {
      if (!st->tabs[i].active) continue;
      bool sel = (i == st->cur_tab);
      float tw = sel ? 196.0f : 128.0f;
      float tx = st->tabs[i].anim_x;
      if (tx + tw > max_tab_x) continue;
      push_icon(st->verts, &nv, W, H, ICON_TERMINAL, tx + 22.0f, (float)TAB_BAR_H * 0.5f + 2.0f, 22.0f,
                sel ? 0.914f : 0.65f, sel ? 0.329f : 0.65f, sel ? 0.125f : 0.70f, 1.0f);
      if (sel) {
         push_icon(st->verts, &nv, W, H, ICON_CLOSE, tx + tw - 25.0f, (float)TAB_BAR_H * 0.5f + 2.0f, 18.0f,
                   0.94f, 0.94f, 0.96f, 0.95f);
      }
   }
   /* Keyboard toggle icon on top-right headerbar */
   push_icon(st->verts, &nv, W, H, ICON_KEYBOARD, (float)(W - 100), (float)TAB_BAR_H * 0.5f, 30.0f,
             0.94f, 0.95f, 0.98f, 0.96f);
   if (nv > 0) {
      glUseProgram(st->prog_glyph);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, st->icon_tex);
      glUniform1i(glGetUniformLocation(st->prog_glyph, "u_atlas"), 0);
      glBindBuffer(GL_ARRAY_BUFFER, st->vbo_icon);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * (int)sizeof(struct glyph_vtx)), st->verts, GL_STREAM_DRAW);
      glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)0);
      glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)8);
      glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)16);
      glDrawArrays(GL_TRIANGLES, 0, nv);
   }

   /* Pass 2b: Crisp Inter Medium Tab Titles */
   nv = 0;
   for (int i = 0; i < MAX_TABS; i++) {
      if (!st->tabs[i].active) continue;
      bool sel = (i == st->cur_tab);
      float tw = sel ? 196.0f : 128.0f;
      float tx = st->tabs[i].anim_x;
      if (tx + tw > max_tab_x) continue;
      char lbl[20];
      snprintf(lbl, sizeof(lbl), sel ? "%.9s" : "%.6s", st->tabs[i].title);
      push_ui_text(st->verts, &nv, W, H, tx + 40.0f, 24.0f, 26.0f, lbl,
                   sel ? 0.97f : 0.72f, sel ? 0.97f : 0.72f, sel ? 0.98f : 0.76f);
   }
   if (nv > 0) {
      glUseProgram(st->prog_glyph);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, st->ui_font_tex);
      glUniform1i(glGetUniformLocation(st->prog_glyph, "u_atlas"), 0);
      glBindBuffer(GL_ARRAY_BUFFER, st->vbo_ui_text);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * (int)sizeof(struct glyph_vtx)), st->verts, GL_STREAM_DRAW);
      glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)0);
      glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)8);
      glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)16);
      glDrawArrays(GL_TRIANGLES, 0, nv);
   }

   /* Pass 2c: Terminal Monospace Grid Glyphs */
   nv = 0;
   for (int r = 0; r < t->rows; r++) {
      const struct term_cell *row = tab_view_row(t, r);
      for (int c = 0; c < t->cols; c++) {
         const struct term_cell *cell = &row[c];
         if (cell->ch <= 32 || cell->ch > 126) continue;
         uint8_t fg = (cell->attrs & 2) ? cell->bg : cell->fg;
         bool is_cur = (t->scroll_off == 0 && t->cursor_visible && r == t->cy && c == t->cx);
         float cr = is_cur ? g_pal[0][0] : g_pal[fg & 15][0];
         float cg = is_cur ? g_pal[0][1] : g_pal[fg & 15][1];
         float cb = is_cur ? g_pal[0][2] : g_pal[fg & 15][2];
         push_glyph(st->verts, &nv, W, H,
                    (float)(PAD_X + c * CELL_W), (float)(TAB_BAR_H + PAD_Y + r * CELL_H),
                    cell->ch, cr, cg, cb);
      }
   }

   if (nv > 0) {
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
      glUseProgram(st->prog_glyph);
      glActiveTexture(GL_TEXTURE0);
      glBindTexture(GL_TEXTURE_2D, st->atlas_tex);
      glUniform1i(glGetUniformLocation(st->prog_glyph, "u_atlas"), 0);
      glBindBuffer(GL_ARRAY_BUFFER, st->vbo_glyph);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(nv * (int)sizeof(struct glyph_vtx)), st->verts, GL_STREAM_DRAW);
      glEnableVertexAttribArray(0); glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)0);
      glEnableVertexAttribArray(1); glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)8);
      glEnableVertexAttribArray(2); glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void*)16);
      glDrawArrays(GL_TRIANGLES, 0, nv);
   }

   eglSwapBuffers(st->egl_dpy, st->egl_surf);
   st->dirty = false;
}

/* =========================================================================
 * Wayland Input Callbacks (wl_keyboard + wl_touch on tab bar)
 * ========================================================================= */
static void
kbd_keymap(void *d, struct wl_keyboard *k, uint32_t fmt, int fd, uint32_t sz)
{
   (void)k;
   struct app_state *st = d;
   if (fmt != WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1) { close(fd); return; }
   char *map = mmap(NULL, sz, PROT_READ, MAP_PRIVATE, fd, 0);
   close(fd);
   if (map == MAP_FAILED) return;
   if (st->xkb_state) xkb_state_unref(st->xkb_state);
   if (st->xkb_keymap) xkb_keymap_unref(st->xkb_keymap);
   st->xkb_keymap = xkb_keymap_new_from_string(st->xkb_ctx, map, XKB_KEYMAP_FORMAT_TEXT_V1, 0);
   munmap(map, sz);
   if (st->xkb_keymap)
      st->xkb_state = xkb_state_new(st->xkb_keymap);
}

static void kbd_enter(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf, struct wl_array *keys)
{ (void)d;(void)k;(void)s;(void)sf;(void)keys; }
static void kbd_leave(void *d, struct wl_keyboard *k, uint32_t s, struct wl_surface *sf)
{ (void)d;(void)k;(void)s;(void)sf; }
static void kbd_repeat(void *d, struct wl_keyboard *k, int32_t r, int32_t dl)
{ (void)d;(void)k;(void)r;(void)dl; }

static void
kbd_mods(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t dep, uint32_t lat, uint32_t lck, uint32_t grp)
{
   (void)k; (void)ser;
   struct app_state *st = d;
   if (st->xkb_state)
      xkb_state_update_mask(st->xkb_state, dep, lat, lck, 0, 0, grp);
}

static void
kbd_key(void *d, struct wl_keyboard *k, uint32_t ser, uint32_t time_ms, uint32_t key, uint32_t state)
{
   (void)k; (void)ser; (void)time_ms;
   struct app_state *st = d;
   if (state != WL_KEYBOARD_KEY_STATE_PRESSED || !st->xkb_state)
      return;
   struct term_tab *t = &st->tabs[st->cur_tab];
   if (!t->active || t->pty_fd < 0)
      return;
   if (t->scroll_off > 0) {
      t->scroll_off = 0;
      st->dirty = true;
   }

   xkb_keysym_t sym = xkb_state_key_get_one_sym(st->xkb_state, key + 8);
   bool ctrl = xkb_state_mod_name_is_active(st->xkb_state, XKB_MOD_NAME_CTRL, XKB_STATE_MODS_EFFECTIVE) > 0;
   bool alt  = xkb_state_mod_name_is_active(st->xkb_state, XKB_MOD_NAME_ALT,  XKB_STATE_MODS_EFFECTIVE) > 0;

   const char *seq = NULL;
   switch (sym) {
   case XKB_KEY_Return:    seq = "\r"; break;
   case XKB_KEY_BackSpace: seq = "\x7f"; break;
   case XKB_KEY_Tab:       seq = "\t"; break;
   case XKB_KEY_Escape:    seq = "\x1b"; break;
   case XKB_KEY_Up:        seq = "\x1b[A"; break;
   case XKB_KEY_Down:      seq = "\x1b[B"; break;
   case XKB_KEY_Right:     seq = "\x1b[C"; break;
   case XKB_KEY_Left:      seq = "\x1b[D"; break;
   case XKB_KEY_Home:      seq = "\x1b[H"; break;
   case XKB_KEY_End:       seq = "\x1b[F"; break;
   case XKB_KEY_Page_Up:   seq = "\x1b[5~"; break;
   case XKB_KEY_Page_Down: seq = "\x1b[6~"; break;
   case XKB_KEY_Delete:    seq = "\x1b[3~"; break;
   case XKB_KEY_Insert:    seq = "\x1b[2~"; break;
   case XKB_KEY_F1:        seq = "\x1bOP"; break;
   case XKB_KEY_F2:        seq = "\x1bOQ"; break;
   case XKB_KEY_F3:        seq = "\x1bOR"; break;
   case XKB_KEY_F4:        seq = "\x1bOS"; break;
   case XKB_KEY_F5:        seq = "\x1b[15~"; break;
   case XKB_KEY_F6:        seq = "\x1b[17~"; break;
   case XKB_KEY_F7:        seq = "\x1b[18~"; break;
   case XKB_KEY_F8:        seq = "\x1b[19~"; break;
   case XKB_KEY_F9:        seq = "\x1b[20~"; break;
   case XKB_KEY_F10:       seq = "\x1b[21~"; break;
   case XKB_KEY_F11:       seq = "\x1b[23~"; break;
   case XKB_KEY_F12:       seq = "\x1b[24~"; break;
   default: break;
   }
   if (seq) {
      ssize_t wr = write(t->pty_fd, seq, strlen(seq));
      (void)wr;
      return;
   }

   char utf8[16] = { 0 };
   int n = xkb_state_key_get_utf8(st->xkb_state, key + 8, utf8, sizeof(utf8));
   if (n > 0) {
      ssize_t wr;
      if (ctrl && n == 1 && ((utf8[0] >= 'a' && utf8[0] <= 'z') || (utf8[0] >= 'A' && utf8[0] <= 'Z'))) {
         char c = (char)(utf8[0] & 0x1f);
         wr = write(t->pty_fd, &c, 1);
      } else if (alt && n == 1) {
         char buf[2] = { 0x1b, utf8[0] };
         wr = write(t->pty_fd, buf, 2);
      } else {
         wr = write(t->pty_fd, utf8, (size_t)n);
      }
      (void)wr;
   }
}

static const struct wl_keyboard_listener g_kbd_listener = {
   .keymap = kbd_keymap, .enter = kbd_enter, .leave = kbd_leave,
   .key = kbd_key, .modifiers = kbd_mods, .repeat_info = kbd_repeat,
};

static void
touch_down(void *d, struct wl_touch *tc, uint32_t ser, uint32_t tm,
           struct wl_surface *sf, int32_t id, wl_fixed_t fx, wl_fixed_t fy)
{
   (void)tc; (void)ser; (void)tm; (void)sf;
   struct app_state *st = d;
   double x = wl_fixed_to_double(fx);
   double y = wl_fixed_to_double(fy);
   if (y >= TAB_BAR_H) {
      /* Body touch: vertical scrollback drag */
      st->scrolling = true;
      st->scroll_touch_id = id;
      st->scroll_last_y = y;
      st->scroll_accum = 0.0;
      return;
   }

   /* '+' button on far right: spawn new tab */
   if (x >= st->width - 70) {
      for (int i = 0; i < MAX_TABS; i++) {
         if (!st->tabs[i].active) {
            tab_spawn(&st->tabs[i], (st->width - PAD_X * 2) / CELL_W,
                      (st->height - TAB_BAR_H - PAD_Y) / CELL_H, i);
            st->cur_tab = i;
            st->dirty = true;
            break;
         }
      }
      return;
   }

   /* Keyboard toggle button (left of '+') */
   if (x >= st->width - 134 && x < st->width - 70) {
      term_toggle_keyboard(st);
      return;
   }

   /* Browser-style tab hit test */
   for (int i = 0; i < MAX_TABS; i++) {
      if (!st->tabs[i].active) continue;
      bool sel = (i == st->cur_tab);
      float tw = sel ? 196.0f : 128.0f;
      float tx = st->tabs[i].anim_x;
      if (x >= tx && x < tx + tw) {
         if (sel && x >= tx + tw - 48.0f) {
            tab_close(&st->tabs[i]);
            /* Compact subsequent tabs left while preserving anim_x so they glide smoothly! */
            for (int j = i; j < MAX_TABS - 1; j++)
               st->tabs[j] = st->tabs[j + 1];
            st->tabs[MAX_TABS - 1].active = false;
            st->tabs[MAX_TABS - 1].pty_fd = -1;
            if (st->cur_tab >= MAX_TABS || !st->tabs[st->cur_tab].active) {
               st->cur_tab = (i > 0 && st->tabs[i - 1].active) ? i - 1 : 0;
            }
            app_ensure_non_empty(st);
         } else {
            st->cur_tab = i;
         }
         st->dirty = true;
         return;
      }
   }
}

static void
touch_motion(void *d, struct wl_touch *tc, uint32_t tm, int32_t id, wl_fixed_t fx, wl_fixed_t fy)
{
   (void)tc; (void)tm; (void)fx;
   struct app_state *st = d;
   if (!st->scrolling || id != st->scroll_touch_id) return;
   struct term_tab *t = &st->tabs[st->cur_tab];
   if (!t->active || t->alt_screen || t->sb_count == 0) return;

   double y = wl_fixed_to_double(fy);
   st->scroll_accum += (y - st->scroll_last_y);
   st->scroll_last_y = y;

   int lines = (int)(st->scroll_accum / (double)CELL_H);
   if (lines != 0) {
      st->scroll_accum -= (double)lines * (double)CELL_H;
      t->scroll_off += lines; /* drag down -> scroll up into history */
      if (t->scroll_off < 0) t->scroll_off = 0;
      if (t->scroll_off > t->sb_count) t->scroll_off = t->sb_count;
      st->dirty = true;
   }
}

static void
touch_up(void *d, struct wl_touch *tc, uint32_t s, uint32_t tm, int32_t id)
{
   (void)tc; (void)s; (void)tm;
   struct app_state *st = d;
   if (st->scrolling && id == st->scroll_touch_id)
      st->scrolling = false;
}

static void touch_noop0(void *d, struct wl_touch *t) { (void)d;(void)t; }
static void touch_cancel(void *d, struct wl_touch *t) { (void)t; ((struct app_state *)d)->scrolling = false; }
static const struct wl_touch_listener g_touch_listener = {
   .down = touch_down, .up = touch_up, .motion = touch_motion,
   .frame = touch_noop0, .cancel = touch_cancel,
};

static void
seat_caps(void *d, struct wl_seat *seat, uint32_t caps)
{
   struct app_state *st = d;
   if ((caps & WL_SEAT_CAPABILITY_KEYBOARD) && !st->keyboard) {
      st->keyboard = wl_seat_get_keyboard(seat);
      wl_keyboard_add_listener(st->keyboard, &g_kbd_listener, st);
   }
   if ((caps & WL_SEAT_CAPABILITY_TOUCH) && !st->touch) {
      st->touch = wl_seat_get_touch(seat);
      wl_touch_add_listener(st->touch, &g_touch_listener, st);
   }
}
static void seat_name(void *d, struct wl_seat *s, const char *n) { (void)d;(void)s;(void)n; }
static const struct wl_seat_listener g_seat_listener = { .capabilities = seat_caps, .name = seat_name };

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t ser) { (void)d; xdg_wm_base_pong(wm, ser); }
static const struct xdg_wm_base_listener g_wm_listener = { .ping = wm_ping };

static void
toplevel_cfg(void *d, struct xdg_toplevel *tl, int32_t w, int32_t h, struct wl_array *states)
{
   (void)tl; (void)states;
   struct app_state *st = d;
   if (w > 0 && h > 0 && (w != st->width || h != st->height)) {
      st->width = w;
      st->height = h;
      if (st->egl_win)
         wl_egl_window_resize(st->egl_win, w, h, 0, 0);
      int cols = (w - PAD_X * 2) / CELL_W;
      int rows = (h - TAB_BAR_H - PAD_Y) / CELL_H;
      for (int i = 0; i < MAX_TABS; i++)
         if (st->tabs[i].active)
            tab_resize_pty(&st->tabs[i], cols, rows);
      st->dirty = true;
   }
}
static void toplevel_close(void *d, struct xdg_toplevel *tl) { (void)tl; ((struct app_state*)d)->running = false; }
static const struct xdg_toplevel_listener g_tl_listener = { .configure = toplevel_cfg, .close = toplevel_close };

static void
xdg_surf_cfg(void *d, struct xdg_surface *xs, uint32_t ser)
{
   struct app_state *st = d;
   xdg_surface_ack_configure(xs, ser);
   st->configured = true;
   st->dirty = true;
}
static const struct xdg_surface_listener g_xs_listener = { .configure = xdg_surf_cfg };

static void
reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver)
{
   (void)ver;
   struct app_state *st = d;
   if (strcmp(iface, wl_compositor_interface.name) == 0)
      st->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
   else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
      st->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
      xdg_wm_base_add_listener(st->wm_base, &g_wm_listener, st);
   } else if (strcmp(iface, wl_seat_interface.name) == 0) {
      st->seat = wl_registry_bind(reg, name, &wl_seat_interface, 5);
      wl_seat_add_listener(st->seat, &g_seat_listener, st);
   }
}
static void reg_rem(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener g_reg_listener = { .global = reg_global, .global_remove = reg_rem };

int
main(void)
{
   struct app_state st = { .width = 720, .height = 1004, .running = true, .dirty = true, .vkbd_fd = -1 };
   st.xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);

   st.display = wl_display_connect(NULL);
   if (!st.display) { fprintf(stderr, "[silex-term] wl_display_connect failed\n"); return 1; }
   struct wl_registry *reg = wl_display_get_registry(st.display);
   wl_registry_add_listener(reg, &g_reg_listener, &st);
   wl_display_roundtrip(st.display);

   st.surface = wl_compositor_create_surface(st.compositor);
   st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
   xdg_surface_add_listener(st.xdg_surface, &g_xs_listener, &st);
   st.xdg_toplevel = xdg_surface_get_toplevel(st.xdg_surface);
   xdg_toplevel_add_listener(st.xdg_toplevel, &g_tl_listener, &st);
   xdg_toplevel_set_app_id(st.xdg_toplevel, "silex.terminal");
   xdg_toplevel_set_title(st.xdg_toplevel, "Silex Terminal");
   wl_surface_commit(st.surface);

   while (!st.configured && wl_display_dispatch(st.display) >= 0) {}

   st.egl_dpy = eglGetDisplay((EGLNativeDisplayType)st.display);
   eglInitialize(st.egl_dpy, NULL, NULL);
   eglBindAPI(EGL_OPENGL_ES_API);
   EGLint ca[] = { EGL_SURFACE_TYPE, EGL_WINDOW_BIT, EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
                   EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
                   EGL_BUFFER_SIZE, 32, EGL_NONE };
   EGLConfig cfgs[16]; EGLint nc = 0;
   eglChooseConfig(st.egl_dpy, ca, cfgs, 16, &nc);
   EGLConfig cfg = cfgs[0];
   for (EGLint i = 0; i < nc; i++) {
      EGLint r = 0, g = 0, b = 0, a = 0;
      eglGetConfigAttrib(st.egl_dpy, cfgs[i], EGL_RED_SIZE, &r);
      eglGetConfigAttrib(st.egl_dpy, cfgs[i], EGL_GREEN_SIZE, &g);
      eglGetConfigAttrib(st.egl_dpy, cfgs[i], EGL_BLUE_SIZE, &b);
      eglGetConfigAttrib(st.egl_dpy, cfgs[i], EGL_ALPHA_SIZE, &a);
      if (r == 8 && g == 8 && b == 8 && a == 8) { cfg = cfgs[i]; break; }
   }
   EGLint xa[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   st.egl_ctx = eglCreateContext(st.egl_dpy, cfg, EGL_NO_CONTEXT, xa);
   st.egl_win = wl_egl_window_create(st.surface, st.width, st.height);
   st.egl_surf = eglCreateWindowSurface(st.egl_dpy, cfg, (EGLNativeWindowType)st.egl_win, NULL);
   eglMakeCurrent(st.egl_dpy, st.egl_surf, st.egl_surf, st.egl_ctx);
   eglSwapInterval(st.egl_dpy, 1);

   init_gl_resources(&st);
   app_ensure_non_empty(&st);

   int wl_fd = wl_display_get_fd(st.display);
   while (st.running) {
      wl_display_dispatch_pending(st.display);
      wl_display_flush(st.display);

      bool tab_anim = term_tick_tab_anim(&st);
      if (st.dirty)
         render_terminal(&st);

      struct pollfd pfds[1 + MAX_TABS];
      int map_tab[1 + MAX_TABS];
      int nfds = 0;
      pfds[nfds++] = (struct pollfd){ .fd = wl_fd, .events = POLLIN };
      map_tab[0] = -1;
      for (int i = 0; i < MAX_TABS; i++) {
         if (st.tabs[i].active && st.tabs[i].pty_fd >= 0) {
            pfds[nfds] = (struct pollfd){ .fd = st.tabs[i].pty_fd, .events = POLLIN };
            map_tab[nfds++] = i;
         }
      }

      if (poll(pfds, (nfds_t)nfds, tab_anim ? 16 : 50) > 0) {
         if (pfds[0].revents & POLLIN) {
            if (wl_display_dispatch(st.display) < 0)
               break;
         }
         for (int k = 1; k < nfds; k++) {
            int ti = map_tab[k];
            if (pfds[k].revents & (POLLIN | POLLHUP)) {
               uint8_t buf[4096];
               ssize_t r = read(st.tabs[ti].pty_fd, buf, sizeof(buf));
               if (r > 0) {
                  for (ssize_t b = 0; b < r; b++)
                     tab_feed_byte(&st.tabs[ti], buf[b]);
                  if (ti == st.cur_tab)
                     st.dirty = true;
               } else if (r == 0 || (r < 0 && errno != EAGAIN)) {
                  tab_close(&st.tabs[ti]);
                  app_ensure_non_empty(&st);
               }
            }
         }
      }
   }

   for (int i = 0; i < MAX_TABS; i++) tab_close(&st.tabs[i]);
   free(st.verts);
   return 0;
}
