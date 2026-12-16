#define _GNU_SOURCE
#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <pwd.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#include "silex.h"

/* =========================================================================
 * System Telemetry (Battery, Backlight, Wi-Fi, Memory, Wall Clock)
 * ========================================================================= */
static bool
read_int_file(const char *path, int *out)
{
   FILE *f = fopen(path, "r");
   if (!f) return false;
   int v = 0;
   bool ok = (fscanf(f, "%d", &v) == 1);
   fclose(f);
   if (ok) *out = v;
   return ok;
}

static void
detect_backlight(struct silex_telemetry *t)
{
   if (t->backlight_path[0]) return;
   DIR *d = opendir("/sys/class/backlight");
   if (!d) return;
   struct dirent *de;
   while ((de = readdir(d)) != NULL) {
      if (de->d_name[0] == '.') continue;
      char maxp[320];
      snprintf(maxp, sizeof(maxp), "/sys/class/backlight/%.64s/max_brightness", de->d_name);
      int mx = 0;
      if (read_int_file(maxp, &mx) && mx > 0) {
         snprintf(t->backlight_path, sizeof(t->backlight_path),
                  "/sys/class/backlight/%.64s/brightness", de->d_name);
         t->brightness_max = mx;
         break;
      }
   }
   closedir(d);
}

void
silex_shell_poll_telemetry(struct silex_compositor *comp)
{
   struct silex_telemetry *t = &comp->telemetry;

   /* Clock HH:MM + Date */
   time_t now = time(NULL);
   struct tm tm_now;
   if (localtime_r(&now, &tm_now)) {
      snprintf(t->clock_str, sizeof(t->clock_str), "%02d:%02d", tm_now.tm_hour, tm_now.tm_min);
      strftime(t->date_str, sizeof(t->date_str), "%A, %b %d", &tm_now);
   } else {
      snprintf(t->clock_str, sizeof(t->clock_str), "00:00");
      snprintf(t->date_str, sizeof(t->date_str), "Silex OS");
   }

   /* Battery (Redmi 9A uses adc-battery) */
   int cap = -1;
   if (read_int_file("/sys/class/power_supply/adc-battery/capacity", &cap) ||
       read_int_file("/sys/class/power_supply/battery/capacity", &cap) ||
       read_int_file("/sys/class/power_supply/BAT0/capacity", &cap)) {
      t->battery_pct = cap;
   }
   FILE *bf = fopen("/sys/class/power_supply/adc-battery/status", "r");
   if (!bf) bf = fopen("/sys/class/power_supply/battery/status", "r");
   if (bf) {
      char buf[32] = { 0 };
      if (fgets(buf, sizeof(buf), bf))
         t->charging = (strncmp(buf, "Charging", 8) == 0 || strncmp(buf, "Full", 4) == 0);
      fclose(bf);
   }

   /* Backlight */
   detect_backlight(t);
   if (t->brightness_pct == 0) {
      if (t->backlight_path[0] && t->brightness_max > 0) {
         int cur = 0;
         if (read_int_file(t->backlight_path, &cur) && cur > 0) {
            int min_hw = (t->brightness_max >= 512) ? 64 : 4;
            if (cur <= min_hw) {
               t->brightness_pct = 15;
            } else {
               float norm = (float)(cur - min_hw) / (float)(t->brightness_max - min_hw);
               int pct = 15 + (int)(powf(norm, 1.0f / 1.55f) * 85.0f + 0.5f);
               if (pct < 15) pct = 15;
               if (pct > 100) pct = 100;
               t->brightness_pct = pct;
            }
         } else {
            t->brightness_pct = 70;
         }
      } else {
         t->brightness_pct = 70;
      }
   }

   /* Wi-Fi, Bluetooth & Torch live state */
   FILE *wf = fopen("/sys/class/net/wlan0/operstate", "r");
   if (wf) {
      char buf[32] = { 0 };
      if (fgets(buf, sizeof(buf), wf))
         t->wifi_on = (strncmp(buf, "up", 2) == 0);
      fclose(wf);
   } else {
      t->wifi_on = false;
   }
   t->bt_on = (access("/sys/class/bluetooth/hci0", F_OK) == 0);
   int torch_v = 0;
   if (read_int_file("/sys/class/leds/flashlight:torch/brightness", &torch_v))
      t->torch_on = (torch_v > 0);

   /* Memory MB */
   FILE *mf = fopen("/proc/meminfo", "r");
   if (mf) {
      char line[128];
      long total_kb = 0, avail_kb = 0;
      while (fgets(line, sizeof(line), mf)) {
         if (strncmp(line, "MemTotal:", 9) == 0)
            sscanf(line + 9, "%ld", &total_kb);
         else if (strncmp(line, "MemAvailable:", 13) == 0)
            sscanf(line + 13, "%ld", &avail_kb);
      }
      fclose(mf);
      if (total_kb > 0) {
         t->mem_total_mb = (int)(total_kb / 1024);
         t->mem_used_mb = (int)((total_kb - avail_kb) / 1024);
      }
   }

   /* Per-core CPU usage from /proc/stat (up to 8 cores on MT6762G) */
   FILE *sf = fopen("/proc/stat", "r");
   if (sf) {
      char line[256];
      int ncores = 0, sum = 0;
      while (fgets(line, sizeof(line), sf)) {
         if (strncmp(line, "cpu", 3) == 0 && isdigit((unsigned char)line[3])) {
            int cid = atoi(line + 3);
            if (cid < 0 || cid >= 8) continue;
            unsigned long long u=0, n=0, s=0, id=0, io=0, irq=0, sirq=0, st=0;
            sscanf(line + 4, "%*s %llu %llu %llu %llu %llu %llu %llu %llu",
                   &u, &n, &s, &id, &io, &irq, &sirq, &st);
            /* If single-digit core id, line+4 starts with space so re-parse cleanly */
            char *sp = strchr(line, ' ');
            if (sp)
               sscanf(sp, "%llu %llu %llu %llu %llu %llu %llu %llu",
                      &u, &n, &s, &id, &io, &irq, &sirq, &st);
            uint64_t idle = id + io;
            uint64_t tot  = u + n + s + idle + irq + sirq + st;
            if (t->prev_cpu_tot[cid] > 0 && tot > t->prev_cpu_tot[cid]) {
               uint64_t dt = tot - t->prev_cpu_tot[cid];
               uint64_t di = idle - t->prev_cpu_idle[cid];
               int pct = (int)(((dt - di) * 100ULL) / dt);
               if (pct < 0) pct = 0;
               if (pct > 100) pct = 100;
               t->cpu_pct[cid] = pct;
            }
            t->prev_cpu_tot[cid] = tot;
            t->prev_cpu_idle[cid] = idle;
            if (cid + 1 > ncores) ncores = cid + 1;
         }
      }
      fclose(sf);
      if (ncores > 0) {
         t->cpu_cores = ncores;
         for (int i = 0; i < ncores; i++) sum += t->cpu_pct[i];
         t->cpu_avg = sum / ncores;
      }
   }
   int gpu_mhz = 650;
   if (read_int_file("/sys/module/pvrsrvkm/parameters/pvr_rate_mhz", &gpu_mhz) && gpu_mhz > 100)
      t->gpu_mhz = gpu_mhz;
   else
      t->gpu_mhz = 650; /* Unlocked PowerVR GE8320 stock 650 MHz */
}

