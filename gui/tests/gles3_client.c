#include <EGL/egl.h>
#include <GLES3/gl3.h>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <wayland-client.h>
#include <wayland-egl.h>

#include "xdg-shell-client-protocol.h"

struct client_state {
   struct wl_display *display;
   struct wl_compositor *compositor;
   struct xdg_wm_base *wm_base;
   struct wl_surface *surface;
   struct xdg_surface *xdg_surface;
   struct xdg_toplevel *xdg_toplevel;
   struct wl_egl_window *egl_win;
   EGLDisplay egl_dpy;
   EGLContext egl_ctx;
   EGLSurface egl_surf;
   int width, height;
   bool configured;
   int max_frames;
   int frames;
   double t0_ms;
};

static double now_ms(void) {
   struct timespec ts;
   clock_gettime(CLOCK_MONOTONIC, &ts);
   return ts.tv_sec * 1000.0 + ts.tv_nsec / 1e6;
}

static void wm_ping(void *d, struct xdg_wm_base *wm, uint32_t ser) { (void)d; xdg_wm_base_pong(wm, ser); }
static const struct xdg_wm_base_listener wm_listener = { .ping = wm_ping };

static void toplevel_cfg(void *d, struct xdg_toplevel *t, int32_t w, int32_t h, struct wl_array *st) {
   (void)t; (void)st;
   struct client_state *s = d;
   if (w > 0 && h > 0) { s->width = w; s->height = h; }
}
static void toplevel_close(void *d, struct xdg_toplevel *t) { (void)t; ((struct client_state*)d)->max_frames = 0; }
static const struct xdg_toplevel_listener toplevel_listener = { .configure = toplevel_cfg, .close = toplevel_close };

static void xdg_surf_cfg(void *d, struct xdg_surface *xs, uint32_t ser) {
   struct client_state *s = d;
   xdg_surface_ack_configure(xs, ser);
   s->configured = true;
}
static const struct xdg_surface_listener xdg_surf_listener = { .configure = xdg_surf_cfg };

static void reg_global(void *d, struct wl_registry *reg, uint32_t name, const char *iface, uint32_t ver) {
   (void)ver;
   struct client_state *s = d;
   if (strcmp(iface, wl_compositor_interface.name) == 0)
      s->compositor = wl_registry_bind(reg, name, &wl_compositor_interface, 4);
   else if (strcmp(iface, xdg_wm_base_interface.name) == 0) {
      s->wm_base = wl_registry_bind(reg, name, &xdg_wm_base_interface, 1);
      xdg_wm_base_add_listener(s->wm_base, &wm_listener, s);
   }
}
static void reg_remove(void *d, struct wl_registry *r, uint32_t n) { (void)d;(void)r;(void)n; }
static const struct wl_registry_listener reg_listener = { .global = reg_global, .global_remove = reg_remove };

int main(int argc, char **argv) {
   struct client_state st = { .width = 720, .height = 1600, .max_frames = (argc > 1 ? atoi(argv[1]) : 180) };

   st.display = wl_display_connect(NULL);
   if (!st.display) { fprintf(stderr, "[gles3-client] wl_display_connect failed\n"); return 1; }
   struct wl_registry *reg = wl_display_get_registry(st.display);
   wl_registry_add_listener(reg, &reg_listener, &st);
   wl_display_roundtrip(st.display);

   st.surface = wl_compositor_create_surface(st.compositor);
   st.xdg_surface = xdg_wm_base_get_xdg_surface(st.wm_base, st.surface);
   xdg_surface_add_listener(st.xdg_surface, &xdg_surf_listener, &st);
   st.xdg_toplevel = xdg_surface_get_toplevel(st.xdg_surface);
   xdg_toplevel_add_listener(st.xdg_toplevel, &toplevel_listener, &st);
   xdg_toplevel_set_title(st.xdg_toplevel, "Silex Gate1 GLES3");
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
   bool native_hi = (argc > 2 && strcmp(argv[2], "native") == 0);
   if (native_hi) {
      st.width *= 2;
      st.height = 1600 - 62 - 44; /* exact 720x1494 1:1 native slot for MTK disp_ovl0 HW Overlay! */
      wl_surface_set_buffer_scale(st.surface, 2);
   }
   st.egl_win = wl_egl_window_create(st.surface, st.width, st.height);
   st.egl_surf = eglCreateWindowSurface(st.egl_dpy, cfg, (EGLNativeWindowType)st.egl_win, NULL);
   if (st.egl_surf == EGL_NO_SURFACE || !eglMakeCurrent(st.egl_dpy, st.egl_surf, st.egl_surf, st.egl_ctx)) {
      fprintf(stderr, "[gles3-client] eglCreateWindowSurface/MakeCurrent failed (err=0x%x)\n", eglGetError());
      return 1;
   }
   eglSwapInterval(st.egl_dpy, 1);

   fprintf(stderr, "[gles3-client] GL_VENDOR=%s GL_RENDERER=%s GL_VERSION=%s (%dx%d)\n",
           glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION),
           st.width, st.height);

   st.t0_ms = now_ms();
   for (st.frames = 0; st.frames < st.max_frames; st.frames++) {
      float t = st.frames * 0.05f;
      glViewport(0, 0, st.width, st.height);
      glClearColor(0.5f + 0.5f * sinf(t), 0.5f + 0.5f * sinf(t + 2.094f), 0.5f + 0.5f * sinf(t + 4.188f), 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      if (!eglSwapBuffers(st.egl_dpy, st.egl_surf)) {
         fprintf(stderr, "[gles3-client] eglSwapBuffers failed at f=%d err=0x%x\n", st.frames, eglGetError());
         break;
      }
      wl_display_dispatch_pending(st.display);
   }
   double dt = now_ms() - st.t0_ms;
   fprintf(stderr, "[gles3-client] DONE %d frames in %.1f ms (%.1f FPS)\n",
           st.frames, dt, st.frames * 1000.0 / dt);
   return 0;
}
