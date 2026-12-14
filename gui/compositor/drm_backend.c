#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include "silex.h"

static uint32_t
find_prop_id(int fd, uint32_t obj_id, uint32_t obj_type, const char *name)
{
   drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
   if (!props)
      return 0;
   uint32_t id = 0;
   for (uint32_t i = 0; i < props->count_props; i++) {
      drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
      if (p) {
         if (strcmp(p->name, name) == 0)
            id = p->prop_id;
         drmModeFreeProperty(p);
      }
      if (id)
         break;
   }
   drmModeFreeObjectProperties(props);
   return id;
}

static uint64_t
get_prop_val(int fd, uint32_t obj_id, uint32_t obj_type, const char *name)
{
   drmModeObjectProperties *props = drmModeObjectGetProperties(fd, obj_id, obj_type);
   if (!props)
      return 0;
   uint64_t val = 0;
   for (uint32_t i = 0; i < props->count_props; i++) {
      drmModePropertyRes *p = drmModeGetProperty(fd, props->props[i]);
      if (p) {
         if (strcmp(p->name, name) == 0) {
            val = props->prop_values[i];
            drmModeFreeProperty(p);
            break;
         }
         drmModeFreeProperty(p);
      }
   }
   drmModeFreeObjectProperties(props);
   return val;
}

struct gbm_fb_data {
   int drm_fd;
   uint32_t fb_id;
};

static void
gbm_fb_destroy_cb(struct gbm_bo *bo, void *data)
{
   (void)bo;
   struct gbm_fb_data *fb = data;
   if (fb) {
      if (fb->fb_id)
         drmModeRmFB(fb->drm_fd, fb->fb_id);
      free(fb);
   }
}

static uint32_t
drm_fb_from_gbm_bo(int drm_fd, struct gbm_bo *bo)
{
   struct gbm_fb_data *fb = gbm_bo_get_user_data(bo);
   if (fb)
      return fb->fb_id;

   uint32_t w = gbm_bo_get_width(bo);
   uint32_t h = gbm_bo_get_height(bo);
   uint32_t stride = gbm_bo_get_stride(bo);
   uint32_t handle = gbm_bo_get_handle(bo).u32;
   uint32_t handles[4] = { handle, 0, 0, 0 };
   uint32_t strides[4] = { stride, 0, 0, 0 };
   uint32_t offsets[4] = { 0, 0, 0, 0 };
   uint32_t fb_id = 0;

   if (drmModeAddFB2(drm_fd, w, h, DRM_FORMAT_XRGB8888, handles, strides, offsets, &fb_id, 0) != 0) {
      fprintf(stderr, "[silex-drm] drmModeAddFB2(gbm) failed: %s\n", strerror(errno));
      return 0;
   }

   fb = calloc(1, sizeof(*fb));
   fb->drm_fd = drm_fd;
   fb->fb_id = fb_id;
   gbm_bo_set_user_data(bo, fb, gbm_fb_destroy_cb);
   return fb_id;
}

static uint32_t
drm_fb_from_dmabuf(struct silex_drm *drm, struct silex_dmabuf *db)
{
   if (db->drm_fb_id)
      return db->drm_fb_id;

   uint32_t fmt = db->format;
   if (fmt == DRM_FORMAT_ARGB8888)
      fmt = DRM_FORMAT_XRGB8888; /* Primary plane scanout */
   else if (fmt == DRM_FORMAT_ABGR8888)
      fmt = DRM_FORMAT_XBGR8888;
   else if (fmt != DRM_FORMAT_XRGB8888 && fmt != DRM_FORMAT_XBGR8888)
      return 0;

   uint32_t handle = 0;
   if (drmPrimeFDToHandle(drm->fd, db->fd, &handle) != 0)
      return 0;

   uint32_t handles[4] = { handle, 0, 0, 0 };
   uint32_t strides[4] = { db->stride, 0, 0, 0 };
   uint32_t offsets[4] = { db->offset, 0, 0, 0 };
   uint32_t fb_id = 0;
   if (drmModeAddFB2(drm->fd, db->width, db->height, fmt, handles, strides, offsets, &fb_id, 0) != 0) {
      struct drm_gem_close gc = { .handle = handle };
      ioctl(drm->fd, DRM_IOCTL_GEM_CLOSE, &gc);
      return 0;
   }

   db->drm_fd = drm->fd;
   db->drm_handle = handle;
   db->drm_fb_id = fb_id;
   return fb_id;
}