/* =========================================================================
 * Async DSI-Safe Backlight Worker (prevents MIPI DSI DCS contention/flicker)
 * ========================================================================= */
static pthread_t g_bl_thread;
static pthread_mutex_t g_bl_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_bl_cond = PTHREAD_COND_INITIALIZER;
static bool g_bl_running = false;
static bool g_bl_pending = false;
static int g_bl_target_hw = -1;
static int g_bl_last_hw = -1;
static char g_bl_path[128] = { 0 };

static void *
backlight_worker_fn(void *arg)
{
   (void)arg;
   int fd = -1;
   for (;;) {
      pthread_mutex_lock(&g_bl_mtx);
      while (g_bl_running && !g_bl_pending)
         pthread_cond_wait(&g_bl_cond, &g_bl_mtx);
      if (!g_bl_running) {
         pthread_mutex_unlock(&g_bl_mtx);
         break;
      }
      int hw = g_bl_target_hw;
      g_bl_pending = false;
      char path[128];
      snprintf(path, sizeof(path), "%s", g_bl_path);
      pthread_mutex_unlock(&g_bl_mtx);

      if (hw >= 0 && hw != g_bl_last_hw && path[0]) {
         if (fd < 0)
            fd = open(path, O_WRONLY | O_CLOEXEC);
         if (fd >= 0) {
            char buf[16];
            int len = snprintf(buf, sizeof(buf), "%d\n", hw);
            if (pwrite(fd, buf, (size_t)len, 0) < 0) {
               close(fd);
               fd = open(path, O_WRONLY | O_CLOEXEC);
               if (fd >= 0 && pwrite(fd, buf, (size_t)len, 0) < 0) {
                  close(fd);
                  fd = -1;
               }
            }
            g_bl_last_hw = hw;
         }
         /* Throttle MIPI DSI brightness DCS commands to ~30Hz max so panel scanout never glitches */
         usleep(33000);
      }
   }
   if (fd >= 0) close(fd);
   return NULL;
}

static void
backlight_worker_start(const char *path)
{
   pthread_mutex_lock(&g_bl_mtx);
   if (path && path[0])
      snprintf(g_bl_path, sizeof(g_bl_path), "%s", path);
   if (!g_bl_running) {
      g_bl_running = true;
      pthread_create(&g_bl_thread, NULL, backlight_worker_fn, NULL);
   }
   pthread_mutex_unlock(&g_bl_mtx);
}

static void
backlight_worker_stop(void)
{
   pthread_mutex_lock(&g_bl_mtx);
   if (g_bl_running) {
      g_bl_running = false;
      pthread_cond_signal(&g_bl_cond);
      pthread_mutex_unlock(&g_bl_mtx);
      pthread_join(g_bl_thread, NULL);
      return;
   }
   pthread_mutex_unlock(&g_bl_mtx);
}

void
silex_shell_set_bl_power(struct silex_compositor *comp, int bl_power)
{
   struct silex_telemetry *t = &comp->telemetry;
   detect_backlight(t);
   if (!t->backlight_path[0])
      return;
   char ppath[160];
   snprintf(ppath, sizeof(ppath), "%s", t->backlight_path);
   char *slash = strrchr(ppath, '/');
   if (!slash) return;
   snprintf(slash + 1, sizeof(ppath) - (size_t)(slash + 1 - ppath), "bl_power");
   int fd = open(ppath, O_WRONLY | O_CLOEXEC);
   if (fd >= 0) {
      char buf[8];
      int len = snprintf(buf, sizeof(buf), "%d\n", bl_power);
      if (write(fd, buf, (size_t)len) < 0) {}
      close(fd);
   }
}

void
silex_shell_set_backlight_raw(struct silex_compositor *comp, int hw_val)
{
   struct silex_telemetry *t = &comp->telemetry;
   detect_backlight(t);
   if (!t->backlight_path[0])
      return;
   backlight_worker_start(t->backlight_path);
   pthread_mutex_lock(&g_bl_mtx);
   g_bl_target_hw = hw_val;
   g_bl_pending = true;
   pthread_cond_signal(&g_bl_cond);
   pthread_mutex_unlock(&g_bl_mtx);
}

static int
pct_to_hw_backlight(const struct silex_telemetry *t, int pct)
{
   if (pct <= 0) return 0;
   if (pct > 100) pct = 100;
   int mx = (t->brightness_max > 0) ? t->brightness_max : 2047;
   int min_hw = (mx >= 512) ? 64 : 4;
   /* 1..15%: lock HW backlight at rock-solid flicker-free floor (64); GPU DC-like dimmer handles 1..15%! */
   if (pct <= 15)
      return min_hw;
   /* 15..100%: smooth perceptual curve across full hardware range 64..2047 */
   float norm = (float)(pct - 15) / 85.0f;
   float curved = powf(norm, 1.55f);
   int val = min_hw + (int)(curved * (float)(mx - min_hw) + 0.5f);
   if (val > mx) val = mx;
   return val;
}

void
silex_shell_set_brightness(struct silex_compositor *comp, int pct)
{
   struct silex_telemetry *t = &comp->telemetry;
   if (pct < 1) pct = 1;
   if (pct > 100) pct = 100;
   t->brightness_pct = pct;
   comp->idle_dimmed = false;
   silex_shell_set_backlight_raw(comp, pct_to_hw_backlight(t, pct));
   silex_drm_schedule_repaint(comp);
}

/* =========================================================================
 * Async Coalesced Volume Worker (zero main-thread fork, ~120ms coalesce, <5% CPU!)
 * ========================================================================= */
static pthread_t g_vol_thread;
static pthread_mutex_t g_vol_mtx = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t g_vol_cond = PTHREAD_COND_INITIALIZER;
static bool g_vol_running = false;
static bool g_vol_pending = false;
static int g_vol_target_pct = -1;
static int g_vol_last_pct = -1;

