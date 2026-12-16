#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include "silex.h"
#include "xdg-shell-server-protocol.h"
#include "linux-dmabuf-unstable-v1-server-protocol.h"

uint32_t
silex_now_msec(void)
{
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return (uint32_t)(ts.tv_sec * 1000ULL + ts.tv_nsec / 1000000ULL);
}

/* =========================================================================
 * wl_buffer for imported zwp_linux_dmabuf_v1
 * ========================================================================= */
static void
dmabuf_buffer_destroy_req(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   wl_resource_destroy(res);
}

static const struct wl_buffer_interface dmabuf_buffer_impl = {
   .destroy = dmabuf_buffer_destroy_req,
};

static struct silex_compositor *g_comp_ref = NULL;

static void
dmabuf_buffer_resource_destroy(struct wl_resource *res)
{
   struct silex_dmabuf *db = wl_resource_get_user_data(res);
   if (!db)
      return;
   if (g_comp_ref)
      silex_gl_destroy_dmabuf(g_comp_ref, db);
   silex_drm_dmabuf_destroy_fb(db);
   if (db->fd >= 0)
      close(db->fd);
   free(db);
}

static bool
is_dmabuf_buffer(struct wl_resource *res)
{
   return res && wl_resource_instance_of(res, &wl_buffer_interface, &dmabuf_buffer_impl);
}

/* =========================================================================
 * zwp_linux_buffer_params_v1 & zwp_linux_dmabuf_v1 (v4 with feedback)
 * ========================================================================= */
struct dmabuf_params {
   struct silex_compositor *comp;
   int fd;
   uint32_t offset;
   uint32_t stride;
   uint64_t modifier;
   bool has_plane0;
};

static void
params_destroy(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   wl_resource_destroy(res);
}

static void
params_res_destroy(struct wl_resource *res)
{
   struct dmabuf_params *p = wl_resource_get_user_data(res);
   if (p) {
      if (p->fd >= 0) close(p->fd);
      free(p);
   }
}

static void
params_add(struct wl_client *client, struct wl_resource *res,
           int32_t fd, uint32_t plane_idx, uint32_t offset, uint32_t stride,
           uint32_t modifier_hi, uint32_t modifier_lo)
{
   (void)client;
   struct dmabuf_params *p = wl_resource_get_user_data(res);
   if (plane_idx == 0 && !p->has_plane0) {
      p->fd = fd;
      p->offset = offset;
      p->stride = stride;
      p->modifier = ((uint64_t)modifier_hi << 32) | modifier_lo;
      p->has_plane0 = true;
   } else {
      close(fd);
   }
}

static struct wl_resource *
params_create_common(struct wl_client *client, struct wl_resource *res, uint32_t buffer_id,
                     int32_t width, int32_t height, uint32_t format, uint32_t flags)
{
   struct dmabuf_params *p = wl_resource_get_user_data(res);
   if (!p->has_plane0 || p->fd < 0 || width <= 0 || height <= 0)
      return NULL;

   struct silex_dmabuf *db = calloc(1, sizeof(*db));
   db->width = (uint32_t)width;
   db->height = (uint32_t)height;
   db->format = format;
   db->flags = flags;
   db->fd = p->fd;
   p->fd = -1; /* transfer ownership */
   db->offset = p->offset;
   db->stride = p->stride;
   db->modifier = p->modifier;
   db->drm_fd = -1;

   struct wl_resource *buf_res = wl_resource_create(client, &wl_buffer_interface, 1, buffer_id);
   if (!buf_res) {
      close(db->fd);
      free(db);
      return NULL;
   }
   db->buffer_res = buf_res;
   wl_resource_set_implementation(buf_res, &dmabuf_buffer_impl, db, dmabuf_buffer_resource_destroy);
   return buf_res;
}

static void
params_create(struct wl_client *client, struct wl_resource *res,
              int32_t width, int32_t height, uint32_t format, uint32_t flags)
{
   struct wl_resource *buf = params_create_common(client, res, 0, width, height, format, flags);
   if (buf)
      zwp_linux_buffer_params_v1_send_created(res, buf);
   else
      zwp_linux_buffer_params_v1_send_failed(res);
}

static void
params_create_immed(struct wl_client *client, struct wl_resource *res, uint32_t buffer_id,
                    int32_t width, int32_t height, uint32_t format, uint32_t flags)
{
   struct wl_resource *buf = params_create_common(client, res, buffer_id, width, height, format, flags);
   if (!buf)
      wl_resource_post_error(res, ZWP_LINUX_BUFFER_PARAMS_V1_ERROR_INVALID_WL_BUFFER, "dmabuf create failed");
}

static const struct zwp_linux_buffer_params_v1_interface dmabuf_params_impl = {
   .destroy = params_destroy,
   .add = params_add,
   .create = params_create,
   .create_immed = params_create_immed,
};

static void
feedback_destroy(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   wl_resource_destroy(res);
}

static const struct zwp_linux_dmabuf_feedback_v1_interface dmabuf_feedback_impl = {
   .destroy = feedback_destroy,
};

static const uint32_t g_dmabuf_formats[] = {
   DRM_FORMAT_XRGB8888,
   DRM_FORMAT_ARGB8888,
   DRM_FORMAT_XBGR8888,
   DRM_FORMAT_ABGR8888,
};

struct dmabuf_fmt_entry {
   uint32_t format;
   uint32_t padding;
   uint64_t modifier;
};