void
silex_drm_dmabuf_destroy_fb(struct silex_dmabuf *db)
{
   if (!db)
      return;
   if (db->drm_fb_id && db->drm_fd >= 0) {
      drmModeRmFB(db->drm_fd, db->drm_fb_id);
      db->drm_fb_id = 0;
   }
   if (db->drm_handle && db->drm_fd >= 0) {
      struct drm_gem_close gc = { .handle = db->drm_handle };
      ioctl(db->drm_fd, DRM_IOCTL_GEM_CLOSE, &gc);
      db->drm_handle = 0;
   }
}

/* Check if a single fullscreen DMA-BUF surface qualifies for Direct Scanout */
static struct silex_surface *
find_direct_scanout_candidate(struct silex_compositor *comp)
{
   if (comp->is_locked || comp->drm.sw_mode)
      return NULL;

   struct silex_surface *cand = NULL;
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (!s->mapped || !s->buffer_res)
         continue;
      if (cand)
         return NULL; /* >1 visible surface: must compose */
      cand = s;
   }
   if (!cand || !cand->dmabuf)
      return NULL;
   if (cand->x != 0 || cand->y != 0)
      return NULL;
   if (cand->dmabuf->width != comp->transform.phys_w ||
       cand->dmabuf->height != comp->transform.phys_h)
      return NULL;
   if (cand->dmabuf->modifier != DRM_FORMAT_MOD_LINEAR &&
       cand->dmabuf->modifier != DRM_FORMAT_MOD_INVALID)
      return NULL;
   return cand;
}

static bool
drm_atomic_commit_fb(struct silex_compositor *comp, uint32_t fb_id)
{
   struct silex_drm *drm = &comp->drm;
   drmModeAtomicReq *req = drmModeAtomicAlloc();
   if (!req)
      return false;

   uint32_t flags = DRM_MODE_ATOMIC_NONBLOCK | DRM_MODE_PAGE_FLIP_EVENT;
   if (drm->modeset_needed) {
      flags = DRM_MODE_ATOMIC_ALLOW_MODESET | DRM_MODE_PAGE_FLIP_EVENT;
      drmModeAtomicAddProperty(req, drm->conn_id, drm->props.conn_crtc_id, drm->crtc_id);
      drmModeAtomicAddProperty(req, drm->crtc_id, drm->props.crtc_active, 1);
      drmModeAtomicAddProperty(req, drm->crtc_id, drm->props.crtc_mode_id, drm->mode_blob_id);
   }

   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_fb_id, fb_id);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_id, drm->crtc_id);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_src_x, 0);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_src_y, 0);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_src_w, (uint64_t)drm->mode.hdisplay << 16);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_src_h, (uint64_t)drm->mode.vdisplay << 16);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_x, 0);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_y, 0);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_w, drm->mode.hdisplay);
   drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_h, drm->mode.vdisplay);

   int ret = drmModeAtomicCommit(drm->fd, req, flags, comp);
   drmModeAtomicFree(req);
   if (ret != 0) {
      fprintf(stderr, "[silex-drm] AtomicCommit(fb=%u, flags=0x%x) failed: %s\n",
              fb_id, flags, strerror(errno));
      return false;
   }
   drm->modeset_needed = false;
   drm->page_flip_pending = true;
   return true;
}

static void
drm_present_frame(struct silex_compositor *comp)
{
   struct silex_drm *drm = &comp->drm;
   if (!drm->powered_on || drm->page_flip_pending)
      return;
   bool anim_more = silex_shell_tick_anim(comp);
   if (!comp->output_dirty && !anim_more) {
      comp->idle_skips++;
      return;
   }
   comp->output_dirty = anim_more;

   /* Fast-path 1: Direct Scanout */
   struct silex_surface *ds = find_direct_scanout_candidate(comp);
   if (ds) {
      uint32_t ds_fb = drm_fb_from_dmabuf(drm, ds->dmabuf);
      if (ds_fb && drm_atomic_commit_fb(comp, ds_fb)) {
         drm->scanout_buf_next = ds->buffer_res;
         drm->direct_scanout_frames++;
         return;
      }
   }

   /* Path 2: Software fallback */
   if (drm->sw_mode) {
      silex_sw_render_frame(comp);
      uint32_t fb_id = drm->dumb_fb[drm->dumb_idx];
      drm->dumb_idx ^= 1;
      drm_atomic_commit_fb(comp, fb_id);
      drm->composed_frames++;
      return;
   }

   /* Path 3: GLES 3.0 Hardware Composition on GBM */
   silex_gl_render_frame(comp);
   struct gbm_bo *bo = gbm_surface_lock_front_buffer(drm->gbm_surf);
   if (!bo) {
      fprintf(stderr, "[silex-drm] gbm_surface_lock_front_buffer failed\n");
      return;
   }
   uint32_t fb_id = drm_fb_from_gbm_bo(drm->fd, bo);
   if (!fb_id || !drm_atomic_commit_fb(comp, fb_id)) {
      gbm_surface_release_buffer(drm->gbm_surf, bo);
      return;
   }
   drm->next_bo = bo;
   drm->composed_frames++;
}