static void *
volume_worker_fn(void *arg)
{
   (void)arg;
   bool has_wpctl = (access("/usr/bin/wpctl", X_OK) == 0);
   for (;;) {
      pthread_mutex_lock(&g_vol_mtx);
      while (g_vol_running && !g_vol_pending)
         pthread_cond_wait(&g_vol_cond, &g_vol_mtx);
      if (!g_vol_running) {
         pthread_mutex_unlock(&g_vol_mtx);
         break;
      }
      int pct = g_vol_target_pct;
      g_vol_pending = false;
      pthread_mutex_unlock(&g_vol_mtx);

      if (pct >= 0 && pct != g_vol_last_pct) {
         g_vol_last_pct = pct;
         char pct_arg[16];
         snprintf(pct_arg, sizeof(pct_arg), "%d%%", pct);
         pid_t pid = fork();
         if (pid == 0) {
            int dn = open("/dev/null", O_WRONLY);
            if (dn >= 0) {
               dup2(dn, STDOUT_FILENO);
               dup2(dn, STDERR_FILENO);
               close(dn);
            }
            if (has_wpctl) {
               char *argv[] = { "wpctl", "set-volume", "@DEFAULT_AUDIO_SINK@", pct_arg, NULL };
               execv("/usr/bin/wpctl", argv);
            } else {
               char *argv[] = { "amixer", "-q", "sset", "Master", pct_arg, "unmute", NULL };
               execv("/usr/bin/amixer", argv);
            }
            _exit(127);
         } else if (pid > 0) {
            waitpid(pid, NULL, 0);
         }
         /* Coalesce rapid touch drags to ~8 updates/sec max so CPU stays < 5% */
         usleep(120000);
      }
   }
   return NULL;
}

static void
volume_worker_start(void)
{
   pthread_mutex_lock(&g_vol_mtx);
   if (!g_vol_running) {
      g_vol_running = true;
      pthread_create(&g_vol_thread, NULL, volume_worker_fn, NULL);
   }
   pthread_mutex_unlock(&g_vol_mtx);
}

static void
volume_worker_stop(void)
{
   pthread_mutex_lock(&g_vol_mtx);
   if (g_vol_running) {
      g_vol_running = false;
      pthread_cond_signal(&g_vol_cond);
      pthread_mutex_unlock(&g_vol_mtx);
      pthread_join(g_vol_thread, NULL);
      return;
   }
   pthread_mutex_unlock(&g_vol_mtx);
}

void
silex_shell_set_volume(struct silex_compositor *comp, int pct, bool show_hud)
{
   if (pct < 0) pct = 0;
   if (pct > 100) pct = 100;
   comp->telemetry.volume_pct = pct;
   comp->telemetry.muted = (pct == 0);
   uint32_t now = silex_now_msec();
   if (show_hud)
      comp->vol_hud_until_ms = now + 2600U;

   volume_worker_start();
   pthread_mutex_lock(&g_vol_mtx);
   g_vol_target_pct = pct;
   g_vol_pending = true;
   pthread_cond_signal(&g_vol_cond);
   pthread_mutex_unlock(&g_vol_mtx);
   silex_drm_schedule_repaint(comp);
}

void
silex_shell_adjust_volume(struct silex_compositor *comp, int delta)
{
   silex_shell_set_volume(comp, comp->telemetry.volume_pct + delta, true);
}

bool
silex_shell_vol_hud_hit(struct silex_compositor *comp, double x, double y)
{
   uint32_t now = silex_now_msec();
   if (!comp->vol_hud_until_ms || now >= comp->vol_hud_until_ms)
      return false;
   double W = (double)comp->transform.phys_w;
   double hx = W - 108.0, hy = 320.0, hw = 92.0, hh = 380.0;
   return (x >= hx && x <= hx + hw && y >= hy && y <= hy + hh);
}

void
silex_shell_vol_hud_drag(struct silex_compositor *comp, double y)
{
   double ty = 340.0 + 24.0;
   double th = 340.0 - 94.0;
   double frac = (ty + th - y) / th;
   if (frac < 0.0) frac = 0.0;
   if (frac > 1.0) frac = 1.0;
   int pct = (int)(frac * 100.0 + 0.5);
   silex_shell_set_volume(comp, pct, true);
}

void
silex_shell_toggle_eye_care(struct silex_compositor *comp)
{
   comp->telemetry.eye_care_on = !comp->telemetry.eye_care_on;
   silex_drm_schedule_repaint(comp);
}

void
silex_shell_toggle_torch(struct silex_compositor *comp)
{
   bool next = !comp->telemetry.torch_on;
   comp->telemetry.torch_on = next;
   FILE *f = fopen("/sys/class/leds/flashlight:torch/brightness", "w");
   if (f) {
      fprintf(f, "%d\n", next ? 1 : 0);
      fclose(f);
   }
   silex_drm_schedule_repaint(comp);
}

void
silex_shell_toggle_bt(struct silex_compositor *comp)
{
   bool next = !comp->telemetry.bt_on;
   comp->telemetry.bt_on = next;
   const char *cmd = next
      ? "rfkill unblock bluetooth 2>/dev/null; bluetoothctl power on 2>/dev/null || true"
      : "bluetoothctl power off 2>/dev/null; rfkill block bluetooth 2>/dev/null || true";
   if (fork() == 0) {
      execl("/bin/sh", "sh", "-c", cmd, (char *)NULL);
      _exit(0);
   }
   silex_drm_schedule_repaint(comp);
}

/* Android PowerManagerService-exact auto-sleep:
 * - Unlocked: 50s -> dim -> +10s (60s total) -> CRTC ACTIVE=0 sleep + lock
 * - Locked:   10s -> dim -> +5s  (15s total) -> CRTC ACTIVE=0 sleep */
static int
idle_timer_cb(void *data)
{
   struct silex_compositor *comp = data;
   if (!comp->drm.powered_on)
      return 0;
   if (!comp->idle_dimmed) {
      comp->idle_dimmed = true;
      int dim_pct = comp->telemetry.brightness_pct / 4;
      if (dim_pct < 5) dim_pct = 5;
      silex_shell_set_backlight_raw(comp, pct_to_hw_backlight(&comp->telemetry, dim_pct));
      int dim_dur = comp->is_locked ? 5000 : 10000;
      wl_event_source_timer_update(comp->idle_timer, dim_dur);
   } else {
      fprintf(stderr, "[silex-ui] inactivity timeout -> auto-sleep\n");
      silex_drm_set_power(comp, false);
   }
   return 0;
}

