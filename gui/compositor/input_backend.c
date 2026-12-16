#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <linux/input-event-codes.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include "silex.h"

/* =========================================================================
 * libinput open/close restricted callbacks
 * ========================================================================= */
static int
open_restricted(const char *path, int flags, void *user_data)
{
   (void)user_data;
   int fd = open(path, flags);
   return fd < 0 ? -errno : fd;
}

static void
close_restricted(int fd, void *user_data)
{
   (void)user_data;
   close(fd);
}

static const struct libinput_interface g_li_iface = {
   .open_restricted = open_restricted,
   .close_restricted = close_restricted,
};

/* =========================================================================
 * Unified coordinate transform (matching GLES NDC mapping)
 * ========================================================================= */
static void
transform_touch_xy(const struct silex_transform *tr, double raw_x, double raw_y,
                   double *out_x, double *out_y)
{
   switch (tr->rotation) {
   case 90:
      *out_x = raw_y;
      *out_y = (double)tr->phys_w - raw_x;
      break;
   case 180:
      *out_x = (double)tr->phys_w - raw_x;
      *out_y = (double)tr->phys_h - raw_y;
      break;
   case 270:
      *out_x = (double)tr->phys_h - raw_y;
      *out_y = raw_x;
      break;
   default: /* 0 deg portrait */
      *out_x = raw_x;
      *out_y = raw_y;
      break;
   }
}

/* =========================================================================
 * XKB keymap & wl_keyboard forwarding
 * ========================================================================= */
void
silex_input_send_keymap(struct silex_compositor *comp, struct wl_resource *kbd_res)
{
   struct silex_input *in = &comp->input;
   if (!in->keymap_str || in->keymap_len == 0)
      return;
   int fd = memfd_create("silex-xkb-keymap", MFD_CLOEXEC);
   if (fd < 0)
      return;
   if (write(fd, in->keymap_str, in->keymap_len) == (ssize_t)in->keymap_len) {
      wl_keyboard_send_keymap(kbd_res, WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1, fd, (uint32_t)in->keymap_len);
   }
   close(fd);
}

static void
send_modifiers_to_focused(struct silex_compositor *comp, uint32_t depressed, uint32_t latched,
                          uint32_t locked, uint32_t group)
{
   if (!comp->focused_surface)
      return;
   struct wl_client *fc = wl_resource_get_client(comp->focused_surface->res);
   struct silex_client_res *kr;
   wl_list_for_each(kr, &comp->input.keyboards, link) {
      if (wl_resource_get_client(kr->res) == fc) {
         wl_keyboard_send_modifiers(kr->res, ++comp->serial, depressed, latched, locked, group);
      }
   }
}

void
silex_input_send_key(struct silex_compositor *comp, uint32_t keycode, uint32_t state,
                     uint32_t mods_override, bool use_override)
{
   struct silex_input *in = &comp->input;
   uint32_t time_ms = silex_now_msec();

   if (!use_override && in->xkb_state) {
      xkb_state_update_key(in->xkb_state, keycode + 8,
                           state ? XKB_KEY_DOWN : XKB_KEY_UP);
   }

   if (!comp->focused_surface)
      return;

   uint32_t depressed = 0, latched = 0, locked = 0, group = 0;
   if (use_override) {
      /* Standard XKB modifier bitmasks: Shift=1, Control=4, Mod1(Alt)=8 */
      if (mods_override & 1U) depressed |= (1U << 0); /* Shift */
      if (mods_override & 2U) depressed |= (1U << 2); /* Control */
      if (mods_override & 4U) depressed |= (1U << 3); /* Alt/Mod1 */
   } else if (in->xkb_state) {
      depressed = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_DEPRESSED);
      latched   = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_LATCHED);
      locked    = xkb_state_serialize_mods(in->xkb_state, XKB_STATE_MODS_LOCKED);
      group     = xkb_state_serialize_layout(in->xkb_state, XKB_STATE_LAYOUT_EFFECTIVE);
   }

   struct wl_client *fc = wl_resource_get_client(comp->focused_surface->res);
   struct silex_client_res *kr;
   wl_list_for_each(kr, &in->keyboards, link) {
      if (wl_resource_get_client(kr->res) == fc) {
         wl_keyboard_send_modifiers(kr->res, ++comp->serial, depressed, latched, locked, group);
         wl_keyboard_send_key(kr->res, ++comp->serial, time_ms, keycode,
                              state ? WL_KEYBOARD_KEY_STATE_PRESSED : WL_KEYBOARD_KEY_STATE_RELEASED);
      }
   }
}