static void
send_dmabuf_feedback(struct silex_compositor *comp, struct wl_resource *fb_res)
{
   /* Build memfd format table with LINEAR + INVALID (for drivers without resource_create_with_modifiers) */
   size_t nf = sizeof(g_dmabuf_formats) / sizeof(g_dmabuf_formats[0]);
   size_t n = nf * 2;
   size_t sz = n * sizeof(struct dmabuf_fmt_entry);
   int fd = memfd_create("silex-dmabuf-fmts", MFD_CLOEXEC);
   if (fd >= 0) {
      if (ftruncate(fd, (off_t)sz) == 0) {
         struct dmabuf_fmt_entry *tbl = mmap(NULL, sz, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
         if (tbl != MAP_FAILED) {
            for (size_t i = 0; i < nf; i++) {
               tbl[i].format = g_dmabuf_formats[i];
               tbl[i].padding = 0;
               tbl[i].modifier = DRM_FORMAT_MOD_LINEAR;
               tbl[nf + i].format = g_dmabuf_formats[i];
               tbl[nf + i].padding = 0;
               tbl[nf + i].modifier = DRM_FORMAT_MOD_INVALID;
            }
            munmap(tbl, sz);
         }
      }
   }

   struct wl_array dev_arr;
   wl_array_init(&dev_arr);
   dev_t *d = wl_array_add(&dev_arr, sizeof(dev_t));
   *d = comp->drm.render_dev;

   zwp_linux_dmabuf_feedback_v1_send_main_device(fb_res, &dev_arr);
   if (fd >= 0) {
      zwp_linux_dmabuf_feedback_v1_send_format_table(fb_res, fd, (uint32_t)sz);
      close(fd);
   }

   struct wl_array idx_arr;
   wl_array_init(&idx_arr);
   for (uint16_t i = 0; i < (uint16_t)n; i++) {
      uint16_t *p = wl_array_add(&idx_arr, sizeof(uint16_t));
      *p = i;
   }
   zwp_linux_dmabuf_feedback_v1_send_tranche_target_device(fb_res, &dev_arr);
   zwp_linux_dmabuf_feedback_v1_send_tranche_flags(fb_res, 0);
   zwp_linux_dmabuf_feedback_v1_send_tranche_formats(fb_res, &idx_arr);
   zwp_linux_dmabuf_feedback_v1_send_tranche_done(fb_res);
   zwp_linux_dmabuf_feedback_v1_send_done(fb_res);

   wl_array_release(&idx_arr);
   wl_array_release(&dev_arr);
}

static void
dmabuf_destroy(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   wl_resource_destroy(res);
}

static void
dmabuf_create_params(struct wl_client *client, struct wl_resource *res, uint32_t params_id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct dmabuf_params *p = calloc(1, sizeof(*p));
   p->comp = comp;
   p->fd = -1;
   struct wl_resource *pres = wl_resource_create(client, &zwp_linux_buffer_params_v1_interface,
                                                 wl_resource_get_version(res), params_id);
   wl_resource_set_implementation(pres, &dmabuf_params_impl, p, params_res_destroy);
}

static void
dmabuf_get_default_feedback(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct wl_resource *fb = wl_resource_create(client, &zwp_linux_dmabuf_feedback_v1_interface,
                                               wl_resource_get_version(res), id);
   wl_resource_set_implementation(fb, &dmabuf_feedback_impl, comp, NULL);
   send_dmabuf_feedback(comp, fb);
}

static void
dmabuf_get_surface_feedback(struct wl_client *client, struct wl_resource *res, uint32_t id,
                            struct wl_resource *surface)
{
   (void)surface;
   dmabuf_get_default_feedback(client, res, id);
}

static const struct zwp_linux_dmabuf_v1_interface linux_dmabuf_impl = {
   .destroy = dmabuf_destroy,
   .create_params = dmabuf_create_params,
   .get_default_feedback = dmabuf_get_default_feedback,
   .get_surface_feedback = dmabuf_get_surface_feedback,
};

static void
bind_linux_dmabuf(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   struct silex_compositor *comp = data;
   uint32_t ver = version < 4 ? version : 4;
   struct wl_resource *res = wl_resource_create(client, &zwp_linux_dmabuf_v1_interface, (int)ver, id);
   wl_resource_set_implementation(res, &linux_dmabuf_impl, comp, NULL);
   if (ver < 4) {
      for (size_t i = 0; i < sizeof(g_dmabuf_formats) / sizeof(g_dmabuf_formats[0]); i++) {
         zwp_linux_dmabuf_v1_send_format(res, g_dmabuf_formats[i]);
         if (ver >= 3)
            zwp_linux_dmabuf_v1_send_modifier(res, g_dmabuf_formats[i], 0, 0);
      }
   }
}

/* =========================================================================
 * wl_surface & wl_compositor
 * ========================================================================= */
static void
frame_cb_destroy(struct wl_resource *res)
{
   struct silex_frame_cb *cb = wl_resource_get_user_data(res);
   if (cb) {
      wl_list_remove(&cb->link);
      free(cb);
   }
}

static void
surface_buffer_destroyed(struct wl_listener *listener, void *data)
{
   (void)data;
   struct silex_surface *s = wl_container_of(listener, s, buffer_destroy_listener);
   s->buffer_res = NULL;
   s->dmabuf = NULL;
   s->mapped = false;
   wl_list_init(&s->buffer_destroy_listener.link);
}

static void
surface_detach_buffer(struct silex_surface *s)
{
   if (!s->buffer_res)
      return;
   wl_list_remove(&s->buffer_destroy_listener.link);
   wl_list_init(&s->buffer_destroy_listener.link);
   if (s->comp->drm.scanout_buf_cur != s->buffer_res &&
       s->comp->drm.scanout_buf_next != s->buffer_res) {
      wl_buffer_send_release(s->buffer_res);
   }
   s->buffer_res = NULL;
   s->dmabuf = NULL;
}

static void
surface_destroy_req(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   wl_resource_destroy(res);
}

static void
surface_attach(struct wl_client *client, struct wl_resource *res,
               struct wl_resource *buffer, int32_t x, int32_t y)
{
   (void)client; (void)x; (void)y;
   struct silex_surface *s = wl_resource_get_user_data(res);
   s->pending_buffer = buffer;
   s->pending_buffer_set = true;
}

static void
surface_damage(struct wl_client *client, struct wl_resource *res,
               int32_t x, int32_t y, int32_t w, int32_t h)
{
   (void)client; (void)x; (void)y; (void)w; (void)h;
   struct silex_surface *s = wl_resource_get_user_data(res);
   s->pending_damage = true;
}

static void
surface_frame(struct wl_client *client, struct wl_resource *res, uint32_t callback)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   struct silex_frame_cb *cb = calloc(1, sizeof(*cb));
   cb->res = wl_resource_create(client, &wl_callback_interface, 1, callback);
   wl_resource_set_implementation(cb->res, NULL, cb, frame_cb_destroy);
   wl_list_insert(s->pending_frame_cbs.prev, &cb->link);
}

static void
surface_set_opaque_region(struct wl_client *client, struct wl_resource *res, struct wl_resource *region)
{
   (void)client;
   struct silex_surface *s = wl_resource_get_user_data(res);
   s->opaque = (region != NULL);
}

static void
surface_set_input_region(struct wl_client *client, struct wl_resource *res, struct wl_resource *region)
{
   (void)client; (void)res; (void)region;
}