void
silex_shell_note_activity(struct silex_compositor *comp)
{
   comp->last_activity_ms = silex_now_msec();
   if (comp->idle_dimmed && comp->drm.powered_on) {
      comp->idle_dimmed = false;
      silex_shell_set_backlight_raw(comp, pct_to_hw_backlight(&comp->telemetry, comp->telemetry.brightness_pct));
   }
   if (comp->idle_timer && comp->drm.powered_on) {
      int timeout_ms = comp->is_locked ? 10000 : 50000; /* 10s+5s=15s locked, 50s+10s=60s unlocked */
      wl_event_source_timer_update(comp->idle_timer, timeout_ms);
   }
}

void
silex_shell_cycle_theme(struct silex_compositor *comp)
{
   comp->theme_idx = (comp->theme_idx + 1) % M3_THEME_COUNT;
   m3_theme_save_idx(comp->theme_idx);
   fprintf(stderr, "[silex-ui] Material You theme switched -> %s (%d)\n",
           m3_theme_get(comp->theme_idx)->name, comp->theme_idx);
   silex_drm_schedule_repaint(comp);
}

static int
telemetry_timer_cb(void *data)
{
   struct silex_compositor *comp = data;
   char prev_clk[16];
   int prev_bat = comp->telemetry.battery_pct;
   memcpy(prev_clk, comp->telemetry.clock_str, sizeof(prev_clk));
   silex_shell_poll_telemetry(comp);
   if (strcmp(prev_clk, comp->telemetry.clock_str) != 0 ||
       prev_bat != comp->telemetry.battery_pct ||
       comp->l3_mode == SILEX_L3_CONTROL ||
       comp->is_locked) {
      silex_drm_schedule_repaint(comp);
   }
   wl_event_source_timer_update(comp->telemetry_timer, comp->is_locked ? 1000 : 5000);
   return 0;
}

/* =========================================================================
 * L3 App Dock (.desktop scanner + built-in quick launchers)
 * ========================================================================= */
static void
add_dock_app(struct silex_compositor *comp, const char *name, const char *cmd,
             float r, float g, float b)
{
   if (comp->dock_count >= SILEX_MAX_DOCK_APPS) return;
   struct silex_dock_app *a = &comp->dock_apps[comp->dock_count++];
   snprintf(a->name, sizeof(a->name), "%s", name);
   snprintf(a->exec_cmd, sizeof(a->exec_cmd), "%s", cmd);
   a->r = r; a->g = g; a->b = b;
}

static void
scan_desktop_apps(struct silex_compositor *comp)
{
   comp->dock_count = 0;
   /* Built-in native Silex launchers */
   add_dock_app(comp, "Terminal",   "/opt/silex-gui/silex-term",               0.14f, 0.34f, 0.56f);
   add_dock_app(comp, "GLES3 Demo", "/opt/silex-gui/gles3-client 600",         0.20f, 0.46f, 0.36f);
   add_dock_app(comp, "Keyboard",   "__TOGGLE_KBD__",                          0.34f, 0.26f, 0.52f);
   add_dock_app(comp, "Control",    "__OPEN_CONTROL__",                        0.48f, 0.30f, 0.16f);

   static const float palette[6][3] = {
      { 0.18f, 0.34f, 0.50f }, { 0.24f, 0.42f, 0.32f }, { 0.42f, 0.26f, 0.44f },
      { 0.46f, 0.32f, 0.20f }, { 0.18f, 0.40f, 0.46f }, { 0.36f, 0.24f, 0.28f },
   };

   DIR *d = opendir("/usr/share/applications");
   if (!d) return;
   struct dirent *de;
   int color_idx = 0;
   while ((de = readdir(d)) != NULL && comp->dock_count < SILEX_MAX_DOCK_APPS) {
      size_t len = strlen(de->d_name);
      if (len < 9 || strcmp(de->d_name + len - 8, ".desktop") != 0)
         continue;
      char path[320];
      snprintf(path, sizeof(path), "/usr/share/applications/%s", de->d_name);
      FILE *f = fopen(path, "r");
      if (!f) continue;
      char line[256], name[64] = { 0 }, exec[192] = { 0 };
      bool nodisp = false, in_entry = false, is_term = false;
      while (fgets(line, sizeof(line), f)) {
         char *nl = strpbrk(line, "\r\n");
         if (nl) *nl = '\0';
         if (line[0] == '[') {
            in_entry = (strcmp(line, "[Desktop Entry]") == 0);
            continue;
         }
         if (!in_entry) continue;
         if (strncmp(line, "Name=", 5) == 0 && !name[0])
            snprintf(name, sizeof(name), "%.63s", line + 5);
         else if (strncmp(line, "Exec=", 5) == 0 && !exec[0]) {
            snprintf(exec, sizeof(exec), "%.191s", line + 5);
            char *p = strstr(exec, " %");
            if (p) *p = '\0';
         } else if (strcmp(line, "NoDisplay=true") == 0 || strcmp(line, "Hidden=true") == 0) {
            nodisp = true;
         } else if (strcmp(line, "Terminal=true") == 0) {
            is_term = true;
         }
      }
      fclose(f);
      if (nodisp || is_term || !name[0] || !exec[0]) continue;
      if (strstr(de->d_name, "phosh") || strstr(de->d_name, "phoc") ||
          strstr(de->d_name, "im-config") || strstr(de->d_name, "yelp"))
         continue;
      const float *c = palette[color_idx++ % 6];
      add_dock_app(comp, name, exec, c[0], c[1], c[2]);
   }
   closedir(d);
}