/* =========================================================================
 * wl_touch helpers (with mandatory wl_touch.cancel on grab/switch/destroy)
 * ========================================================================= */
static void
send_touch_cancel_to_client(struct silex_compositor *comp, struct wl_client *client)
{
   struct silex_client_res *tr;
   wl_list_for_each(tr, &comp->input.touches, link) {
      if (wl_resource_get_client(tr->res) == client)
         wl_touch_send_cancel(tr->res);
   }
}

void
silex_input_cancel_surface_touches(struct silex_compositor *comp, struct silex_surface *surf)
{
   if (!surf)
      return;
   bool cancelled = false;
   for (int i = 0; i < SILEX_MAX_TOUCH_SLOTS; i++) {
      struct silex_touch_slot *sl = &comp->input.slots[i];
      if (sl->active && sl->target == surf) {
         sl->target = NULL;
         cancelled = true;
      }
   }
   if (cancelled)
      send_touch_cancel_to_client(comp, wl_resource_get_client(surf->res));
}

static double
surface_touch_scale(const struct silex_compositor *comp, const struct silex_surface *surf)
{
   if (surf->layer != SILEX_LAYER_L1_APP || comp->transform.phys_w == 0)
      return 1.0;
   uint32_t ref_w = 360U;
   if (surf->is_popup && surf->popup_parent && surf->popup_parent->configured_w > 0)
      ref_w = surf->popup_parent->configured_w;
   else if (!surf->is_popup && surf->configured_w > 0)
      ref_w = surf->configured_w;
   return (double)ref_w / (double)comp->transform.phys_w;
}

static void
send_touch_down_to_surface(struct silex_compositor *comp, struct silex_surface *surf,
                           uint32_t time_ms, int32_t slot_id, double px, double py)
{
   if (!surf) return;
   struct wl_client *c = wl_resource_get_client(surf->res);
   double sc = surface_touch_scale(comp, surf);
   wl_fixed_t sx = wl_fixed_from_double((px - (double)surf->x) * sc);
   wl_fixed_t sy = wl_fixed_from_double((py - (double)surf->y) * sc);
   struct silex_client_res *tr;
   wl_list_for_each(tr, &comp->input.touches, link) {
      if (wl_resource_get_client(tr->res) == c) {
         wl_touch_send_down(tr->res, ++comp->serial, time_ms, surf->res, slot_id, sx, sy);
         wl_touch_send_frame(tr->res);
      }
   }
}

static void
send_touch_motion_to_surface(struct silex_compositor *comp, struct silex_surface *surf,
                             uint32_t time_ms, int32_t slot_id, double px, double py)
{
   if (!surf) return;
   struct wl_client *c = wl_resource_get_client(surf->res);
   double sc = surface_touch_scale(comp, surf);
   wl_fixed_t sx = wl_fixed_from_double((px - (double)surf->x) * sc);
   wl_fixed_t sy = wl_fixed_from_double((py - (double)surf->y) * sc);
   struct silex_client_res *tr;
   wl_list_for_each(tr, &comp->input.touches, link) {
      if (wl_resource_get_client(tr->res) == c) {
         wl_touch_send_motion(tr->res, time_ms, slot_id, sx, sy);
         wl_touch_send_frame(tr->res);
      }
   }
}

