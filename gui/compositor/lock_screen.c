#define _GNU_SOURCE
#include <ctype.h>
#include <dlfcn.h>
#include <linux/input-event-codes.h>
#include <shadow.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "silex.h"

typedef char *(*crypt_fn_t)(const char *phrase, const char *setting);

static bool
verify_shadow_pin(const char *user, const char *pin)
{
   static crypt_fn_t fn_crypt = NULL;
   if (!fn_crypt) {
      void *h = dlopen("libcrypt.so.1", RTLD_LAZY);
      if (!h) h = dlopen("libcrypt.so.2", RTLD_LAZY);
      if (h) fn_crypt = (crypt_fn_t)dlsym(h, "crypt");
   }
   if (!fn_crypt)
      return false;
   struct spwd *sp = getspnam(user);
   if (!sp || !sp->sp_pwdp || sp->sp_pwdp[0] == '\0')
      return false;
   char *hashed = fn_crypt(pin, sp->sp_pwdp);
   return (hashed != NULL && strcmp(hashed, sp->sp_pwdp) == 0);
}

void
silex_lock_init(struct silex_compositor *comp)
{
   struct silex_lock *lk = &comp->lock;
   memset(lk, 0, sizeof(*lk));
   lk->pressed_key = -1;
   lk->pin_target_len = 6;

   FILE *f = fopen("/etc/silex-pin-len", "r");
   if (f) {
      int n = 0;
      if (fscanf(f, "%d", &n) == 1 && n >= 4 && n <= 8)
         lk->pin_target_len = n;
      fclose(f);
   }
}

void
silex_lock_engage(struct silex_compositor *comp)
{
   if (comp->is_locked) return;
   comp->is_locked = true;
   comp->lock_alpha = 1.0f;
   comp->lock_vel = 0.0f;
   comp->l3_mode = SILEX_L3_NONE;
   comp->overview_active = false;
   comp->dragging_brightness = false;
   comp->lock.pin_mode = false;
   comp->lock.pin_len = 0;
   comp->lock.pin_buf[0] = '\0';
   comp->lock.pressed_key = -1;
   comp->lock.press_until_ms = 0;
   comp->lock.swiping = false;
   comp->lock.swipe_offset = 0.0f;

   /* Cancel all active client touches so nothing leaks through */
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (s->layer != SILEX_LAYER_L5_LOCK)
         silex_input_cancel_surface_touches(comp, s);
   }
   silex_shell_poll_telemetry(comp);
   silex_drm_schedule_repaint(comp);
}

static void
lock_try_digit(struct silex_compositor *comp, char digit)
{
   struct silex_lock *lk = &comp->lock;
   uint32_t now = silex_now_msec();
   if (lk->lockout_until_ms && now < lk->lockout_until_ms) {
      silex_drm_schedule_repaint(comp);
      return;
   }
   lk->lockout_until_ms = 0;

   int target_len = (lk->pin_target_len >= 4 && lk->pin_target_len <= 8) ? lk->pin_target_len : 6;
   if (lk->pin_len < target_len && lk->pin_len < (int)sizeof(lk->pin_buf) - 1) {
      lk->dot_pop_ms[lk->pin_len] = now;
      lk->pin_buf[lk->pin_len++] = digit;
      lk->pin_buf[lk->pin_len] = '\0';
   }

   if (lk->pin_len == target_len) {
      if (verify_shadow_pin("dandelion", lk->pin_buf)) {
         /* Unlock with smooth spring fade-out animation (keep pin_mode=true during fade so PIN keypad fades out cleanly without flashing clock!) */
         lk->fail_count = 0;
         lk->pin_len = 0;
         lk->pin_buf[0] = '\0';
         comp->is_locked = false;
         comp->lock_alpha = 1.0f;
         comp->lock_vel = -2.2f;
         silex_shell_note_activity(comp);
         silex_shell_relayout(comp);
         silex_drm_schedule_repaint(comp);
      } else {
         /* Wrong PIN */
         lk->fail_count++;
         lk->pin_len = 0;
         lk->pin_buf[0] = '\0';
         lk->error_flash_ms = now + 800U;
         if (lk->fail_count >= 5) {
            lk->lockout_until_ms = now + 15000U;
            lk->fail_count = 0;
         }
         silex_drm_schedule_repaint(comp);
      }
   } else {
      silex_drm_schedule_repaint(comp);
   }
}