static void
surface_commit(struct wl_client *client, struct wl_resource *res)
{
   (void)client;
   struct silex_surface *s = wl_resource_get_user_data(res);
   struct silex_compositor *comp = s->comp;

   /* Move pending frame callbacks to active list */
   wl_list_insert_list(s->frame_cbs.prev, &s->pending_frame_cbs);
   wl_list_init(&s->pending_frame_cbs);

   /* Initial xdg_surface commit without buffer: send initial configure */
   if (s->xdg_surface_res && s->xdg_toplevel_res && !s->xdg_configured) {
      s->xdg_configured = true;
      silex_shell_relayout(comp);
   }

   bool need_repaint = s->pending_damage;
   bool was_mapped = s->mapped;
   if (s->pending_buffer_set) {
      s->pending_buffer_set = false;
      if (s->pending_buffer != s->buffer_res) {
         surface_detach_buffer(s);
         s->buffer_res = s->pending_buffer;
         if (s->buffer_res) {
            wl_resource_add_destroy_listener(s->buffer_res, &s->buffer_destroy_listener);
         }
      }
      if (s->buffer_res) {
         if (is_dmabuf_buffer(s->buffer_res)) {
            s->dmabuf = wl_resource_get_user_data(s->buffer_res);
            s->width = s->dmabuf->width;
            s->height = s->dmabuf->height;
            s->opaque = (s->dmabuf->format == DRM_FORMAT_XRGB8888 ||
                         s->dmabuf->format == DRM_FORMAT_XBGR8888);
            silex_gl_import_dmabuf(comp, s->dmabuf);
            s->mapped = true;
         } else {
            s->dmabuf = NULL;
            silex_gl_upload_shm(comp, s);
            s->mapped = true;
         }
      } else {
         s->mapped = false;
      }
      need_repaint = true;
   }
   s->pending_damage = false;

   /* Auto-jump to newly mapped L1 toplevel apps ONLY (ignore xdg_popup, cursor & DnD icon surfaces!) */
   if (!was_mapped && s->mapped && s->xdg_toplevel_res && !s->is_popup &&
       s->layer == SILEX_LAYER_L1_APP && !comp->is_locked) {
      struct wl_client *sc = wl_resource_get_client(s->res);
      struct silex_client_res *or;
      wl_list_for_each(or, &comp->outputs, link) {
         if (wl_resource_get_client(or->res) == sc)
            wl_surface_send_enter(s->res, or->res);
      }
      comp->l3_mode = SILEX_L3_NONE;
      comp->overview_active = false;
      silex_shell_set_focus(comp, s);
      silex_shell_relayout(comp);
   }

   if (need_repaint)
      silex_drm_schedule_client_repaint(comp);
}

static void
surface_set_buffer_transform(struct wl_client *client, struct wl_resource *res, int32_t transform)
{
   (void)client; (void)res; (void)transform;
}

static void
surface_set_buffer_scale(struct wl_client *client, struct wl_resource *res, int32_t scale)
{
   (void)client;
   struct silex_surface *s = wl_resource_get_user_data(res);
   if (s && scale >= 1)
      s->buffer_scale = scale;
}

static void
surface_offset(struct wl_client *client, struct wl_resource *res, int32_t x, int32_t y)
{
   (void)client; (void)res; (void)x; (void)y;
}

static const struct wl_surface_interface surface_impl = {
   .destroy = surface_destroy_req,
   .attach = surface_attach,
   .damage = surface_damage,
   .frame = surface_frame,
   .set_opaque_region = surface_set_opaque_region,
   .set_input_region = surface_set_input_region,
   .commit = surface_commit,
   .set_buffer_transform = surface_set_buffer_transform,
   .set_buffer_scale = surface_set_buffer_scale,
   .damage_buffer = surface_damage,
   .offset = surface_offset,
};

static void
surface_resource_destroy(struct wl_resource *res)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   if (!s) return;
   silex_input_cancel_surface_touches(s->comp, s);
   if (s->comp->focused_surface == s) s->comp->focused_surface = NULL;
   if (s->comp->l0_surface == s) s->comp->l0_surface = NULL;
   struct silex_surface *other;
   wl_list_for_each(other, &s->comp->surfaces, link) {
      if (other->parent_toplevel == s) other->parent_toplevel = NULL;
      if (other->popup_parent == s) other->popup_parent = NULL;
   }
   if (s->comp->prev_l1 == s) s->comp->prev_l1 = NULL;
   if (s->comp->active_l1 == s) {
      struct silex_surface *next = (s->parent_toplevel && s->parent_toplevel->mapped)
                                   ? s->parent_toplevel : s->comp->prev_l1;
      s->comp->active_l1 = next;
      if (next == s->comp->prev_l1) s->comp->prev_l1 = NULL;
      if (s->comp->running)
         silex_shell_set_focus(s->comp, s->comp->active_l1 ? s->comp->active_l1 : s->comp->l0_surface);
   }
   if (s->comp->l2_surface == s) {
      s->comp->l2_surface = NULL;
      s->comp->kbd_visible = false;
   }
   if (s->xdg_popup_res) {
      wl_resource_set_user_data(s->xdg_popup_res, NULL);
      s->xdg_popup_res = NULL;
   }
   if (s->xdg_toplevel_res) {
      wl_resource_set_user_data(s->xdg_toplevel_res, NULL);
      s->xdg_toplevel_res = NULL;
   }
   if (s->xdg_surface_res) {
      wl_resource_set_user_data(s->xdg_surface_res, NULL);
      s->xdg_surface_res = NULL;
   }
   surface_detach_buffer(s);
   if (s->shm_tex)
      glDeleteTextures(1, &s->shm_tex);
   struct silex_frame_cb *cb, *tmp;
   wl_list_for_each_safe(cb, tmp, &s->frame_cbs, link) {
      wl_list_remove(&cb->link);
      wl_resource_set_user_data(cb->res, NULL);
      free(cb);
   }
   wl_list_for_each_safe(cb, tmp, &s->pending_frame_cbs, link) {
      wl_list_remove(&cb->link);
      wl_resource_set_user_data(cb->res, NULL);
      free(cb);
   }
   wl_list_remove(&s->link);
   if (s->comp->running) {
      silex_shell_relayout(s->comp);
      silex_drm_schedule_repaint(s->comp);
   }
   free(s);
}

static void region_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void region_noop(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h)
{ (void)c; (void)r; (void)x; (void)y; (void)w; (void)h; }
static const struct wl_region_interface region_impl = {
   .destroy = region_destroy, .add = region_noop, .subtract = region_noop,
};