static void
send_touch_up_to_surface(struct silex_compositor *comp, struct silex_surface *surf,
                         uint32_t time_ms, int32_t slot_id)
{
   if (!surf) return;
   struct wl_client *c = wl_resource_get_client(surf->res);
   struct silex_client_res *tr;
   wl_list_for_each(tr, &comp->input.touches, link) {
      if (wl_resource_get_client(tr->res) == c) {
         wl_touch_send_up(tr->res, ++comp->serial, time_ms, slot_id);
         wl_touch_send_frame(tr->res);
      }
   }
}

/* =========================================================================
 * Phase 2/3 Gesture Actions (Onion-Peel Back, L4 3-Key Nav, Top Pull-Down)
 * ========================================================================= */
static void
trigger_edge_back(struct silex_compositor *comp)
{
   /* Priority: L3 Overlay -> L2 Keyboard -> L1 App (XF86Back) -> L0 (swallow!) */
   if (comp->l3_mode != SILEX_L3_NONE) {
      comp->l3_mode = SILEX_L3_NONE;
      silex_drm_schedule_repaint(comp);
      fprintf(stderr, "[silex-gest] Edge back -> closed L3 overlay\n");
      return;
   }
   if (comp->kbd_visible) {
      silex_shell_set_kbd_visible(comp, false);
      fprintf(stderr, "[silex-gest] Edge back -> hid L2 keyboard\n");
      return;
   }
   if (comp->focused_surface && comp->focused_surface->layer == SILEX_LAYER_L1_APP) {
      /* Translate to KEY_BACK (158) */
      silex_input_send_key(comp, KEY_BACK, 1, 0, false);
      silex_input_send_key(comp, KEY_BACK, 0, 0, false);
      fprintf(stderr, "[silex-gest] Edge back -> sent KEY_BACK to L1\n");
      return;
   }
   /* L0 terminal: explicitly swallow per SOP 2.3 (never close tabs via edge swipe!) */
}

static void
handle_navbar_release(struct silex_compositor *comp, int key, uint32_t held_ms)
{
   uint32_t now = silex_now_msec();
   comp->power_menu_active = false;
   if (key == 0) {
      /* Left [Overview]: short=toggle overview, double-tap=quick switch, long=kill L1 */
      if (held_ms >= 600) {
         if (comp->focused_surface && comp->focused_surface->layer == SILEX_LAYER_L1_APP) {
            fprintf(stderr, "[silex-nav] Long Overview -> closing foreground L1\n");
            wl_client_destroy(wl_resource_get_client(comp->focused_surface->res));
         }
      } else if (now - comp->input.last_overview_tap_ms < 320) {
         comp->input.last_overview_tap_ms = 0;
         comp->overview_active = false;
         silex_shell_alt_tab(comp);
      } else {
         comp->input.last_overview_tap_ms = now;
         comp->l3_mode = SILEX_L3_NONE;
         comp->overview_active = !comp->overview_active;
         if (comp->overview_active)
            silex_shell_set_kbd_visible(comp, false);
         silex_drm_schedule_repaint(comp);
      }
   } else if (key == 1) {
      /* Center [Home]: single tap ONLY -> close L3/Overview & return to L0 Terminal */
      (void)held_ms;
      comp->l3_mode = SILEX_L3_NONE;
      comp->overview_active = false;
      if (comp->l0_surface)
         silex_shell_set_focus(comp, comp->l0_surface);
      silex_drm_schedule_repaint(comp);
   } else if (key == 2) {
      /* Right [Dock]: short=toggle L3 Dock */
      comp->overview_active = false;
      comp->l3_mode = (comp->l3_mode == SILEX_L3_DOCK) ? SILEX_L3_NONE : SILEX_L3_DOCK;
      silex_drm_schedule_repaint(comp);
   }
}

/* =========================================================================
 * libinput event dispatch
 * ========================================================================= */