void
silex_lock_touch_down(struct silex_compositor *comp, double x, double y)
{
   struct silex_lock *lk = &comp->lock;
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;

   if (!lk->pin_mode) {
      /* Tap on Lock Screen Notification pill opens Notification Center directly! */
      if (comp->notif_count > 0 &&
          x >= (double)W * 0.5 - 170.0 && x <= (double)W * 0.5 + 170.0 &&
          y >= 710.0 && y <= 776.0) {
         comp->l3_mode = SILEX_L3_NOTIF;
         silex_drm_schedule_repaint(comp);
         return;
      }
      lk->swiping = true;
      lk->swipe_start_y = y;
      lk->swipe_offset = 0.0f;
      return;
   }

   /* 3x4 PIN keypad geometry (must match gl_renderer.c draw_lock_screen) */
   double pad_x = 72.0;
   double gx = pad_x;
   double gw = (double)W - pad_x * 2.0;
   double cw = gw / 3.0;
   double ch = 152.0;
   double gy = (double)H - 4.0 * ch - 120.0;

   if (x >= gx && x <= gx + gw && y >= gy && y <= gy + 4.0 * ch) {
      int col = (int)((x - gx) / cw);
      int row = (int)((y - gy) / ch);
      if (col >= 0 && col < 3 && row >= 0 && row < 4) {
         int idx = row * 3 + col;
         lk->pressed_key = idx;
         lk->press_until_ms = silex_now_msec() + 180U;
         if (idx < 9) {
            lock_try_digit(comp, (char)('1' + idx));
         } else if (idx == 9) {
            /* Back to clock screen */
            lk->pin_mode = false;
            lk->pin_len = 0;
            lk->pin_buf[0] = '\0';
            silex_drm_schedule_repaint(comp);
         } else if (idx == 10) {
            lock_try_digit(comp, '0');
         } else if (idx == 11) {
            /* Backspace */
            if (lk->pin_len > 0) {
               lk->pin_buf[--lk->pin_len] = '\0';
               silex_drm_schedule_repaint(comp);
            }
         }
      }
   }
}

void
silex_lock_touch_motion(struct silex_compositor *comp, double x, double y)
{
   (void)x;
   struct silex_lock *lk = &comp->lock;
   if (!lk->pin_mode && lk->swiping) {
      double dy = lk->swipe_start_y - y;
      if (dy < 0.0) dy = 0.0;
      /* Soft rubber-band curve for natural Android/iOS swipe-to-unlock feel */
      float raw = (float)(dy / 260.0);
      if (raw > 1.0f) raw = 1.0f + (raw - 1.0f) * 0.25f;
      if (raw > 1.25f) raw = 1.25f;
      lk->swipe_offset = raw;
      silex_drm_schedule_repaint(comp);
   }
}

void
silex_lock_touch_up(struct silex_compositor *comp, double x, double y)
{
   (void)x; (void)y;
   struct silex_lock *lk = &comp->lock;
   if (!lk->pin_mode && lk->swiping) {
      lk->swiping = false;
      if (lk->swipe_offset >= 0.38f) {
         lk->pin_mode = true;
         lk->pin_len = 0;
         lk->pin_buf[0] = '\0';
         lk->swipe_offset = 0.0f;
      }
      /* If < 0.38f, leave swipe_offset > 0 so spring animation rebounds smoothly to 0! */
      silex_drm_schedule_repaint(comp);
   }
}

void
silex_lock_handle_key(struct silex_compositor *comp, uint32_t keycode, bool pressed)
{
   if (!pressed) return;
   struct silex_lock *lk = &comp->lock;
   if (!lk->pin_mode) {
      if (keycode == KEY_SPACE || keycode == KEY_ENTER) {
         lk->pin_mode = true;
         silex_drm_schedule_repaint(comp);
      }
      return;
   }
   if (keycode >= KEY_1 && keycode <= KEY_9)
      lock_try_digit(comp, (char)('1' + (keycode - KEY_1)));
   else if (keycode == KEY_0)
      lock_try_digit(comp, '0');
   else if (keycode == KEY_BACKSPACE && lk->pin_len > 0) {
      lk->pin_buf[--lk->pin_len] = '\0';
      silex_drm_schedule_repaint(comp);
   } else if (keycode == KEY_ESC) {
      lk->pin_mode = false;
      lk->pin_len = 0;
      lk->pin_buf[0] = '\0';
      silex_drm_schedule_repaint(comp);
   }
}