static void
launch_dock_app(struct silex_compositor *comp, const struct silex_dock_app *app)
{
   if (strcmp(app->exec_cmd, "__TOGGLE_KBD__") == 0) {
      comp->l3_mode = SILEX_L3_NONE;
      silex_shell_set_kbd_visible(comp, !comp->kbd_visible);
      return;
   }
   if (strcmp(app->exec_cmd, "__OPEN_CONTROL__") == 0) {
      comp->l3_mode = SILEX_L3_CONTROL;
      silex_shell_poll_telemetry(comp);
      silex_drm_schedule_repaint(comp);
      return;
   }
   if (strcmp(app->exec_cmd, "/opt/silex-gui/silex-term") == 0 && comp->l0_surface) {
      comp->l3_mode = SILEX_L3_NONE;
      silex_shell_set_focus(comp, comp->l0_surface);
      return;
   }
   comp->l3_mode = SILEX_L3_NONE;
   if (comp->kbd_visible)
      silex_shell_set_kbd_visible(comp, false);
   silex_drm_schedule_repaint(comp);

   if (fork() == 0) {
      setsid();
      setenv("WAYLAND_DISPLAY", comp->socket_name, 1);
      setenv("EGL_PLATFORM", "wayland", 1);
      setenv("GDK_BACKEND", "wayland", 1);
      setenv("QT_QPA_PLATFORM", "wayland", 1);
      setenv("SDL_VIDEODRIVER", "wayland", 1);
      setenv("CLUTTER_BACKEND", "wayland", 1);
      setenv("MOZ_ENABLE_WAYLAND", "1", 1);
      setenv("ELECTRON_OZONE_PLATFORM_HINT", "wayland", 1);
      setenv("GSK_RENDERER", "cairo", 1);
      setenv("GDK_GL", "gles", 1);
      setenv("QT_OPENGL", "es2", 1);
      setenv("GDK_DISABLE", "vulkan", 1);
      setenv("GTK_USE_PORTAL", "0", 1);
      setenv("ADW_DISABLE_PORTAL", "1", 1);
      setenv("LIBADWAITA_MOBILE", "1", 1);
      setenv("XDG_CURRENT_DESKTOP", "GNOME", 1);
      setenv("GTK_THEME", "Adwaita:dark", 1);
      setenv("ADW_DEBUG_COLOR_SCHEME", "prefer-dark", 1);
      setenv("QT_QUICK_CONTROLS_MOBILE", "1", 1);
      setenv("GDK_SCALE", "1", 1);
      if (strstr(app->exec_cmd, "gnome-control-center"))
         setenv("GDK_DPI_SCALE", "1.18", 1);
      else
         unsetenv("GDK_DPI_SCALE");
      unsetenv("DBUS_SESSION_BUS_ADDRESS");
      setenv("QT_SCALE_FACTOR", "1", 1);
      setenv("SDL_HINT_TOUCH_MOUSE_EVENTS", "1", 1);
      setenv("LIBGL_DRIVERS_PATH", "/opt/silex-gpu/pvr-gles2", 1);
      setenv("LD_LIBRARY_PATH", "/opt/silex-gpu/pvr-gles2", 1);
      /* Nautilus refuses to run as root (uid=0): drop to dandelion (uid=1000) cleanly! */
      if (strstr(app->exec_cmd, "nautilus") && getuid() == 0) {
         struct passwd *pw = getpwnam("dandelion");
         if (pw) {
            if (setgid(pw->pw_gid) == 0 && setuid(pw->pw_uid) == 0) {
               setenv("HOME", pw->pw_dir, 1);
               setenv("USER", pw->pw_name, 1);
            }
         }
      }
      execl("/bin/sh", "sh", "-c", app->exec_cmd, (char *)NULL);
      _exit(127);
   }
}

/* =========================================================================
 * L3 Notifications Unix DGRAM receiver ($XDG_RUNTIME_DIR/silex-notify.sock)
 * ========================================================================= */
static void
push_notif(struct silex_compositor *comp, const char *title, const char *body)
{
   if (comp->notif_count < SILEX_MAX_NOTIFS)
      comp->notif_count++;
   for (int i = comp->notif_count - 1; i > 0; i--)
      comp->notifs[i] = comp->notifs[i - 1];

   snprintf(comp->notifs[0].title, sizeof(comp->notifs[0].title), "%s", title);
   snprintf(comp->notifs[0].body, sizeof(comp->notifs[0].body), "%s", body);
   snprintf(comp->notifs[0].time_str, sizeof(comp->notifs[0].time_str), "%s",
            comp->telemetry.clock_str[0] ? comp->telemetry.clock_str : "now");
   silex_drm_schedule_repaint(comp);
}

static int
notif_fd_cb(int fd, uint32_t mask, void *data)
{
   (void)mask;
   struct silex_compositor *comp = data;
   char buf[256];
   ssize_t n;
   while ((n = recv(fd, buf, sizeof(buf) - 1, MSG_DONTWAIT)) > 0) {
      buf[n] = '\0';
      char *nl = strpbrk(buf, "\r\n");
      if (nl) *nl = '\0';
      char *sep = strchr(buf, '|');
      if (sep) {
         *sep = '\0';
         push_notif(comp, buf, sep + 1);
      } else {
         push_notif(comp, "System", buf);
      }
   }
   return 0;
}

/* =========================================================================
 * Critically-Damped Spring Physics Animator (silky 60fps, 0 idle redraws)
 * ========================================================================= */
static bool
spring_step(float *pos, float *vel, float target, float dt)
{
   const float stiffness = 300.0f; /* smooth continuous 60fps glide */
   const float damping   = 34.6f;  /* critical damping */
   float force = (target - *pos) * stiffness - (*vel) * damping;
   *vel += force * dt;
   *pos += (*vel) * dt;
   if (*pos < 0.0f) { *pos = 0.0f; if (*vel < 0.0f) *vel = 0.0f; }
   if (*pos > 1.0f) { *pos = 1.0f; if (*vel > 0.0f) *vel = 0.0f; }
   if (fabsf(*pos - target) < 0.004f && fabsf(*vel) < 0.02f) {
      *pos = target;
      *vel = 0.0f;
      return false;
   }
   return true;
}