static struct silex_touch_slot *
find_slot(struct silex_input *in, int32_t id, bool alloc)
{
   for (int i = 0; i < SILEX_MAX_TOUCH_SLOTS; i++)
      if (in->slots[i].active && in->slots[i].id == id)
         return &in->slots[i];
   if (!alloc)
      return NULL;
   for (int i = 0; i < SILEX_MAX_TOUCH_SLOTS; i++) {
      if (!in->slots[i].active) {
         memset(&in->slots[i], 0, sizeof(in->slots[i]));
         in->slots[i].active = true;
         in->slots[i].id = id;
         in->slots[i].navbar_key = -1;
         return &in->slots[i];
      }
   }
   return NULL;
}

static void
handle_touch_down(struct silex_compositor *comp, struct libinput_event_touch *tev)
{
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   double raw_x = libinput_event_touch_get_x_transformed(tev, W);
   double raw_y = libinput_event_touch_get_y_transformed(tev, H);
   double x, y;
   transform_touch_xy(&comp->transform, raw_x, raw_y, &x, &y);

   int32_t id = libinput_event_touch_get_seat_slot(tev);
   uint32_t now = libinput_event_touch_get_time(tev);

   /* Android-style Double-Tap-to-Wake (DT2W) when display is powered OFF */
   if (!comp->drm.powered_on) {
      uint32_t dt = now - comp->input.dt2w_last_ms;
      double dist = hypot(x - comp->input.dt2w_last_x, y - comp->input.dt2w_last_y);
      if (comp->input.dt2w_last_ms && dt >= 40U && dt <= 380U && dist <= 120.0) {
         comp->input.dt2w_last_ms = 0;
         silex_lock_engage(comp);
         silex_drm_set_power(comp, true);
         fprintf(stderr, "[silex-input] Double-Tap-to-Wake triggered\n");
      } else {
         comp->input.dt2w_last_ms = now;
         comp->input.dt2w_last_x = x;
         comp->input.dt2w_last_y = y;
      }
      return;
   }

   /* Any touch resets Android-style 60s auto-sleep timer */
   silex_shell_note_activity(comp);

   struct silex_touch_slot *sl = find_slot(&comp->input, id, true);
   if (!sl)
      return;
   sl->x = sl->start_x = x;
   sl->y = sl->start_y = y;
   sl->start_ms = now;

   /* 1. Bottom L4 Nav Bar (ABSOLUTE HIGHEST PRIORITY when unlocked — works over everything!) */
   if (!comp->is_locked && y >= (double)(H - comp->safe_area.bottom_px)) {
      sl->gesture = SILEX_GEST_NAVBAR;
      sl->navbar_key = (int)(x * 3.0 / (double)W);
      if (sl->navbar_key < 0) sl->navbar_key = 0;
      if (sl->navbar_key > 2) sl->navbar_key = 2;
      comp->input.pressed_nav_key = sl->navbar_key;
      silex_drm_schedule_repaint(comp);
      return;
   }

   /* Power Menu sits above all content/overlays */
   if (comp->power_menu_active) {
      silex_shell_ui_touch_down(comp, x, y);
      return;
   }

   /* Touch-draggable Floating Volume HUD */
   if (silex_shell_vol_hud_hit(comp, x, y)) {
      comp->dragging_vol_hud = true;
      silex_shell_vol_hud_drag(comp, y);
      return;
   }

   /* Top Status Bar dual pull-down hotzone (works even on Lock Screen! left 40% / right 60%) */
   if (y < (double)comp->safe_area.top_px + 12.0) {
      sl->gesture = (x < (double)W * 0.40) ? SILEX_GEST_TOP_LEFT : SILEX_GEST_TOP_RIGHT;
      return;
   }

   if (comp->is_locked) {
      if (comp->l3_mode != SILEX_L3_NONE) {
         double edge_px = 20.0 * (double)comp->transform.scale;
         if (x < edge_px) {
            sl->gesture = SILEX_GEST_EDGE_LEFT;
            return;
         }
         if (x > (double)W - edge_px) {
            sl->gesture = SILEX_GEST_EDGE_RIGHT;
            return;
         }
         silex_shell_ui_touch_down(comp, x, y);
         return;
      }
      /* Locked: forward to external L5 surface if present, else built-in L5 lock screen */
      struct silex_surface *s = silex_shell_surface_at(comp, x, y);
      if (s && s->layer == SILEX_LAYER_L5_LOCK) {
         sl->target = s;
         send_touch_down_to_surface(comp, s, now, id, x, y);
      } else {
         silex_lock_touch_down(comp, x, y);
      }
      return;
   }

   /* 3. Left / Right Edge-Swipe Back (disabled in L2 keyboard band!) */
   double edge_px = 20.0 * (double)comp->transform.scale;
   double kbd_top_y = (double)(H - comp->safe_area.bottom_px - (comp->kbd_visible ? comp->safe_area.kbd_px : 0));
   if (y < kbd_top_y) {
      if (x < edge_px) {
         sl->gesture = SILEX_GEST_EDGE_LEFT;
         return;
      }
      if (x > (double)W - edge_px) {
         sl->gesture = SILEX_GEST_EDGE_RIGHT;
         return;
      }
   }

   /* 3.5. L3 Overlays & L1 Overview UI intercept */
   if (comp->l3_mode != SILEX_L3_NONE || comp->overview_active) {
      silex_shell_ui_touch_down(comp, x, y);
      return;
   }

   /* 4. Normal surface hit-test & forward */
   struct silex_surface *s = silex_shell_surface_at(comp, x, y);
   if (s) {
      sl->target = s;
      /* Focus L0/L1 on tap (never steal keyboard focus for L2 keyboard or overwrite active_l1 with xdg_popup!) */
      if (s->layer == SILEX_LAYER_L0_TERMINAL || (s->layer == SILEX_LAYER_L1_APP && !s->is_popup))
         silex_shell_set_focus(comp, s);
      send_touch_down_to_surface(comp, s, now, id, x, y);
   }
}