void
silex_drm_schedule_repaint(struct silex_compositor *comp)
{
   if (!comp->running)
      return;
   comp->output_dirty = true;
   if (!comp->drm.page_flip_pending && comp->drm.powered_on)
      drm_present_frame(comp);
}

static void
page_flip_handler(int fd, unsigned int frame, unsigned int sec, unsigned int usec, void *data)
{
   (void)fd; (void)frame;
   struct silex_compositor *comp = data;
   struct silex_drm *drm = &comp->drm;

   if (drm->current_bo && drm->next_bo) {
      gbm_surface_release_buffer(drm->gbm_surf, drm->current_bo);
   }
   if (drm->next_bo) {
      drm->current_bo = drm->next_bo;
      drm->next_bo = NULL;
   }
   if (drm->scanout_buf_cur && drm->scanout_buf_cur != drm->scanout_buf_next) {
      wl_buffer_send_release(drm->scanout_buf_cur);
   }
   drm->scanout_buf_cur = drm->scanout_buf_next;
   drm->scanout_buf_next = NULL;

   drm->page_flip_pending = false;

   uint32_t msec = sec * 1000U + usec / 1000U;
   silex_wayland_send_frame_done(comp, msec);

   if ((comp->output_dirty || comp->anim.active) && drm->powered_on)
      drm_present_frame(comp);
}

static int
drm_fd_event_cb(int fd, uint32_t mask, void *data)
{
   (void)mask; (void)data;
   drmEventContext ev = {
      .version = DRM_EVENT_CONTEXT_VERSION,
      .page_flip_handler = page_flip_handler,
   };
   drmHandleEvent(fd, &ev);
   return 0;
}

bool
silex_drm_set_power(struct silex_compositor *comp, bool on)
{
   struct silex_drm *drm = &comp->drm;
   if (drm->powered_on == on)
      return true;

   drmModeAtomicReq *req = drmModeAtomicAlloc();
   if (!req)
      return false;

   if (!on) {
      /* Lock-before-sleep security red line: engage L5 lock BEFORE turning display OFF */
      silex_lock_engage(comp);
      drmModeAtomicAddProperty(req, drm->conn_id, drm->props.conn_crtc_id, 0);
      drmModeAtomicAddProperty(req, drm->crtc_id, drm->props.crtc_active, 0);
      drmModeAtomicAddProperty(req, drm->crtc_id, drm->props.crtc_mode_id, 0);
      drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_fb_id, 0);
      drmModeAtomicAddProperty(req, drm->plane_id, drm->props.plane_crtc_id, 0);
      int ret = drmModeAtomicCommit(drm->fd, req, DRM_MODE_ATOMIC_ALLOW_MODESET, NULL);
      drmModeAtomicFree(req);
      if (ret != 0) {
         fprintf(stderr, "[silex-drm] power OFF commit failed: %s\n", strerror(errno));
         return false;
      }
      drm->powered_on = false;
      drm->page_flip_pending = false;
      fprintf(stderr, "[silex-drm] Display powered OFF (ACTIVE=0)\n");
      return true;
   }

   drmModeAtomicFree(req);
   drm->powered_on = true;
   drm->modeset_needed = true;
   comp->output_dirty = true;
   drm_present_frame(comp);
   fprintf(stderr, "[silex-drm] Display powered ON (ACTIVE=1)\n");
   return true;
}

static bool
drm_create_dumb_buffers(struct silex_drm *drm)
{
   for (int i = 0; i < 2; i++) {
      struct drm_mode_create_dumb creq = {
         .width = drm->mode.hdisplay,
         .height = drm->mode.vdisplay,
         .bpp = 32,
      };
      if (ioctl(drm->fd, DRM_IOCTL_MODE_CREATE_DUMB, &creq) < 0)
         return false;
      drm->dumb_handle[i] = creq.handle;
      drm->dumb_pitch = creq.pitch;
      drm->dumb_size = creq.size;

      uint32_t h[4] = { creq.handle }, s[4] = { creq.pitch }, o[4] = { 0 };
      if (drmModeAddFB2(drm->fd, creq.width, creq.height, DRM_FORMAT_XRGB8888, h, s, o, &drm->dumb_fb[i], 0) != 0)
         return false;

      struct drm_mode_map_dumb mreq = { .handle = creq.handle };
      if (ioctl(drm->fd, DRM_IOCTL_MODE_MAP_DUMB, &mreq) < 0)
         return false;
      drm->dumb_map[i] = mmap(0, creq.size, PROT_READ | PROT_WRITE, MAP_SHARED, drm->fd, mreq.offset);
      if (drm->dumb_map[i] == MAP_FAILED)
         return false;
      memset(drm->dumb_map[i], 0, creq.size);
   }
   return true;
}