bool
silex_shell_tick_anim(struct silex_compositor *comp)
{
   uint32_t now = silex_now_msec();
   uint32_t dt_ms = (comp->anim.last_ms && now > comp->anim.last_ms) ? (now - comp->anim.last_ms) : 16;
   if (dt_ms > 66) dt_ms = 66; /* never slow-mo on occasional 33ms frames */
   comp->anim.last_ms = now;
   float dt = (float)dt_ms / 1000.0f;

   float kbd_tgt = (comp->kbd_visible && comp->l2_surface) ? 1.0f : 0.0f;
   float l3_tgt  = (comp->l3_mode != SILEX_L3_NONE) ? 1.0f : 0.0f;
   float ov_tgt  = comp->overview_active ? 1.0f : 0.0f;

   if (comp->l3_mode != SILEX_L3_NONE)
      comp->anim.last_l3_mode = comp->l3_mode;

   bool b1 = spring_step(&comp->anim.kbd_pos,  &comp->anim.kbd_vel,  kbd_tgt, dt);
   bool b2 = spring_step(&comp->anim.l3_alpha, &comp->anim.l3_vel,   l3_tgt,  dt);
   bool b3 = spring_step(&comp->anim.ov_alpha, &comp->anim.ov_vel,   ov_tgt,  dt);
   float lock_tgt = comp->is_locked ? 1.0f : 0.0f;
   bool b_lock = spring_step(&comp->lock_alpha, &comp->lock_vel, lock_tgt, dt);
   bool b_swipe = false;
   if (comp->is_locked && !comp->lock.swiping && comp->lock.swipe_offset > 0.005f) {
      comp->lock.swipe_offset *= (1.0f - 12.0f * dt);
      if (comp->lock.swipe_offset < 0.005f) comp->lock.swipe_offset = 0.0f;
      else b_swipe = true;
   }
   bool b4 = false;
   if (comp->vol_hud_until_ms) {
      if (now < comp->vol_hud_until_ms) b4 = true;
      else comp->vol_hud_until_ms = 0;
   }
   if (comp->is_locked) {
      if (comp->lock.press_until_ms && now < comp->lock.press_until_ms) b4 = true;
      else comp->lock.pressed_key = -1;
      if (comp->lock.error_flash_ms && now < comp->lock.error_flash_ms) b4 = true;
      for (int i = 0; i < comp->lock.pin_len && i < 8; i++) {
         if (now - comp->lock.dot_pop_ms[i] < 180U) b4 = true;
      }
   }
   /* Control Center per-button smooth state transitions & 240ms spring tap bounces */
   bool cc_tgt[20] = {
      comp->telemetry.bt_on,
      comp->telemetry.torch_on,
      comp->telemetry.eye_care_on,
      comp->telemetry.vibrate_mode,
      comp->kbd_visible,
      false, false, false,
      true,  false, false, false,
      comp->telemetry.wifi_on,
      comp->telemetry.bt_on,
      comp->telemetry.vibrate_mode,
      comp->telemetry.muted,
      comp->telemetry.eye_care_on,
      false, comp->kbd_visible, false
   };
   bool b_cc = false;
   if (!comp->cc_anim_inited) {
      for (int i = 0; i < 20; i++)
         comp->cc_btn_anim[i] = cc_tgt[i] ? 1.0f : 0.0f;
      comp->cc_anim_inited = true;
   } else {
      float step = 14.0f * dt;
      if (step > 1.0f) step = 1.0f;
      for (int i = 0; i < 20; i++) {
         float tgt = cc_tgt[i] ? 1.0f : 0.0f;
         float diff = tgt - comp->cc_btn_anim[i];
         if (fabsf(diff) > 0.004f) {
            comp->cc_btn_anim[i] += diff * step;
            b_cc = true;
         } else {
            comp->cc_btn_anim[i] = tgt;
         }
         if (comp->cc_btn_pop_ms[i] && now >= comp->cc_btn_pop_ms[i] && now - comp->cc_btn_pop_ms[i] < 240U)
            b_cc = true;
      }
   }

   bool busy = b1 || b2 || b3 || b4 || b_lock || b_swipe || b_cc;
   comp->anim.active = busy;
   if (!busy)
      comp->anim.last_ms = 0;
   return busy;
}

/* =========================================================================
 * L1 Overview & L3 Overlay Touch Interaction
 * ========================================================================= */
static void
execute_l3_btn_tap(struct silex_compositor *comp, int btn)
{
   uint32_t now = silex_now_msec();
   if (btn >= 0 && btn < 20)
      comp->cc_btn_pop_ms[btn] = now;
   if (btn == 100 || btn == 19) {
      comp->cc_btn_pop_ms[19] = now;
      silex_shell_cycle_theme(comp);
   } else if (btn == 101 || btn == 11) {
      comp->l3_mode = SILEX_L3_NONE;
      comp->power_menu_active = true;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 102 || btn == 9) {
      silex_lock_engage(comp);
   } else if (btn == 12) {
      const char *cmd = comp->telemetry.wifi_on
         ? "nmcli radio wifi off 2>/dev/null || ip link set wlan0 down 2>/dev/null"
         : "nmcli radio wifi on 2>/dev/null || ip link set wlan0 up 2>/dev/null";
      if (fork() == 0) { execl("/bin/sh", "sh", "-c", cmd, (char *)NULL); _exit(0); }
      comp->telemetry.wifi_on = !comp->telemetry.wifi_on;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 13 || btn == 0) {
      comp->cc_btn_pop_ms[13] = now;
      comp->cc_btn_pop_ms[0] = now;
      silex_shell_toggle_bt(comp);
   } else if (btn == 17) {
      comp->l3_mode = SILEX_L3_NONE;
      silex_drm_set_power(comp, false);
   } else if (btn == 10) {
      /* Switch directly to Notification Center */
      comp->l3_mode = SILEX_L3_NOTIF;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 18 || btn == 4) {
      comp->l3_mode = SILEX_L3_NONE;
      if (comp->is_locked) comp->lock.pin_mode = true;
      else silex_shell_set_kbd_visible(comp, !comp->kbd_visible);
      silex_drm_schedule_repaint(comp);
   } else if (btn == 14 || btn == 3) {
      comp->cc_btn_pop_ms[14] = now;
      comp->cc_btn_pop_ms[3] = now;
      comp->telemetry.vibrate_mode = !comp->telemetry.vibrate_mode;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 15) {
      silex_shell_set_volume(comp, comp->telemetry.muted ? 65 : 0, false);
   } else if (btn == 16 || btn == 2) {
      comp->cc_btn_pop_ms[16] = now;
      comp->cc_btn_pop_ms[2] = now;
      silex_shell_toggle_eye_care(comp);
   } else if (btn == 1) {
      silex_shell_toggle_torch(comp);
   } else if (btn == 5) {
      comp->l3_mode = SILEX_L3_NONE;
      if (comp->is_locked) comp->lock.pin_mode = true;
      else if (comp->l0_surface) silex_shell_set_focus(comp, comp->l0_surface);
      silex_drm_schedule_repaint(comp);
   } else if (btn == 6) {
      if (comp->is_locked) { comp->l3_mode = SILEX_L3_NONE; comp->lock.pin_mode = true; }
      else comp->l3_mode = SILEX_L3_DOCK;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 7) {
      comp->l3_mode = SILEX_L3_NONE;
      if (comp->is_locked) comp->lock.pin_mode = true;
      else comp->overview_active = true;
      silex_drm_schedule_repaint(comp);
   } else if (btn == 8) {
      silex_shell_cycle_theme(comp);
   } else if (btn == 200) {
      comp->notif_count = 0;
      silex_drm_schedule_repaint(comp);
   } else if (btn >= 210 && btn < 210 + comp->notif_count) {
      int i = btn - 210;
      for (int j = i; j < comp->notif_count - 1; j++)
         comp->notifs[j] = comp->notifs[j + 1];
      comp->notif_count--;
      silex_drm_schedule_repaint(comp);
   }
}