static void
handle_touch_motion(struct silex_compositor *comp, struct libinput_event_touch *tev)
{
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   double raw_x = libinput_event_touch_get_x_transformed(tev, W);
   double raw_y = libinput_event_touch_get_y_transformed(tev, H);
   double x, y;
   transform_touch_xy(&comp->transform, raw_x, raw_y, &x, &y);

   int32_t id = libinput_event_touch_get_seat_slot(tev);
   uint32_t now = libinput_event_touch_get_time(tev);
   struct silex_touch_slot *sl = find_slot(&comp->input, id, false);
   if (!sl)
      return;
   sl->x = x;
   sl->y = y;

   double dx = x - sl->start_x;
   double dy = y - sl->start_y;
   double thresh = 44.0 * (double)comp->transform.scale;

   if (!sl->gesture_fired) {
      if (sl->gesture == SILEX_GEST_TOP_LEFT && dy > thresh) {
         sl->gesture_fired = true;
         comp->l3_mode = (comp->l3_mode == SILEX_L3_NOTIF) ? SILEX_L3_NONE : SILEX_L3_NOTIF;
         silex_drm_schedule_repaint(comp);
         return;
      }
      if (sl->gesture == SILEX_GEST_TOP_RIGHT && dy > thresh) {
         sl->gesture_fired = true;
         comp->overview_active = false;
         comp->l3_mode = (comp->l3_mode == SILEX_L3_CONTROL) ? SILEX_L3_NONE : SILEX_L3_CONTROL;
         if (comp->l3_mode == SILEX_L3_CONTROL)
            silex_shell_poll_telemetry(comp);
         silex_drm_schedule_repaint(comp);
         return;
      }
      if (sl->gesture == SILEX_GEST_EDGE_LEFT) {
         if (dx > 0.0) {
            comp->back_edge_side = -1;
            comp->back_edge_y = (float)y;
            comp->back_edge_prog = (float)(dx / thresh);
            if (comp->back_edge_prog > 1.0f) comp->back_edge_prog = 1.0f;
            silex_drm_schedule_repaint(comp);
         }
         if (dx > thresh && fabs(dx) > fabs(dy)) {
            sl->gesture_fired = true;
            comp->back_edge_side = 0;
            comp->back_edge_prog = 0.0f;
            trigger_edge_back(comp);
            return;
         }
         return;
      }
      if (sl->gesture == SILEX_GEST_EDGE_RIGHT) {
         if (-dx > 0.0) {
            comp->back_edge_side = 1;
            comp->back_edge_y = (float)y;
            comp->back_edge_prog = (float)(-dx / thresh);
            if (comp->back_edge_prog > 1.0f) comp->back_edge_prog = 1.0f;
            silex_drm_schedule_repaint(comp);
         }
         if (-dx > thresh && fabs(dx) > fabs(dy)) {
            sl->gesture_fired = true;
            comp->back_edge_side = 0;
            comp->back_edge_prog = 0.0f;
            trigger_edge_back(comp);
            return;
         }
         return;
      }
   }

   if (comp->power_menu_active)
      return;

   if (comp->dragging_vol_hud) {
      silex_shell_note_activity(comp);
      silex_shell_vol_hud_drag(comp, y);
      return;
   }

   if (sl->gesture == SILEX_GEST_NAVBAR)
      return;

   if (comp->dragging_brightness || comp->dragging_volume ||
       comp->l3_mode != SILEX_L3_NONE || comp->overview_active) {
      silex_shell_ui_touch_motion(comp, x, y);
      return;
   }

   if (comp->is_locked && !sl->target) {
      silex_lock_touch_motion(comp, x, y);
      return;
   }

   if (sl->target)
      send_touch_motion_to_surface(comp, sl->target, now, id, x, y);
}