bool
silex_drm_init(struct silex_compositor *comp, const char *card_path, bool sw_mode)
{
   struct silex_drm *drm = &comp->drm;
   drm->sw_mode = sw_mode;
   drm->fd = open(card_path, O_RDWR | O_CLOEXEC);
   if (drm->fd < 0) {
      fprintf(stderr, "[silex-drm] open(%s) failed: %s\n", card_path, strerror(errno));
      return false;
   }

   /* Detect render node dev_t for zwp_linux_dmabuf_v1 feedback */
   struct stat st;
   if (stat("/dev/dri/renderD129", &st) == 0)
      drm->render_dev = st.st_rdev;
   else if (stat("/dev/dri/renderD128", &st) == 0)
      drm->render_dev = st.st_rdev;

   if (drmSetClientCap(drm->fd, DRM_CLIENT_CAP_UNIVERSAL_PLANES, 1) != 0 ||
       drmSetClientCap(drm->fd, DRM_CLIENT_CAP_ATOMIC, 1) != 0) {
      fprintf(stderr, "[silex-drm] Atomic KMS not supported on %s\n", card_path);
      return false;
   }

   drmModeRes *res = drmModeGetResources(drm->fd);
   if (!res)
      return false;

   drmModeConnector *conn = NULL;
   for (int i = 0; i < res->count_connectors; i++) {
      drmModeConnector *c = drmModeGetConnector(drm->fd, res->connectors[i]);
      if (c && c->connection == DRM_MODE_CONNECTED && c->count_modes > 0) {
         conn = c;
         break;
      }
      if (c) drmModeFreeConnector(c);
   }
   if (!conn) {
      fprintf(stderr, "[silex-drm] No connected display found\n");
      drmModeFreeResources(res);
      return false;
   }

   drm->conn_id = conn->connector_id;
   drm->mode = conn->modes[0];
   for (int i = 0; i < conn->count_modes; i++) {
      if (conn->modes[i].type & DRM_MODE_TYPE_PREFERRED) {
         drm->mode = conn->modes[i];
         break;
      }
   }

   /* Pick CRTC */
   int crtc_idx = -1;
   if (conn->encoder_id) {
      drmModeEncoder *enc = drmModeGetEncoder(drm->fd, conn->encoder_id);
      if (enc) {
         for (int i = 0; i < res->count_crtcs; i++) {
            if (enc->possible_crtcs & (1u << i)) {
               drm->crtc_id = res->crtcs[i];
               crtc_idx = i;
               break;
            }
         }
         drmModeFreeEncoder(enc);
      }
   }
   if (crtc_idx < 0 && res->count_crtcs > 0) {
      drm->crtc_id = res->crtcs[0];
      crtc_idx = 0;
   }
   drmModeFreeConnector(conn);
   drmModeFreeResources(res);

   /* Pick Primary Plane for this CRTC */
   drmModePlaneRes *pres = drmModeGetPlaneResources(drm->fd);
   if (!pres)
      return false;
   for (uint32_t i = 0; i < pres->count_planes; i++) {
      drmModePlane *p = drmModeGetPlane(drm->fd, pres->planes[i]);
      if (!p) continue;
      if ((p->possible_crtcs & (1u << crtc_idx)) &&
          get_prop_val(drm->fd, p->plane_id, DRM_MODE_OBJECT_PLANE, "type") == DRM_PLANE_TYPE_PRIMARY) {
         drm->plane_id = p->plane_id;
         drmModeFreePlane(p);
         break;
      }
      drmModeFreePlane(p);
   }
   drmModeFreePlaneResources(pres);

   if (!drm->plane_id || !drm->crtc_id) {
      fprintf(stderr, "[silex-drm] Failed to find CRTC/Primary Plane\n");
      return false;
   }

   /* Cache Atomic property IDs */
   drm->props.conn_crtc_id = find_prop_id(drm->fd, drm->conn_id, DRM_MODE_OBJECT_CONNECTOR, "CRTC_ID");
   drm->props.crtc_active  = find_prop_id(drm->fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC, "ACTIVE");
   drm->props.crtc_mode_id = find_prop_id(drm->fd, drm->crtc_id, DRM_MODE_OBJECT_CRTC, "MODE_ID");
   drm->props.plane_fb_id  = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "FB_ID");
   drm->props.plane_crtc_id= find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_ID");
   drm->props.plane_src_x  = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_X");
   drm->props.plane_src_y  = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_Y");
   drm->props.plane_src_w  = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_W");
   drm->props.plane_src_h  = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "SRC_H");
   drm->props.plane_crtc_x = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_X");
   drm->props.plane_crtc_y = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_Y");
   drm->props.plane_crtc_w = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_W");
   drm->props.plane_crtc_h = find_prop_id(drm->fd, drm->plane_id, DRM_MODE_OBJECT_PLANE, "CRTC_H");

   if (drmModeCreatePropertyBlob(drm->fd, &drm->mode, sizeof(drm->mode), &drm->mode_blob_id) != 0)
      return false;

   comp->transform.phys_w = drm->mode.hdisplay;
   comp->transform.phys_h = drm->mode.vdisplay;
   comp->transform.scale  = 2;
   comp->transform.rotation = 0;
   comp->safe_area.top_px = 36 * comp->transform.scale;    /* 72px: clears Redmi 9A top waterdrop notch */
   comp->safe_area.bottom_px = 40 * comp->transform.scale; /* 80px: restored comfortable L4 nav bar */
   comp->safe_area.kbd_px = 250 * comp->transform.scale;   /* 500px: L2 iOS-scale keyboard */

   if (sw_mode) {
      if (!drm_create_dumb_buffers(drm)) {
         fprintf(stderr, "[silex-drm] Failed to create dumb buffers\n");
         return false;
      }
   } else {
      drm->gbm = gbm_create_device(drm->fd);
      if (!drm->gbm) {
         fprintf(stderr, "[silex-drm] gbm_create_device failed\n");
         return false;
      }
      drm->gbm_surf = gbm_surface_create(drm->gbm, drm->mode.hdisplay, drm->mode.vdisplay,
                                         GBM_FORMAT_XRGB8888,
                                         GBM_BO_USE_SCANOUT | GBM_BO_USE_RENDERING);
      if (!drm->gbm_surf) {
         fprintf(stderr, "[silex-drm] gbm_surface_create failed\n");
         return false;
      }
   }

   drm->powered_on = true;
   drm->modeset_needed = true;
   drm->event_src = wl_event_loop_add_fd(comp->loop, drm->fd, WL_EVENT_READABLE, drm_fd_event_cb, comp);

   fprintf(stderr, "[silex-drm] Atomic KMS ready: %s %ux%u@%uHz (conn=%u crtc=%u plane=%u mode=%s)\n",
           card_path, drm->mode.hdisplay, drm->mode.vdisplay, drm->mode.vrefresh,
           drm->conn_id, drm->crtc_id, drm->plane_id, sw_mode ? "SW-DUMB" : "GBM-GLES3");
   return true;
}