bool
silex_shell_ui_touch_down(struct silex_compositor *comp, double x, double y)
{
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t top = comp->safe_area.top_px;
   uint32_t bot = comp->safe_area.bottom_px;

   /* 0. Power Menu Modal (highest priority, even above Lock Screen) */
   if (comp->power_menu_active) {
      double mw = 540.0, mx = ((double)W - mw) * 0.5;
      double mh = 510.0, my = ((double)H - mh) * 0.5;
      if (x < mx || x > mx + mw || y < my || y > my + mh) {
         comp->power_menu_active = false;
         silex_drm_schedule_repaint(comp);
         return true;
      }
      double by = my + 92.0;
      for (int i = 0; i < 4; i++) {
         double ry = by + (double)i * 100.0;
         if (y >= ry && y <= ry + 84.0) {
            comp->power_menu_active = false;
            silex_drm_schedule_repaint(comp);
            if (i == 0) {
               /* Power Off */
               if (fork() == 0) { execl("/bin/sh", "sh", "-c", "systemctl poweroff || poweroff -f", (char *)NULL); _exit(0); }
            } else if (i == 1) {
               /* Reboot */
               if (fork() == 0) { execl("/bin/sh", "sh", "-c", "systemctl reboot || reboot -f", (char *)NULL); _exit(0); }
            } else if (i == 2) {
               /* Reboot to Recovery */
               if (fork() == 0) { execl("/bin/sh", "sh", "-c", "reboot recovery", (char *)NULL); _exit(0); }
            }
            return true;
         }
      }
      return true;
   }

   /* 1. L3 Control Center (Unified Master Grid: px=52, pw=616, gap=32, half_w=292, r1h=r2h=284, tile=130) */
   if (comp->l3_mode == SILEX_L3_CONTROL) {
      double px = 52.0, pw = (double)W - 104.0;
      double py = (double)top + 14.0;
      double gap = 32.0;
      double half_w = (pw - gap) * 0.5; /* 292px */
      double rx = px + half_w + gap;

      /* Header right 2 circular buttons: Theme (100) & Power (101) */
      if (y >= py - 6.0 && y <= py + 60.0) {
         if (x >= px + pw - 128.0 && x < px + pw - 62.0) {
            execute_l3_btn_tap(comp, 100);
            return true;
         }
         if (x >= px + pw - 62.0 && x <= px + pw + 8.0) {
            execute_l3_btn_tap(comp, 101);
            return true;
         }
      }

      /* Row 1: Two true-square 2x2 rounded cards (y = py+72 .. py+356) */
      double r1y = py + 72.0, r1h = 284.0;
      if (y >= r1y && y <= r1y + r1h) {
         if (x >= px && x <= px + half_w) {
            if (y < r1y + 142.0) execute_l3_btn_tap(comp, 12); /* WLAN */
            else if (x < px + half_w * 0.5) execute_l3_btn_tap(comp, 13); /* BT */
            else execute_l3_btn_tap(comp, 17); /* Sleep */
            return true;
         }
         if (x >= rx && x <= rx + half_w) {
            if (y >= r1y + 170.0) {
               double rel = (x - rx) / half_w;
               if (rel < 0.33) execute_l3_btn_tap(comp, 18);      /* Keyboard */
               else if (rel < 0.67) execute_l3_btn_tap(comp, 102); /* Lock */
               else execute_l3_btn_tap(comp, 19);                  /* Theme */
            } else {
               /* Top half of Silex OS card -> jump straight to L0 Terminal */
               execute_l3_btn_tap(comp, 5);
            }
            return true;
         }
      }

      /* Row 2: Middle asymmetric section (y = py+384 .. py+668) */
      double r2y = py + 384.0, r2h = 284.0;
      if (y >= r2y && y <= r2y + r2h) {
         if (x >= px && x <= px + half_w) {
            if (y < r2y + 128.0) {
               execute_l3_btn_tap(comp, (x < px + half_w * 0.5) ? 14 : 15); /* Vibrate / Mute */
            } else if (y >= r2y + 156.0) {
               execute_l3_btn_tap(comp, 16); /* Eye Care */
            }
            return true;
         }
         double vsw = (half_w - gap) * 0.5; /* 130px */
         if (x >= rx && x <= rx + vsw) {
            comp->dragging_volume = true;
            double frac = (r2y + r2h - y) / r2h;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            silex_shell_set_volume(comp, (int)(frac * 100.0 + 0.5), false);
            return true;
         }
         if (x >= rx + vsw + gap && x <= rx + half_w) {
            comp->dragging_brightness = true;
            double frac = (r2y + r2h - y) / r2h;
            if (frac < 0.0) frac = 0.0;
            if (frac > 1.0) frac = 1.0;
            silex_shell_set_brightness(comp, (int)(frac * 100.0 + 0.5));
            return true;
         }
      }

      /* Rows 3..5: Bottom Aligned 4x3 Squircle Grid (tile_sz=130, gap=32, row_step=180) */
      double gy = py + 700.0;
      double tile_sz = (pw - 3.0 * gap) * 0.25; /* 130.0 */
      double row_step = 180.0;
      if (y >= gy && y <= gy + row_step * 3.0 && x >= px && x <= px + pw) {
         double rel_x = x - px;
         int col = (int)(rel_x / (tile_sz + gap));
         double in_col_x = rel_x - (double)col * (tile_sz + gap);
         int row = (int)((y - gy) / row_step);
         if (col >= 0 && col < 4 && row >= 0 && row < 3 && in_col_x <= tile_sz) {
            execute_l3_btn_tap(comp, row * 4 + col); /* 0..11 */
            return true;
         }
      }

      /* Tap outside closes Control Center */
      if (y > gy + row_step * 3.0) {
         comp->l3_mode = SILEX_L3_NONE;
         silex_drm_schedule_repaint(comp);
      }
      return true;
   }

   /* 2. L3 Notification Center */
   if (comp->l3_mode == SILEX_L3_NOTIF) {
      double py = (double)top + 24.0;
      /* One-handed bottom-right M3 Tonal Clear All pill */
      if (comp->notif_count > 0 &&
          x >= (double)W - 236.0 && x <= (double)W - 28.0 &&
          y >= (double)(H - bot) - 110.0 && y <= (double)(H - bot) - 30.0) {
         execute_l3_btn_tap(comp, 200);
         return true;
      }
      /* Tap individual notification card to dismiss */
      double cy = py + 104.0;
      for (int i = 0; i < comp->notif_count && i < 6; i++) {
         if (y >= cy && y <= cy + 124.0 && x >= 24.0 && x <= (double)W - 24.0) {
            execute_l3_btn_tap(comp, 210 + i);
            return true;
         }
         cy += 138.0;
      }
      comp->l3_mode = SILEX_L3_NONE;
      silex_drm_schedule_repaint(comp);
      return true;
   }

   /* 3. L3 App Dock */
   if (comp->l3_mode == SILEX_L3_DOCK) {
      double dock_h = 620.0;
      double dock_y = (double)(H - bot) - dock_h;
      if (y < dock_y) {
         comp->l3_mode = SILEX_L3_NONE;
         silex_drm_schedule_repaint(comp);
         return true;
      }
      int cols = 3;
      double pad = 30.0;
      double cw = ((double)W - pad * 2.0) / (double)cols;
      double ch = 132.0;
      double gy = dock_y + 88.0;
      int col = (int)((x - pad) / cw);
      int row = (int)((y - gy) / ch);
      if (col >= 0 && col < cols && row >= 0 && row < 4) {
         int idx = row * cols + col;
         if (idx >= 0 && idx < comp->dock_count) {
            launch_dock_app(comp, &comp->dock_apps[idx]);
            return true;
         }
      }
      return true;
   }

   /* 4. L1 Overview (Task Switcher) */
   if (comp->overview_active) {
      struct silex_surface *cards[16];
      int n = 0;
      if (comp->l0_surface && comp->l0_surface->mapped)
         cards[n++] = comp->l0_surface;
      struct silex_surface *s;
      wl_list_for_each(s, &comp->surfaces, link) {
         if (s->mapped && s->xdg_toplevel_res && !s->is_popup && !s->parent_toplevel &&
             s->layer == SILEX_LAYER_L1_APP && n < 16)
            cards[n++] = s;
      }
      double pad = 28.0;
      double cw = ((double)W - pad * 3.0) * 0.5;
      double ch = 420.0;
      double gy = (double)top + 96.0;
      for (int i = 0; i < n; i++) {
         int col = i % 2, row = i / 2;
         double cx = pad + col * (cw + pad);
         double cy = gy + row * (ch + pad);
         if (x >= cx && x <= cx + cw && y >= cy && y <= cy + ch) {
            /* Top-right close [X] button on L1 cards (never L0) */
            if (cards[i]->layer == SILEX_LAYER_L1_APP &&
                x >= cx + cw - 68.0 && y <= cy + 68.0) {
               silex_shell_close_surface(cards[i]);
               silex_drm_schedule_repaint(comp);
               return true;
            }
            comp->overview_active = false;
            silex_shell_set_focus(comp, cards[i]);
            silex_shell_relayout(comp);
            return true;
         }
      }
      comp->overview_active = false;
      silex_drm_schedule_repaint(comp);
      return true;
   }

   return false;
}