static void
handle_touch_up(struct silex_compositor *comp, struct libinput_event_touch *tev)
{
   int32_t id = libinput_event_touch_get_seat_slot(tev);
   uint32_t now = libinput_event_touch_get_time(tev);
   struct silex_touch_slot *sl = find_slot(&comp->input, id, false);
   if (!sl)
      return;

   if (sl->gesture == SILEX_GEST_NAVBAR) {
      comp->input.pressed_nav_key = -1;
      if (!sl->gesture_fired) {
         uint32_t held = (now >= sl->start_ms) ? (now - sl->start_ms) : 0;
         handle_navbar_release(comp, sl->navbar_key, held);
      }
      silex_drm_schedule_repaint(comp);
   } else if (comp->power_menu_active) {
      silex_shell_ui_touch_up(comp, sl->x, sl->y);
   } else if (comp->dragging_vol_hud) {
      comp->dragging_vol_hud = false;
   } else if (sl->gesture == SILEX_GEST_TOP_LEFT || sl->gesture == SILEX_GEST_TOP_RIGHT) {
      /* Release of top pull-down gesture: do not pass through to lock screen or L3 */
   } else if (comp->dragging_brightness || comp->dragging_volume ||
              comp->l3_mode != SILEX_L3_NONE || comp->overview_active) {
      silex_shell_ui_touch_up(comp, sl->x, sl->y);
   } else if (comp->is_locked && !sl->target) {
      silex_lock_touch_up(comp, sl->x, sl->y);
   } else if (sl->target) {
      send_touch_up_to_surface(comp, sl->target, now, id);
   }
   if (comp->back_edge_side != 0) {
      comp->back_edge_side = 0;
      comp->back_edge_prog = 0.0f;
      silex_drm_schedule_repaint(comp);
   }
   sl->active = false;
   sl->target = NULL;
}