void
silex_drm_fini(struct silex_compositor *comp)
{
   struct silex_drm *drm = &comp->drm;
   if (drm->event_src) {
      wl_event_source_remove(drm->event_src);
      drm->event_src = NULL;
   }
   if (!drm->sw_mode)
      silex_gl_fini(comp);
   if (drm->current_bo && drm->gbm_surf) {
      gbm_surface_release_buffer(drm->gbm_surf, drm->current_bo);
      drm->current_bo = NULL;
   }
   if (drm->next_bo && drm->gbm_surf) {
      gbm_surface_release_buffer(drm->gbm_surf, drm->next_bo);
      drm->next_bo = NULL;
   }
   if (drm->gbm_surf)
      gbm_surface_destroy(drm->gbm_surf);
   if (drm->gbm)
      gbm_device_destroy(drm->gbm);
   for (int i = 0; i < 2; i++) {
      if (drm->dumb_map[i]) munmap(drm->dumb_map[i], drm->dumb_size);
      if (drm->dumb_fb[i]) drmModeRmFB(drm->fd, drm->dumb_fb[i]);
      if (drm->dumb_handle[i]) {
         struct drm_mode_destroy_dumb d = { .handle = drm->dumb_handle[i] };
         ioctl(drm->fd, DRM_IOCTL_MODE_DESTROY_DUMB, &d);
      }
   }
   if (drm->mode_blob_id)
      drmModeDestroyPropertyBlob(drm->fd, drm->mode_blob_id);
   if (drm->fd >= 0)
      close(drm->fd);
}