static void
compositor_create_surface(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct silex_surface *s = calloc(1, sizeof(*s));
   s->comp = comp;
   s->layer = SILEX_LAYER_L1_APP;
   s->buffer_scale = 1;
   wl_list_init(&s->frame_cbs);
   wl_list_init(&s->pending_frame_cbs);
   wl_list_init(&s->buffer_destroy_listener.link);
   s->buffer_destroy_listener.notify = surface_buffer_destroyed;
   wl_list_insert(comp->surfaces.prev, &s->link);

   s->res = wl_resource_create(client, &wl_surface_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(s->res, &surface_impl, s, surface_resource_destroy);
}

static void
compositor_create_region(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct wl_resource *r = wl_resource_create(client, &wl_region_interface, 1, id);
   wl_resource_set_implementation(r, &region_impl, NULL, NULL);
}

static const struct wl_compositor_interface compositor_impl = {
   .create_surface = compositor_create_surface,
   .create_region = compositor_create_region,
};

static void
bind_compositor(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   uint32_t ver = version < 5 ? version : 5;
   struct wl_resource *r = wl_resource_create(client, &wl_compositor_interface, (int)ver, id);
   wl_resource_set_implementation(r, &compositor_impl, data, NULL);
}

/* =========================================================================
 * xdg-shell (xdg_wm_base / xdg_surface / xdg_toplevel)
 * ========================================================================= */
static void xdg_toplevel_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xdg_toplevel_noop_res(struct wl_client *c, struct wl_resource *r, struct wl_resource *o) { (void)c;(void)r;(void)o; }
static void xdg_toplevel_noop_i2(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b) { (void)c;(void)r;(void)a;(void)b; }
static void xdg_toplevel_noop0(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void xdg_toplevel_noop_move(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }
static void xdg_toplevel_noop_resize(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, uint32_t e) { (void)c;(void)r;(void)s;(void)ser;(void)e; }
static void xdg_toplevel_noop_menu(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser, int32_t x, int32_t y) { (void)c;(void)r;(void)s;(void)ser;(void)x;(void)y; }

static void
xdg_toplevel_set_title(struct wl_client *c, struct wl_resource *r, const char *title)
{
   (void)c;
   struct silex_surface *s = wl_resource_get_user_data(r);
   if (s && title)
      snprintf(s->title, sizeof(s->title), "%s", title);
}

static void
xdg_toplevel_set_app_id(struct wl_client *c, struct wl_resource *r, const char *app_id)
{
   (void)c;
   struct silex_surface *s = wl_resource_get_user_data(r);
   if (!s || !app_id) return;
   snprintf(s->app_id, sizeof(s->app_id), "%s", app_id);
   if (strcmp(app_id, "silex.terminal") == 0) {
      s->layer = SILEX_LAYER_L0_TERMINAL;
      s->comp->l0_surface = s;
      s->comp->l0_kbd_memory = true;
      silex_shell_set_focus(s->comp, s);
   } else if (strcmp(app_id, "silex.keyboard") == 0) {
      s->layer = SILEX_LAYER_L2_KEYBOARD;
      s->comp->l2_surface = s;
      s->comp->kbd_visible = true;
   } else if (strcmp(app_id, "silex.lock") == 0) {
      s->layer = SILEX_LAYER_L5_LOCK;
   } else {
      s->layer = SILEX_LAYER_L1_APP;
      silex_shell_set_focus(s->comp, s);
   }
   silex_shell_relayout(s->comp);
}

static void
xdg_toplevel_set_parent(struct wl_client *c, struct wl_resource *r, struct wl_resource *parent_res)
{
   (void)c;
   struct silex_surface *s = wl_resource_get_user_data(r);
   if (!s) return;
   s->parent_toplevel = parent_res ? wl_resource_get_user_data(parent_res) : NULL;
}

static const struct xdg_toplevel_interface xdg_toplevel_impl = {
   .destroy = xdg_toplevel_destroy,
   .set_parent = xdg_toplevel_set_parent,
   .set_title = xdg_toplevel_set_title,
   .set_app_id = xdg_toplevel_set_app_id,
   .show_window_menu = xdg_toplevel_noop_menu,
   .move = xdg_toplevel_noop_move,
   .resize = xdg_toplevel_noop_resize,
   .set_max_size = xdg_toplevel_noop_i2,
   .set_min_size = xdg_toplevel_noop_i2,
   .set_maximized = xdg_toplevel_noop0,
   .unset_maximized = xdg_toplevel_noop0,
   .set_fullscreen = xdg_toplevel_noop_res,
   .unset_fullscreen = xdg_toplevel_noop0,
   .set_minimized = xdg_toplevel_noop0,
};

static void
xdg_toplevel_res_destroy(struct wl_resource *res)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   if (s) s->xdg_toplevel_res = NULL;
}

static void xdg_surface_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xdg_surface_ack(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c;(void)r;(void)ser; }
static void xdg_surface_geom(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) { (void)c;(void)r;(void)x;(void)y;(void)w;(void)h; }

static void
send_surface_enter_outputs(struct silex_compositor *comp, struct silex_surface *s)
{
   if (!comp || !s || !s->res) return;
   struct wl_client *c = wl_resource_get_client(s->res);
   struct silex_client_res *or;
   wl_list_for_each(or, &comp->outputs, link) {
      if (wl_resource_get_client(or->res) == c)
         wl_surface_send_enter(s->res, or->res);
   }
}

static void
xdg_surface_get_toplevel(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   s->xdg_toplevel_res = wl_resource_create(client, &xdg_toplevel_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(s->xdg_toplevel_res, &xdg_toplevel_impl, s, xdg_toplevel_res_destroy);
   send_surface_enter_outputs(s->comp, s);
}

struct silex_xdg_pos {
   int32_t w, h;
   int32_t anchor_x, anchor_y, anchor_w, anchor_h;
   uint32_t anchor, gravity;
   int32_t off_x, off_y;
};

static void xdg_pos_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xdg_pos_res_destroy(struct wl_resource *r) { free(wl_resource_get_user_data(r)); }
static void xdg_pos_set_size(struct wl_client *c, struct wl_resource *r, int32_t w, int32_t h) {
   (void)c; struct silex_xdg_pos *p = wl_resource_get_user_data(r); if (p) { p->w = w; p->h = h; }
}
static void xdg_pos_set_anchor_rect(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y, int32_t w, int32_t h) {
   (void)c; struct silex_xdg_pos *p = wl_resource_get_user_data(r); if (p) { p->anchor_x = x; p->anchor_y = y; p->anchor_w = w; p->anchor_h = h; }
}
static void xdg_pos_set_anchor(struct wl_client *c, struct wl_resource *r, uint32_t a) {
   (void)c; struct silex_xdg_pos *p = wl_resource_get_user_data(r); if (p) p->anchor = a;
}
static void xdg_pos_set_gravity(struct wl_client *c, struct wl_resource *r, uint32_t g) {
   (void)c; struct silex_xdg_pos *p = wl_resource_get_user_data(r); if (p) p->gravity = g;
}
static void xdg_pos_set_offset(struct wl_client *c, struct wl_resource *r, int32_t x, int32_t y) {
   (void)c; struct silex_xdg_pos *p = wl_resource_get_user_data(r); if (p) { p->off_x = x; p->off_y = y; }
}
static void xdg_pos_u1(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c;(void)r;(void)a; }
static void xdg_pos_i2(struct wl_client *c, struct wl_resource *r, int32_t a, int32_t b) { (void)c;(void)r;(void)a;(void)b; }
static void xdg_pos_0(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }

static const struct xdg_positioner_interface xdg_positioner_impl = {
   .destroy = xdg_pos_destroy,
   .set_size = xdg_pos_set_size,
   .set_anchor_rect = xdg_pos_set_anchor_rect,
   .set_anchor = xdg_pos_set_anchor,
   .set_gravity = xdg_pos_set_gravity,
   .set_constraint_adjustment = xdg_pos_u1,
   .set_offset = xdg_pos_set_offset,
   .set_reactive = xdg_pos_0,
   .set_parent_size = xdg_pos_i2,
   .set_parent_configure = xdg_pos_u1,
};

static void xdg_popup_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xdg_popup_res_destroy(struct wl_resource *r) {
   struct silex_surface *s = wl_resource_get_user_data(r);
   if (s) { s->xdg_popup_res = NULL; s->is_popup = false; s->popup_parent = NULL; }
}
static void xdg_popup_grab(struct wl_client *c, struct wl_resource *r, struct wl_resource *s, uint32_t ser) { (void)c;(void)r;(void)s;(void)ser; }
static void xdg_popup_repos(struct wl_client *c, struct wl_resource *r, struct wl_resource *p, uint32_t tok) {
   (void)c; (void)p;
   if (wl_resource_get_version(r) >= 3)
      xdg_popup_send_repositioned(r, tok);
}

static const struct xdg_popup_interface xdg_popup_impl = {
   .destroy = xdg_popup_destroy,
   .grab = xdg_popup_grab,
   .reposition = xdg_popup_repos,
};

static void
xdg_surface_get_popup(struct wl_client *client, struct wl_resource *res, uint32_t id,
                      struct wl_resource *parent, struct wl_resource *pos_res)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   struct silex_surface *ps = parent ? wl_resource_get_user_data(parent) : NULL;
   struct silex_xdg_pos *pos = pos_res ? wl_resource_get_user_data(pos_res) : NULL;

   s->is_popup = true;
   s->popup_parent = ps ? ps : s->comp->active_l1;
   s->layer = SILEX_LAYER_L1_APP;
   s->xdg_popup_res = wl_resource_create(client, &xdg_popup_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(s->xdg_popup_res, &xdg_popup_impl, s, xdg_popup_res_destroy);
   send_surface_enter_outputs(s->comp, s);

   int32_t max_w = (s->popup_parent && s->popup_parent->configured_w > 0)
                   ? (int32_t)s->popup_parent->configured_w : 360;
   int32_t avail_phys_h = (int32_t)(s->comp->transform.phys_h - s->comp->safe_area.top_px - s->comp->safe_area.bottom_px);
   int32_t max_h = (avail_phys_h * max_w) / (int32_t)s->comp->transform.phys_w;
   int32_t pw = (pos && pos->w > 0) ? pos->w : 220;
   int32_t ph = (pos && pos->h > 0) ? pos->h : 240;
   if (pw > max_w - 16) pw = max_w - 16;
   if (ph > max_h - 16) ph = max_h - 16;

   int32_t lx = pos ? (pos->anchor_x + pos->off_x) : 16;
   int32_t ly = pos ? (pos->anchor_y + pos->anchor_h + pos->off_y) : 48;
   if (lx + pw > max_w - 8) lx = max_w - pw - 8;
   if (lx < 8) lx = 8;
   if (ly + ph > max_h - 8) ly = max_h - ph - 8;
   if (ly < 8) ly = 8;

   int32_t base_x = s->popup_parent ? s->popup_parent->x : 0;
   int32_t base_y = s->popup_parent ? s->popup_parent->y : (int32_t)s->comp->safe_area.top_px;
   s->x = base_x + (lx * (int32_t)s->comp->transform.phys_w) / max_w;
   s->y = base_y + (ly * (int32_t)s->comp->transform.phys_w) / max_w;
   s->configured_w = (uint32_t)pw;
   s->configured_h = (uint32_t)ph;
   s->xdg_configured = true;

   xdg_popup_send_configure(s->xdg_popup_res, lx, ly, pw, ph);
   xdg_surface_send_configure(res, ++s->comp->serial);
}

static const struct xdg_surface_interface xdg_surface_impl = {
   .destroy = xdg_surface_destroy,
   .get_toplevel = xdg_surface_get_toplevel,
   .get_popup = xdg_surface_get_popup,
   .set_window_geometry = xdg_surface_geom,
   .ack_configure = xdg_surface_ack,
};

static void
xdg_surface_res_destroy(struct wl_resource *res)
{
   struct silex_surface *s = wl_resource_get_user_data(res);
   if (s) s->xdg_surface_res = NULL;
}

static void xdg_wm_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void xdg_wm_pong(struct wl_client *c, struct wl_resource *r, uint32_t ser) { (void)c;(void)r;(void)ser; }
static void
xdg_wm_create_pos(struct wl_client *c, struct wl_resource *r, uint32_t id)
{
   struct silex_xdg_pos *pos = calloc(1, sizeof(*pos));
   struct wl_resource *pr = wl_resource_create(c, &xdg_positioner_interface, wl_resource_get_version(r), id);
   wl_resource_set_implementation(pr, &xdg_positioner_impl, pos, xdg_pos_res_destroy);
}

static void
xdg_wm_get_xdg_surface(struct wl_client *client, struct wl_resource *res, uint32_t id, struct wl_resource *surf_res)
{
   struct silex_surface *s = wl_resource_get_user_data(surf_res);
   s->xdg_surface_res = wl_resource_create(client, &xdg_surface_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(s->xdg_surface_res, &xdg_surface_impl, s, xdg_surface_res_destroy);
}

static const struct xdg_wm_base_interface xdg_wm_base_impl = {
   .destroy = xdg_wm_destroy,
   .create_positioner = xdg_wm_create_pos,
   .get_xdg_surface = xdg_wm_get_xdg_surface,
   .pong = xdg_wm_pong,
};

static void
bind_xdg_wm_base(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   uint32_t ver = version < 5 ? version : 5;
   struct wl_resource *r = wl_resource_create(client, &xdg_wm_base_interface, (int)ver, id);
   wl_resource_set_implementation(r, &xdg_wm_base_impl, data, NULL);
}

/* =========================================================================
 * wl_output & wl_seat (Phase 1 baseline)
 * ========================================================================= */
static void client_res_destroy(struct wl_resource *res);

static void
bind_output(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   struct silex_compositor *comp = data;
   uint32_t ver = version < 4 ? version : 4;
   struct wl_resource *r = wl_resource_create(client, &wl_output_interface, (int)ver, id);
   struct silex_client_res *cr = calloc(1, sizeof(*cr));
   cr->res = r;
   wl_list_insert(&comp->outputs, &cr->link);
   wl_resource_set_implementation(r, NULL, cr, client_res_destroy);

   wl_output_send_geometry(r, 0, 0, 68, 151, WL_OUTPUT_SUBPIXEL_UNKNOWN, "Silex", "DSI-1", WL_OUTPUT_TRANSFORM_NORMAL);
   wl_output_send_mode(r, WL_OUTPUT_MODE_CURRENT | WL_OUTPUT_MODE_PREFERRED,
                       (int32_t)comp->transform.phys_w, (int32_t)comp->transform.phys_h,
                       (int32_t)(comp->drm.mode.vrefresh * 1000));
   if (ver >= 2)
      wl_output_send_scale(r, (int32_t)comp->transform.scale);
   if (ver >= 4) {
      wl_output_send_name(r, "DSI-1");
      wl_output_send_description(r, "Redmi 9A 720x1600 DSI Panel");
   }
   if (ver >= 2)
      wl_output_send_done(r);
}

static void
client_res_destroy(struct wl_resource *res)
{
   struct silex_client_res *cr = wl_resource_get_user_data(res);
   if (cr) {
      wl_list_remove(&cr->link);
      free(cr);
   }
}

static void kbd_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_keyboard_interface kbd_impl = { .release = kbd_release };

static void touch_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_touch_interface touch_impl = { .release = touch_release };

static void seat_get_noop(struct wl_client *c, struct wl_resource *r, uint32_t id) { (void)c;(void)r;(void)id; }

static void
seat_get_keyboard(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct silex_client_res *cr = calloc(1, sizeof(*cr));
   cr->res = wl_resource_create(client, &wl_keyboard_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(cr->res, &kbd_impl, cr, client_res_destroy);
   wl_list_insert(comp->input.keyboards.prev, &cr->link);
   silex_input_send_keymap(comp, cr->res);
   if (wl_resource_get_version(cr->res) >= 4)
      wl_keyboard_send_repeat_info(cr->res, 28, 350);
   if (comp->focused_surface && wl_resource_get_client(comp->focused_surface->res) == client) {
      struct wl_array keys;
      wl_array_init(&keys);
      wl_keyboard_send_enter(cr->res, ++comp->serial, comp->focused_surface->res, &keys);
      wl_array_release(&keys);
   }
}

static void
seat_get_touch(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct silex_client_res *cr = calloc(1, sizeof(*cr));
   cr->res = wl_resource_create(client, &wl_touch_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(cr->res, &touch_impl, cr, client_res_destroy);
   wl_list_insert(comp->input.touches.prev, &cr->link);
}

static void seat_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static const struct wl_seat_interface seat_impl = {
   .get_pointer = seat_get_noop,
   .get_keyboard = seat_get_keyboard,
   .get_touch = seat_get_touch,
   .release = seat_release,
};

static void
bind_seat(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   uint32_t ver = version < 7 ? version : 7;
   struct wl_resource *r = wl_resource_create(client, &wl_seat_interface, (int)ver, id);
   wl_resource_set_implementation(r, &seat_impl, data, NULL);
   wl_seat_send_capabilities(r, WL_SEAT_CAPABILITY_TOUCH | WL_SEAT_CAPABILITY_KEYBOARD);
   if (ver >= 2)
      wl_seat_send_name(r, "seat0");
}

/* =========================================================================
 * Shell Layout, Viewport Squeeze (L2 <-> L0/L1) & Focus State Machine
 * ========================================================================= */
static void
send_toplevel_configure(struct silex_compositor *comp, struct silex_surface *s,
                        uint32_t w, uint32_t h, bool activated)
{
   if (!s->xdg_surface_res || !s->xdg_toplevel_res)
      return;
   if (s->configured_w == w && s->configured_h == h && s->xdg_configured)
      return;
   s->configured_w = w;
   s->configured_h = h;
   s->xdg_configured = true;
   struct wl_array states;
   wl_array_init(&states);
   if (activated) {
      uint32_t *st1 = wl_array_add(&states, sizeof(uint32_t));
      *st1 = XDG_TOPLEVEL_STATE_ACTIVATED;
   }
   uint32_t *st2 = wl_array_add(&states, sizeof(uint32_t));
   *st2 = XDG_TOPLEVEL_STATE_MAXIMIZED;
   xdg_toplevel_send_configure(s->xdg_toplevel_res, (int32_t)w, (int32_t)h, &states);
   wl_array_release(&states);
   xdg_surface_send_configure(s->xdg_surface_res, ++comp->serial);
}

void
silex_shell_relayout(struct silex_compositor *comp)
{
   if (!comp->running)
      return;
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t top = comp->safe_area.top_px;
   uint32_t bot = comp->safe_area.bottom_px;
   uint32_t kbd = (comp->kbd_visible && comp->l2_surface) ? comp->safe_area.kbd_px : 0;
   uint32_t avail_h = (H > top + bot + kbd) ? (H - top - bot - kbd) : 200;

   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (s->layer == SILEX_LAYER_L0_TERMINAL) {
         s->x = 0;
         s->y = (int32_t)top;
         send_toplevel_configure(comp, s, W, avail_h, s == comp->focused_surface);
      } else if (s->layer == SILEX_LAYER_L1_APP && !s->is_popup) {
         /* Default 360dp crisp Android-sized mobile layout; widen only Settings (461px min) to 464px! */
         bool is_settings = (strstr(s->app_id, "Settings") != NULL || strstr(s->app_id, "control-center") != NULL);
         uint32_t lw = is_settings ? 464U : 360U;
         uint32_t lh = (avail_h * lw) / W;
         s->x = 0;
         s->y = (int32_t)top;
         send_toplevel_configure(comp, s, lw, lh, s == comp->focused_surface);
      } else if (s->layer == SILEX_LAYER_L2_KEYBOARD) {
         s->x = 0;
         s->y = (int32_t)(H - bot - comp->safe_area.kbd_px);
         send_toplevel_configure(comp, s, W, comp->safe_area.kbd_px, false);
      } else if (s->layer == SILEX_LAYER_L5_LOCK) {
         s->x = 0;
         s->y = 0;
         send_toplevel_configure(comp, s, W, H, true);
      }
   }
   silex_drm_schedule_repaint(comp);
}

void
silex_shell_set_kbd_visible(struct silex_compositor *comp, bool visible)
{
   if (comp->kbd_visible == visible)
      return;
   comp->kbd_visible = visible;
   if (comp->focused_surface == comp->l0_surface)
      comp->l0_kbd_memory = visible;
   if (!visible && comp->l2_surface)
      silex_input_cancel_surface_touches(comp, comp->l2_surface);
   silex_shell_relayout(comp);
}

void
silex_shell_set_focus(struct silex_compositor *comp, struct silex_surface *surf)
{
   if (comp->focused_surface == surf)
      return;
   if (comp->focused_surface) {
      struct wl_client *oc = wl_resource_get_client(comp->focused_surface->res);
      struct silex_client_res *kr;
      wl_list_for_each(kr, &comp->input.keyboards, link) {
         if (wl_resource_get_client(kr->res) == oc)
            wl_keyboard_send_leave(kr->res, ++comp->serial, comp->focused_surface->res);
      }
   }
   comp->focused_surface = surf;
   if (surf) {
      if (surf->layer == SILEX_LAYER_L1_APP) {
         if (comp->active_l1 && comp->active_l1 != surf)
            comp->prev_l1 = comp->active_l1;
         comp->active_l1 = surf;
         /* Auto-hide virtual keyboard when opening/switching to another app */
         if (comp->kbd_visible)
            silex_shell_set_kbd_visible(comp, false);
      } else if (surf->layer == SILEX_LAYER_L0_TERMINAL) {
         if (comp->active_l1)
            comp->prev_l1 = comp->active_l1;
         comp->active_l1 = NULL;
      }
      struct wl_client *nc = wl_resource_get_client(surf->res);
      struct wl_array keys;
      wl_array_init(&keys);
      struct silex_client_res *kr;
      wl_list_for_each(kr, &comp->input.keyboards, link) {
         if (wl_resource_get_client(kr->res) == nc)
            wl_keyboard_send_enter(kr->res, ++comp->serial, surf->res, &keys);
      }
      wl_array_release(&keys);
      silex_wayland_send_selection(comp, nc);
      silex_drm_schedule_repaint(comp);
   }
}

void
silex_shell_close_surface(struct silex_surface *surf)
{
   if (!surf || surf->layer == SILEX_LAYER_L0_TERMINAL || surf->layer == SILEX_LAYER_L2_KEYBOARD)
      return;
   struct wl_client *client = surf->res ? wl_resource_get_client(surf->res) : NULL;
   if (surf->xdg_toplevel_res)
      xdg_toplevel_send_close(surf->xdg_toplevel_res);
   if (client) {
      pid_t pid = 0;
      wl_client_get_credentials(client, &pid, NULL, NULL);
      if (pid > 1 && pid != getpid()) {
         fprintf(stderr, "[silex-shell] Overview [X] -> SIGKILL pid=%d (%s)\n",
                 (int)pid, surf->app_id[0] ? surf->app_id : "app");
         kill(pid, SIGKILL);
      }
      wl_client_destroy(client);
   }
}

void
silex_shell_alt_tab(struct silex_compositor *comp)
{
   if (comp->active_l1 && comp->prev_l1 && comp->prev_l1->mapped) {
      silex_shell_set_focus(comp, comp->prev_l1);
   } else if (comp->active_l1 && comp->l0_surface) {
      silex_shell_set_focus(comp, comp->l0_surface);
   } else if (!comp->active_l1 && comp->prev_l1 && comp->prev_l1->mapped) {
      silex_shell_set_focus(comp, comp->prev_l1);
   }
}

/* =========================================================================
 * Wayland Clipboard (wl_data_device_manager / source / offer / device)
 * ========================================================================= */
static void data_offer_accept(struct wl_client *c, struct wl_resource *r, uint32_t ser, const char *mime) { (void)c;(void)r;(void)ser;(void)mime; }
static void data_offer_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void data_offer_finish(struct wl_client *c, struct wl_resource *r) { (void)c;(void)r; }
static void data_offer_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a, uint32_t p) { (void)c;(void)r;(void)a;(void)p; }

static void
data_offer_receive(struct wl_client *c, struct wl_resource *r, const char *mime, int32_t fd)
{
   (void)c;
   struct silex_compositor *comp = wl_resource_get_user_data(r);
   if (comp && comp->selection_source && mime) {
      wl_data_source_send_send(comp->selection_source, mime, fd);
   }
   close(fd);
}

static const struct wl_data_offer_interface data_offer_impl = {
   .accept = data_offer_accept,
   .receive = data_offer_receive,
   .destroy = data_offer_destroy,
   .finish = data_offer_finish,
   .set_actions = data_offer_set_actions,
};

static void
data_source_offer(struct wl_client *c, struct wl_resource *r, const char *mime)
{
   (void)c;
   struct silex_compositor *comp = wl_resource_get_user_data(r);
   if (comp && mime && !comp->selection_mime[0])
      snprintf(comp->selection_mime, sizeof(comp->selection_mime), "%s", mime);
}
static void data_source_destroy(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }
static void data_source_set_actions(struct wl_client *c, struct wl_resource *r, uint32_t a) { (void)c;(void)r;(void)a; }

static const struct wl_data_source_interface data_source_impl = {
   .offer = data_source_offer,
   .destroy = data_source_destroy,
   .set_actions = data_source_set_actions,
};

static void
data_source_res_destroy(struct wl_resource *r)
{
   struct silex_compositor *comp = wl_resource_get_user_data(r);
   if (comp && comp->selection_source == r) {
      comp->selection_source = NULL;
      comp->selection_mime[0] = '\0';
   }
}

void
silex_wayland_send_selection(struct silex_compositor *comp, struct wl_client *client)
{
   if (!client) return;
   struct silex_client_res *dr;
   wl_list_for_each(dr, &comp->data_devices, link) {
      if (wl_resource_get_client(dr->res) != client)
         continue;
      if (!comp->selection_source) {
         wl_data_device_send_selection(dr->res, NULL);
         continue;
      }
      struct wl_resource *offer = wl_resource_create(client, &wl_data_offer_interface,
                                                     wl_resource_get_version(dr->res), 0);
      wl_resource_set_implementation(offer, &data_offer_impl, comp, NULL);
      wl_data_device_send_data_offer(dr->res, offer);
      wl_data_offer_send_offer(offer, comp->selection_mime[0] ? comp->selection_mime : "text/plain;charset=utf-8");
      wl_data_device_send_selection(dr->res, offer);
   }
}

static void data_device_start_drag(struct wl_client *c, struct wl_resource *r, struct wl_resource *s,
                                   struct wl_resource *o, struct wl_resource *i, uint32_t ser)
{ (void)c;(void)r;(void)s;(void)o;(void)i;(void)ser; }

static void
data_device_set_selection(struct wl_client *c, struct wl_resource *r, struct wl_resource *source, uint32_t ser)
{
   (void)c; (void)r; (void)ser;
   struct silex_compositor *comp = g_comp_ref;
   if (!comp) return;
   if (comp->selection_source && comp->selection_source != source)
      wl_data_source_send_cancelled(comp->selection_source);
   comp->selection_source = source;
   if (!source) comp->selection_mime[0] = '\0';
   if (comp->focused_surface)
      silex_wayland_send_selection(comp, wl_resource_get_client(comp->focused_surface->res));
}

static void data_device_release(struct wl_client *c, struct wl_resource *r) { (void)c; wl_resource_destroy(r); }

static const struct wl_data_device_interface data_device_impl = {
   .start_drag = data_device_start_drag,
   .set_selection = data_device_set_selection,
   .release = data_device_release,
};

static void
ddm_create_data_source(struct wl_client *client, struct wl_resource *res, uint32_t id)
{
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct wl_resource *r = wl_resource_create(client, &wl_data_source_interface, wl_resource_get_version(res), id);
   wl_resource_set_implementation(r, &data_source_impl, comp, data_source_res_destroy);
}

static void
ddm_get_data_device(struct wl_client *client, struct wl_resource *res, uint32_t id, struct wl_resource *seat)
{
   (void)seat;
   struct silex_compositor *comp = wl_resource_get_user_data(res);
   struct wl_resource *r = wl_resource_create(client, &wl_data_device_interface, wl_resource_get_version(res), id);
   struct silex_client_res *cr = calloc(1, sizeof(*cr));
   cr->res = r;
   wl_list_insert(&comp->data_devices, &cr->link);
   wl_resource_set_implementation(r, &data_device_impl, cr, client_res_destroy);
}

static const struct wl_data_device_manager_interface ddm_impl = {
   .create_data_source = ddm_create_data_source,
   .get_data_device = ddm_get_data_device,
};

static void
bind_data_device_manager(struct wl_client *client, void *data, uint32_t version, uint32_t id)
{
   uint32_t ver = version < 3 ? version : 3;
   struct wl_resource *r = wl_resource_create(client, &wl_data_device_manager_interface, (int)ver, id);
   wl_resource_set_implementation(r, &ddm_impl, data, NULL);
}

struct silex_surface *
silex_shell_surface_at(struct silex_compositor *comp, double px, double py)
{
   for (int layer = SILEX_LAYER_L5_LOCK; layer >= SILEX_LAYER_L0_TERMINAL; layer--) {
      if (layer == SILEX_LAYER_L2_KEYBOARD && !comp->kbd_visible)
         continue;
      uint32_t kbd_h = (comp->kbd_visible && comp->l2_surface) ? comp->safe_area.kbd_px : 0;
      uint32_t slot_h = (comp->transform.phys_h > comp->safe_area.top_px + comp->safe_area.bottom_px + kbd_h)
                        ? (comp->transform.phys_h - comp->safe_area.top_px - comp->safe_area.bottom_px - kbd_h) : 200;
      struct silex_surface *s;
      /* Check mapped xdg_popups above active L1 first (hamburger menus & popovers!) */
      if (layer == SILEX_LAYER_L1_APP && comp->active_l1) {
         uint32_t ref_w = comp->active_l1->configured_w ? comp->active_l1->configured_w : 360U;
         wl_list_for_each(s, &comp->surfaces, link) {
            if (!s->mapped || !s->is_popup || s->popup_parent != comp->active_l1)
               continue;
            uint32_t bsc = (s->buffer_scale > 0) ? (uint32_t)s->buffer_scale : 1;
            uint32_t pw = (s->width * comp->transform.phys_w) / (ref_w * bsc);
            uint32_t ph = (s->height * comp->transform.phys_w) / (ref_w * bsc);
            if (px >= (double)s->x && px < (double)(s->x + (int32_t)pw) &&
                py >= (double)s->y && py < (double)(s->y + (int32_t)ph)) {
               return s;
            }
         }
         /* Tap outside open popup -> dismiss popup cleanly */
         wl_list_for_each(s, &comp->surfaces, link) {
            if (s->mapped && s->is_popup && s->popup_parent == comp->active_l1 && s->xdg_popup_res)
               xdg_popup_send_popup_done(s->xdg_popup_res);
         }
      }
      wl_list_for_each(s, &comp->surfaces, link) {
         if (!s->mapped || s->is_popup || !s->xdg_toplevel_res || s->layer != (enum silex_layer)layer)
            continue;
         if (layer == SILEX_LAYER_L1_APP && s != comp->active_l1)
            continue;
         uint32_t sw = (layer == SILEX_LAYER_L1_APP) ? comp->transform.phys_w : s->width;
         uint32_t sh = (layer == SILEX_LAYER_L1_APP) ? slot_h : s->height;
         if (px >= (double)s->x && px < (double)(s->x + (int32_t)sw) &&
             py >= (double)s->y && py < (double)(s->y + (int32_t)sh)) {
            return s;
         }
      }
   }
   return NULL;
}

/* =========================================================================
 * Public Wayland server init / frame-done / fini
 * ========================================================================= */
void
silex_wayland_send_frame_done(struct silex_compositor *comp, uint32_t msec)
{
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (!s->mapped)
         continue;
      /* Occlusion culling: skip frame callbacks for hidden surfaces when locked */
      if (comp->is_locked && s->layer != SILEX_LAYER_L5_LOCK)
         continue;
      struct silex_frame_cb *cb, *tmp;
      wl_list_for_each_safe(cb, tmp, &s->frame_cbs, link) {
         wl_callback_send_done(cb->res, msec);
         wl_resource_destroy(cb->res);
      }
   }
}

bool
silex_wayland_init(struct silex_compositor *comp)
{
   g_comp_ref = comp;
   wl_list_init(&comp->surfaces);
   wl_list_init(&comp->outputs);
   wl_list_init(&comp->data_devices);

   wl_display_init_shm(comp->display);
   wl_global_create(comp->display, &wl_compositor_interface, 5, comp, bind_compositor);
   wl_global_create(comp->display, &wl_output_interface, 4, comp, bind_output);
   wl_global_create(comp->display, &wl_seat_interface, 7, comp, bind_seat);
   wl_global_create(comp->display, &wl_data_device_manager_interface, 3, comp, bind_data_device_manager);
   wl_global_create(comp->display, &xdg_wm_base_interface, 5, comp, bind_xdg_wm_base);
   wl_global_create(comp->display, &zwp_linux_dmabuf_v1_interface, 4, comp, bind_linux_dmabuf);

   comp->socket_name = wl_display_add_socket_auto(comp->display);
   if (!comp->socket_name) {
      fprintf(stderr, "[silex-wl] wl_display_add_socket_auto failed\n");
      return false;
   }
   /* Allow non-root GUI apps (e.g. Nautilus as uid=1000) to connect to wayland-0 */
   const char *rdir = getenv("XDG_RUNTIME_DIR");
   if (rdir) {
      chmod(rdir, 0755);
      char spath[256];
      snprintf(spath, sizeof(spath), "%s/%s", rdir, comp->socket_name);
      chmod(spath, 0777);
   }
   fprintf(stderr, "[silex-wl] Wayland server listening on %s\n", comp->socket_name);
   return true;
}

void
silex_wayland_fini(struct silex_compositor *comp)
{
   (void)comp;
   g_comp_ref = NULL;
}