static int
power_long_press_cb(void *data)
{
   struct silex_compositor *comp = data;
   if (comp->input.power_held) {
      comp->input.power_menu_triggered = true;
      comp->power_menu_active = true;
      comp->l3_mode = SILEX_L3_NONE;
      comp->overview_active = false;
      if (!comp->drm.powered_on)
         silex_drm_set_power(comp, true);
      silex_drm_schedule_repaint(comp);
      fprintf(stderr, "[silex-input] Long-press Power -> Power Menu opened\n");
   }
   return 0;
}

static void
handle_hw_key(struct silex_compositor *comp, struct libinput_event_keyboard *kev)
{
   uint32_t code = libinput_event_keyboard_get_key(kev);
   enum libinput_key_state st = libinput_event_keyboard_get_key_state(kev);
   bool pressed = (st == LIBINPUT_KEY_STATE_PRESSED);

   if (code == KEY_POWER) {
      if (pressed) {
         comp->input.power_held = true;
         comp->input.power_menu_triggered = false;
         if (comp->input.power_timer)
            wl_event_source_timer_update(comp->input.power_timer, 650);
      } else {
         comp->input.power_held = false;
         if (comp->input.power_timer)
            wl_event_source_timer_update(comp->input.power_timer, 0);
         if (!comp->input.power_menu_triggered) {
            if (comp->power_menu_active) {
               comp->power_menu_active = false;
               silex_drm_schedule_repaint(comp);
            } else {
               bool waking = !comp->drm.powered_on;
               if (waking)
                  silex_lock_engage(comp);
               silex_drm_set_power(comp, waking);
            }
         }
      }
      return;
   }
   if (code == KEY_WAKEUP && pressed && !comp->drm.powered_on) {
      silex_lock_engage(comp);
      silex_drm_set_power(comp, true);
      return;
   }
   if (code == KEY_VOLUMEUP && pressed) {
      silex_shell_note_activity(comp);
      silex_shell_adjust_volume(comp, +5);
      return;
   }
   if (code == KEY_VOLUMEDOWN && pressed) {
      silex_shell_note_activity(comp);
      silex_shell_adjust_volume(comp, -5);
      return;
   }
   if (pressed && comp->drm.powered_on)
      silex_shell_note_activity(comp);
   if (comp->is_locked) {
      silex_lock_handle_key(comp, code, pressed);
      return;
   }

   silex_input_send_key(comp, code, pressed ? 1 : 0, 0, false);
}

static int
libinput_fd_cb(int fd, uint32_t mask, void *data)
{
   (void)fd; (void)mask;
   struct silex_compositor *comp = data;
   libinput_dispatch(comp->input.li);

   struct libinput_event *ev;
   while ((ev = libinput_get_event(comp->input.li)) != NULL) {
      switch (libinput_event_get_type(ev)) {
      case LIBINPUT_EVENT_TOUCH_DOWN:
         handle_touch_down(comp, libinput_event_get_touch_event(ev));
         break;
      case LIBINPUT_EVENT_TOUCH_MOTION:
         handle_touch_motion(comp, libinput_event_get_touch_event(ev));
         break;
      case LIBINPUT_EVENT_TOUCH_UP:
         handle_touch_up(comp, libinput_event_get_touch_event(ev));
         break;
      case LIBINPUT_EVENT_KEYBOARD_KEY:
         handle_hw_key(comp, libinput_event_get_keyboard_event(ev));
         break;
      default:
         break;
      }
      libinput_event_destroy(ev);
   }
   return 0;
}

/* =========================================================================
 * Virtual Keyboard Unix DGRAM receiver (L2 silex-kbd -> focused client)
 * ========================================================================= */
static int
vkbd_fd_cb(int fd, uint32_t mask, void *data)
{
   (void)mask;
   struct silex_compositor *comp = data;
   struct silex_vkbd_msg msg;
   while (recv(fd, &msg, sizeof(msg), MSG_DONTWAIT) == (ssize_t)sizeof(msg)) {
      if (msg.type == 1) {
         silex_input_send_key(comp, msg.keycode, msg.state, msg.mods, true);
      } else if (msg.type == 2) {
         uint32_t dep = 0;
         if (msg.mods & 1U) dep |= (1U << 0);
         if (msg.mods & 2U) dep |= (1U << 2);
         if (msg.mods & 4U) dep |= (1U << 3);
         send_modifiers_to_focused(comp, dep, 0, 0, 0);
      } else if (msg.type == 3) {
         silex_shell_set_kbd_visible(comp, !comp->kbd_visible);
      }
   }
   return 0;
}