bool
silex_shell_ui_touch_motion(struct silex_compositor *comp, double x, double y)
{
   (void)x;
   if ((comp->dragging_brightness || comp->dragging_volume) && comp->l3_mode == SILEX_L3_CONTROL) {
      double r2y = (double)comp->safe_area.top_px + 14.0 + 384.0;
      double r2h = 284.0;
      double frac = (r2y + r2h - y) / r2h;
      if (frac < 0.0) frac = 0.0;
      if (frac > 1.0) frac = 1.0;
      int pct = (int)(frac * 100.0 + 0.5);
      if (comp->dragging_brightness)
         silex_shell_set_brightness(comp, pct);
      else
         silex_shell_set_volume(comp, pct, false);
      return true;
   }
   return (comp->l3_mode != SILEX_L3_NONE || comp->overview_active || comp->power_menu_active);
}

bool
silex_shell_ui_touch_up(struct silex_compositor *comp, double x, double y)
{
   (void)x; (void)y;
   if (comp->dragging_brightness || comp->dragging_volume) {
      comp->dragging_brightness = false;
      comp->dragging_volume = false;
      return true;
   }
   return (comp->l3_mode != SILEX_L3_NONE || comp->overview_active || comp->power_menu_active);
}

/* =========================================================================
 * Init / Fini
 * ========================================================================= */
void
silex_shell_ui_init(struct silex_compositor *comp)
{
   comp->notif_fd = -1;
   comp->telemetry.battery_pct = -1;
   comp->telemetry.volume_pct = 65;
   int loaded_theme = m3_theme_load_idx(NULL);
   comp->theme_idx = (loaded_theme >= 0) ? loaded_theme : 0;
   m3_theme_save_idx(comp->theme_idx);
   silex_shell_poll_telemetry(comp);
   silex_shell_set_bl_power(comp, 0);
   scan_desktop_apps(comp);

   /* Seed 1 welcome notification so Notification Center is immediately testable */
   push_notif(comp, "Silex Material You", "Pull top-right to switch Dynamic Color themes or adjust volume.");

   comp->telemetry_timer = wl_event_loop_add_timer(comp->loop, telemetry_timer_cb, comp);
   wl_event_source_timer_update(comp->telemetry_timer, 5000);

   /* Android-style 60s auto-sleep timer (50s dim -> 60s sleep) */
   comp->idle_timer = wl_event_loop_add_timer(comp->loop, idle_timer_cb, comp);
   silex_shell_note_activity(comp);

   /* Notification Unix DGRAM socket */
   const char *rdir = getenv("XDG_RUNTIME_DIR");
   if (!rdir) rdir = "/tmp";
   struct sockaddr_un sun = { 0 };
   sun.sun_family = AF_UNIX;
   snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", rdir, SILEX_NOTIFY_SOCK_NAME);
   unlink(sun.sun_path);
   comp->notif_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
   if (comp->notif_fd >= 0 && bind(comp->notif_fd, (struct sockaddr *)&sun, sizeof(sun)) == 0) {
      comp->notif_src = wl_event_loop_add_fd(comp->loop, comp->notif_fd, WL_EVENT_READABLE, notif_fd_cb, comp);
      fprintf(stderr, "[silex-ui] notify socket ready: %s\n", sun.sun_path);
   }
}

void
silex_shell_ui_fini(struct silex_compositor *comp)
{
   volume_worker_stop();
   backlight_worker_stop();
   if (comp->idle_timer) wl_event_source_remove(comp->idle_timer);
   if (comp->telemetry_timer) wl_event_source_remove(comp->telemetry_timer);
   if (comp->notif_src) wl_event_source_remove(comp->notif_src);
   if (comp->notif_fd >= 0) close(comp->notif_fd);
}