bool
silex_input_init(struct silex_compositor *comp)
{
   struct silex_input *in = &comp->input;
   wl_list_init(&in->touches);
   wl_list_init(&in->keyboards);
   in->pressed_nav_key = -1;
   in->vkbd_fd = -1;

   /* XKB default US keymap */
   in->xkb_ctx = xkb_context_new(XKB_CONTEXT_NO_FLAGS);
   if (in->xkb_ctx) {
      struct xkb_rule_names names = { .layout = "us" };
      in->xkb_keymap = xkb_keymap_new_from_names(in->xkb_ctx, &names, XKB_KEYMAP_COMPILE_NO_FLAGS);
      if (in->xkb_keymap) {
         in->xkb_state = xkb_state_new(in->xkb_keymap);
         in->keymap_str = xkb_keymap_get_as_string(in->xkb_keymap, XKB_KEYMAP_FORMAT_TEXT_V1);
         if (in->keymap_str)
            in->keymap_len = strlen(in->keymap_str) + 1;
      }
   }

   /* libinput udev seat0 */
   in->udev = udev_new();
   if (in->udev) {
      in->li = libinput_udev_create_context(&g_li_iface, comp, in->udev);
      if (in->li && libinput_udev_assign_seat(in->li, "seat0") == 0) {
         in->li_src = wl_event_loop_add_fd(comp->loop, libinput_get_fd(in->li),
                                           WL_EVENT_READABLE, libinput_fd_cb, comp);
         fprintf(stderr, "[silex-input] libinput seat0 ready\n");
      } else {
         fprintf(stderr, "[silex-input] Warning: libinput seat0 unavailable\n");
      }
   }

   /* Virtual keyboard Unix DGRAM socket */
   const char *rdir = getenv("XDG_RUNTIME_DIR");
   if (!rdir) rdir = "/tmp";
   struct sockaddr_un sun = { 0 };
   sun.sun_family = AF_UNIX;
   snprintf(sun.sun_path, sizeof(sun.sun_path), "%s/%s", rdir, SILEX_VKBD_SOCK_NAME);
   unlink(sun.sun_path);
   in->vkbd_fd = socket(AF_UNIX, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
   if (in->vkbd_fd >= 0 && bind(in->vkbd_fd, (struct sockaddr *)&sun, sizeof(sun)) == 0) {
      in->vkbd_src = wl_event_loop_add_fd(comp->loop, in->vkbd_fd, WL_EVENT_READABLE, vkbd_fd_cb, comp);
      fprintf(stderr, "[silex-input] vkbd socket ready: %s\n", sun.sun_path);
   }
   in->power_timer = wl_event_loop_add_timer(comp->loop, power_long_press_cb, comp);
   return true;
}

void
silex_input_fini(struct silex_compositor *comp)
{
   struct silex_input *in = &comp->input;
   if (in->power_timer) wl_event_source_remove(in->power_timer);
   if (in->vkbd_src) wl_event_source_remove(in->vkbd_src);
   if (in->vkbd_fd >= 0) close(in->vkbd_fd);
   if (in->li_src) wl_event_source_remove(in->li_src);
   if (in->li) libinput_unref(in->li);
   if (in->udev) udev_unref(in->udev);
   free(in->keymap_str);
   if (in->xkb_state) xkb_state_unref(in->xkb_state);
   if (in->xkb_keymap) xkb_keymap_unref(in->xkb_keymap);
   if (in->xkb_ctx) xkb_context_unref(in->xkb_ctx);
}
