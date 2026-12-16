#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-protocol.h>

#include "silex.h"
#include "font_ios_ui.h"
#include "font_clock_hd.h"
#include "icons_ios.h"

static GLuint
compile_program(const char *vs_src, const char *fs_src)
{
   GLuint vs = glCreateShader(GL_VERTEX_SHADER);
   glShaderSource(vs, 1, &vs_src, NULL);
   glCompileShader(vs);
   GLint ok = 0;
   glGetShaderiv(vs, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetShaderInfoLog(vs, sizeof(log), NULL, log);
      fprintf(stderr, "[silex-gl] VS err: %s\n", log);
      return 0;
   }

   GLuint fs = glCreateShader(GL_FRAGMENT_SHADER);
   glShaderSource(fs, 1, &fs_src, NULL);
   glCompileShader(fs);
   glGetShaderiv(fs, GL_COMPILE_STATUS, &ok);
   if (!ok) {
      char log[512];
      glGetShaderInfoLog(fs, sizeof(log), NULL, log);
      fprintf(stderr, "[silex-gl] FS err: %s\n", log);
      return 0;
   }

   GLuint prog = glCreateProgram();
   glAttachShader(prog, vs);
   glAttachShader(prog, fs);
   glLinkProgram(prog);
   glGetProgramiv(prog, GL_LINK_STATUS, &ok);
   glDeleteShader(vs);
   glDeleteShader(fs);
   if (!ok) {
      char log[512];
      glGetProgramInfoLog(prog, sizeof(log), NULL, log);
      fprintf(stderr, "[silex-gl] Link err: %s\n", log);
      return 0;
   }
   return prog;
}

bool
silex_gl_init(struct silex_compositor *comp)
{
   struct silex_gl *gl = &comp->gl;

   gl->dpy = eglGetPlatformDisplay(EGL_PLATFORM_GBM_KHR, comp->drm.gbm, NULL);
   if (gl->dpy == EGL_NO_DISPLAY || !eglInitialize(gl->dpy, NULL, NULL)) {
      fprintf(stderr, "[silex-gl] eglInitialize(GBM) failed\n");
      return false;
   }
   eglBindAPI(EGL_OPENGL_ES_API);

   EGLint cfg_attr[] = {
      EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
      EGL_RENDERABLE_TYPE, EGL_OPENGL_ES3_BIT,
      EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8,
      EGL_NONE
   };
   EGLConfig cfgs[32];
   EGLint count = 0;
   if (!eglChooseConfig(gl->dpy, cfg_attr, cfgs, 32, &count) || count < 1) {
      fprintf(stderr, "[silex-gl] eglChooseConfig failed (err=0x%x)\n", eglGetError());
      return false;
   }
   gl->cfg = cfgs[0];
   for (EGLint i = 0; i < count; i++) {
      EGLint vid = 0;
      if (eglGetConfigAttrib(gl->dpy, cfgs[i], EGL_NATIVE_VISUAL_ID, &vid) &&
          (uint32_t)vid == GBM_FORMAT_XRGB8888) {
         gl->cfg = cfgs[i];
         break;
      }
   }

   EGLint ctx_attr[] = { EGL_CONTEXT_CLIENT_VERSION, 3, EGL_NONE };
   gl->ctx = eglCreateContext(gl->dpy, gl->cfg, EGL_NO_CONTEXT, ctx_attr);
   if (gl->ctx == EGL_NO_CONTEXT) {
      fprintf(stderr, "[silex-gl] eglCreateContext failed\n");
      return false;
   }

   gl->surf = eglCreateWindowSurface(gl->dpy, gl->cfg, (EGLNativeWindowType)comp->drm.gbm_surf, NULL);
   if (gl->surf == EGL_NO_SURFACE || !eglMakeCurrent(gl->dpy, gl->surf, gl->surf, gl->ctx)) {
      fprintf(stderr, "[silex-gl] eglCreateWindowSurface/MakeCurrent failed\n");
      return false;
   }
   /* Disable redundant EGL vsync wait — DRM Atomic page_flip_handler paces exact 60Hz! */
   eglSwapInterval(gl->dpy, 0);

   gl->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
   gl->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
   gl->image_target_tex2d = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");
   gl->create_sync = (PFNEGLCREATESYNCKHRPROC)eglGetProcAddress("eglCreateSyncKHR");
   gl->destroy_sync = (PFNEGLDESTROYSYNCKHRPROC)eglGetProcAddress("eglDestroySyncKHR");
   gl->dup_native_fence_fd = (PFNEGLDUPNATIVEFENCEFDANDROIDPROC)eglGetProcAddress("eglDupNativeFenceFDANDROID");
   gl->last_fence_fd = -1;

   const char *vs_solid =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "uniform vec4 u_rect;\n" /* x, y, w, h in NDC [-1..1] */
      "void main() {\n"
      "  vec2 p = u_rect.xy + a_pos * u_rect.zw;\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "}\n";
   const char *fs_solid =
      "#version 300 es\n"
      "precision mediump float;\n"
      "uniform vec4 u_color;\n"
      "out vec4 o_col;\n"
      "void main() { o_col = u_color; }\n";
   gl->prog_solid = compile_program(vs_solid, fs_solid);
   gl->u_solid_rect = glGetUniformLocation(gl->prog_solid, "u_rect");
   gl->u_solid_color = glGetUniformLocation(gl->prog_solid, "u_color");

   const char *vs_tex =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "uniform vec4 u_rect;\n"
      "out vec2 v_uv;\n"
      "void main() {\n"
      "  vec2 p = u_rect.xy + a_pos * u_rect.zw;\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_uv = vec2(a_pos.x, 1.0 - a_pos.y);\n"
      "}\n";
   const char *fs_tex =
      "#version 300 es\n"
      "precision mediump float;\n"
      "uniform sampler2D u_samp;\n"
      "uniform float u_alpha;\n"
      "uniform vec2 u_dim_blur;\n" /* x = brightness multiplier (pure fast dimming, no blur) */
      "in vec2 v_uv;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  vec4 c = texture(u_samp, v_uv);\n"
      "  o_col = vec4(c.rgb * u_dim_blur.x * u_alpha, c.a * u_alpha);\n"
      "}\n";
   gl->prog_tex = compile_program(vs_tex, fs_tex);
   gl->u_tex_rect = glGetUniformLocation(gl->prog_tex, "u_rect");
   gl->u_tex_samp = glGetUniformLocation(gl->prog_tex, "u_samp");
   gl->u_tex_alpha = glGetUniformLocation(gl->prog_tex, "u_alpha");
   gl->u_tex_dim_blur = glGetUniformLocation(gl->prog_tex, "u_dim_blur");

   const char *vs_glyph =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "layout(location=1) in vec2 a_uv;\n"
      "layout(location=2) in vec4 a_col;\n"
      "out vec2 v_uv;\n"
      "out vec4 v_col;\n"
      "void main() {\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "  v_uv = a_uv;\n"
      "  v_col = a_col;\n"
      "}\n";
   const char *fs_glyph =
      "#version 300 es\n"
      "precision mediump float;\n"
      "uniform sampler2D u_tex;\n"
      "in vec2 v_uv;\n"
      "in vec4 v_col;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  float a = texture(u_tex, v_uv).r;\n"
      "  o_col = vec4(v_col.rgb, v_col.a * a);\n"
      "}\n";
   gl->prog_glyph = compile_program(vs_glyph, fs_glyph);
   glGenBuffers(16, gl->text_vbo);
   glGenBuffers(16, gl->clock_vbo);
   glGenBuffers(16, gl->icon_vbo);
   for (int i = 0; i < 16; i++) {
      glBindBuffer(GL_ARRAY_BUFFER, gl->text_vbo[i]);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(16384 * 32), NULL, GL_STREAM_DRAW);
      glBindBuffer(GL_ARRAY_BUFFER, gl->clock_vbo[i]);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(128 * 32), NULL, GL_STREAM_DRAW);
      glBindBuffer(GL_ARRAY_BUFFER, gl->icon_vbo[i]);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(2048 * 32), NULL, GL_STREAM_DRAW);
   }

   glGenTextures(1, &gl->font_tex);
   glBindTexture(GL_TEXTURE_2D, gl->font_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_UI_FONT_ATLAS_W, SILEX_UI_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_ui_font_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   glGenTextures(1, &gl->clock_font_tex);
   glBindTexture(GL_TEXTURE_2D, gl->clock_font_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_CLOCK_FONT_ATLAS_W, SILEX_CLOCK_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_clock_font_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   glGenTextures(1, &gl->icon_tex);
   glBindTexture(GL_TEXTURE_2D, gl->icon_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_ICON_ATLAS_W, SILEX_ICON_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_icon_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   /* Single-pass Batched SDF rounded-rect + border shader (PowerVR GE8320 Rogue FP16, zero discard!) */
   const char *vs_sdf =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "layout(location=1) in vec2 a_local;\n"
      "layout(location=2) in vec4 a_geom;\n" /* half_w, half_h, rad, border_w */
      "layout(location=3) in vec4 a_col;\n"
      "layout(location=4) in vec4 a_bcol;\n"
      "out vec2 v_local;\n"
      "flat out vec4 v_geom;\n"
      "flat out vec4 v_col;\n"
      "flat out vec4 v_bcol;\n"
      "void main() {\n"
      "  gl_Position = vec4(a_pos, 0.0, 1.0);\n"
      "  v_local = a_local;\n"
      "  v_geom  = a_geom;\n"
      "  v_col   = a_col;\n"
      "  v_bcol  = a_bcol;\n"
      "}\n";
   const char *fs_sdf =
      "#version 300 es\n"
      "precision mediump float;\n"
      "in vec2 v_local;\n"
      "flat in vec4 v_geom;\n"
      "flat in vec4 v_col;\n"
      "flat in vec4 v_bcol;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  vec2 q = abs(v_local) - v_geom.xy + vec2(v_geom.z);\n"
      "  float m = max(q.x, q.y);\n"
      "  float d = (m > 0.0) ? (length(max(q, 0.0)) - v_geom.z) : (m - v_geom.z);\n"
      "  float fill_a = clamp(0.5 - d, 0.0, 1.0);\n"
      "  vec4 col = v_col;\n"
      "  if (v_geom.w > 0.01 && d > -v_geom.w - 1.0) {\n"
      "    float ba = clamp(d + v_geom.w + 0.5, 0.0, 1.0) * fill_a;\n"
      "    col.rgb = mix(col.rgb, v_bcol.rgb, ba * v_bcol.a);\n"
      "    col.a = max(col.a, ba * v_bcol.a);\n"
      "  }\n"
      "  o_col = vec4(col.rgb, col.a * fill_a);\n"
      "}\n";
   gl->prog_sdf = compile_program(vs_sdf, fs_sdf);
   glGenBuffers(16, gl->sdf_vbo);
   for (int i = 0; i < 16; i++) {
      glBindBuffer(GL_ARRAY_BUFFER, gl->sdf_vbo[i]);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(256 * 6 * 64), NULL, GL_STREAM_DRAW);
   }
   gl->vbo_ring_idx = 0;

   /* Dedicated lightweight vertical capsule slider shader (0..100% SDF-clipped water fill) */
   const char *vs_sl =
      "#version 300 es\n"
      "precision mediump float;\n"
      "layout(location=0) in vec2 a_pos;\n"
      "uniform vec4 u_rect;\n"
      "uniform vec4 u_size_rad_fill;\n" /* hw, hh, rad, fill_frac */
      "out vec2 v_local;\n"
      "void main() {\n"
      "  vec2 p = u_rect.xy + a_pos * u_rect.zw;\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_local = vec2((a_pos.x * 2.0 - 1.0) * u_size_rad_fill.x, (1.0 - a_pos.y * 2.0) * u_size_rad_fill.y);\n"
      "}\n";
   const char *fs_sl =
      "#version 300 es\n"
      "precision mediump float;\n"
      "uniform vec4 u_size_rad_fill;\n"
      "uniform vec4 u_bg;\n"
      "uniform vec4 u_fg;\n"
      "in vec2 v_local;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  vec2 q = abs(v_local) - u_size_rad_fill.xy + vec2(u_size_rad_fill.z);\n"
      "  float m = max(q.x, q.y);\n"
      "  float d = (m > 0.0) ? (length(max(q, 0.0)) - u_size_rad_fill.z) : (m - u_size_rad_fill.z);\n"
      "  float mask = clamp(0.5 - d, 0.0, 1.0);\n"
      "  float fill_y = u_size_rad_fill.y * (1.0 - 2.0 * u_size_rad_fill.w);\n"
      "  float fa = clamp(v_local.y - fill_y + 0.5, 0.0, 1.0);\n"
      "  vec4 col = mix(u_bg, u_fg, fa);\n"
      "  if (d > -2.4) {\n"
      "    float ba = clamp(d + 1.9, 0.0, 1.0) * mask;\n"
      "    col.rgb = mix(col.rgb, vec3(1.0), ba * 0.26 * (1.0 - fa * 0.65));\n"
      "  }\n"
      "  o_col = vec4(col.rgb, col.a * mask);\n"
      "}\n";
   gl->prog_slider = compile_program(vs_sl, fs_sl);
   gl->u_sl_rect = glGetUniformLocation(gl->prog_slider, "u_rect");
   gl->u_sl_size_rad_fill = glGetUniformLocation(gl->prog_slider, "u_size_rad_fill");
   gl->u_sl_bg = glGetUniformLocation(gl->prog_slider, "u_bg");
   gl->u_sl_fg = glGetUniformLocation(gl->prog_slider, "u_fg");

   float quad[12] = { 0,0,  1,0,  0,1,  1,0,  1,1,  0,1 };
   glGenBuffers(1, &gl->quad_vbo);
   glBindBuffer(GL_ARRAY_BUFFER, gl->quad_vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

   fprintf(stderr, "[silex-gl] GLES 3.0 ready: %s / %s / %s\n",
           glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
   return (gl->prog_solid && gl->prog_tex && gl->prog_glyph && gl->prog_sdf && gl->prog_slider);
}

void
silex_gl_fini(struct silex_compositor *comp)
{
   struct silex_gl *gl = &comp->gl;
   if (gl->dpy != EGL_NO_DISPLAY) {
      eglMakeCurrent(gl->dpy, EGL_NO_SURFACE, EGL_NO_SURFACE, EGL_NO_CONTEXT);
      if (gl->surf != EGL_NO_SURFACE) eglDestroySurface(gl->dpy, gl->surf);
      if (gl->ctx != EGL_NO_CONTEXT) eglDestroyContext(gl->dpy, gl->ctx);
      eglTerminate(gl->dpy);
   }
}

bool
silex_gl_import_dmabuf(struct silex_compositor *comp, struct silex_dmabuf *db)
{
   struct silex_gl *gl = &comp->gl;
   if (comp->drm.sw_mode || !gl->create_image || !gl->image_target_tex2d)
      return false;
   if (db->gl_tex)
      return true;

   EGLint attribs[] = {
      EGL_WIDTH, (EGLint)db->width,
      EGL_HEIGHT, (EGLint)db->height,
      EGL_LINUX_DRM_FOURCC_EXT, (EGLint)db->format,
      EGL_DMA_BUF_PLANE0_FD_EXT, db->fd,
      EGL_DMA_BUF_PLANE0_OFFSET_EXT, (EGLint)db->offset,
      EGL_DMA_BUF_PLANE0_PITCH_EXT, (EGLint)db->stride,
      EGL_NONE
   };
   db->egl_image = gl->create_image(gl->dpy, EGL_NO_CONTEXT, EGL_LINUX_DMA_BUF_EXT, NULL, attribs);
   if (db->egl_image == EGL_NO_IMAGE_KHR) {
      fprintf(stderr, "[silex-gl] eglCreateImageKHR(dmabuf %ux%u fmt=0x%x) failed\n",
              db->width, db->height, db->format);
      return false;
   }

   glGenTextures(1, &db->gl_tex);
   glBindTexture(GL_TEXTURE_2D, db->gl_tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   gl->image_target_tex2d(GL_TEXTURE_2D, db->egl_image);
   return true;
}

void
silex_gl_destroy_dmabuf(struct silex_compositor *comp, struct silex_dmabuf *db)
{
   struct silex_gl *gl = &comp->gl;
   if (!db) return;
   if (db->gl_tex) {
      glDeleteTextures(1, &db->gl_tex);
      db->gl_tex = 0;
   }
   if (db->egl_image != EGL_NO_IMAGE_KHR && gl->destroy_image) {
      gl->destroy_image(gl->dpy, db->egl_image);
      db->egl_image = EGL_NO_IMAGE_KHR;
   }
}

void
silex_gl_upload_shm(struct silex_compositor *comp, struct silex_surface *surf)
{
   if (comp->drm.sw_mode || !surf->buffer_res || surf->dmabuf)
      return;
   struct wl_shm_buffer *shm = wl_shm_buffer_get(surf->buffer_res);
   if (!shm)
      return;

   uint32_t w = (uint32_t)wl_shm_buffer_get_width(shm);
   uint32_t h = (uint32_t)wl_shm_buffer_get_height(shm);
   void *data = wl_shm_buffer_get_data(shm);
   wl_shm_buffer_begin_access(shm);
   if (!surf->shm_tex) {
      glGenTextures(1, &surf->shm_tex);
      glBindTexture(GL_TEXTURE_2D, surf->shm_tex);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
      glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
      glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
   } else {
      glBindTexture(GL_TEXTURE_2D, surf->shm_tex);
      if (surf->shm_tex_w == w && surf->shm_tex_h == h)
         glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, (GLsizei)w, (GLsizei)h, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
      else
         glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
   }
   wl_shm_buffer_end_access(shm);
   surf->shm_tex_w = w;
   surf->shm_tex_h = h;
   surf->width = w;
   surf->height = h;
}

static void
px_to_ndc_rect(const struct silex_transform *tr, int32_t x, int32_t y, uint32_t w, uint32_t h, float out[4])
{
   float fx = (float)x / (float)tr->phys_w;
   float fy = (float)y / (float)tr->phys_h;
   float fw = (float)w / (float)tr->phys_w;
   float fh = (float)h / (float)tr->phys_h;
   /* Top-left pixel (0,0) -> NDC (-1, +1), bottom-right -> (+1, -1) */
   out[0] = fx * 2.0f - 1.0f;
   out[1] = 1.0f - (fy + fh) * 2.0f;
   out[2] = fw * 2.0f;
   out[3] = fh * 2.0f;
}

struct glyph_vtx {
   float x, y, u, v, r, g, b, a;
};

struct sdf_vtx {
   float x, y;
   float lx, ly;
   float hw, hh, rad, bw;
   float r, g, b, a;
   float br, bg, bb, ba;
};

#define MAX_SDF_BATCH_VERTS (256 * 6)
static struct sdf_vtx g_sdf_batch[MAX_SDF_BATCH_VERTS];
static int g_sdf_vcount = 0;

static void
bind_quad_vbo(struct silex_gl *gl)
{
   glBindBuffer(GL_ARRAY_BUFFER, gl->quad_vbo);
   glDisableVertexAttribArray(1);
   glDisableVertexAttribArray(2);
   glDisableVertexAttribArray(3);
   glDisableVertexAttribArray(4);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
}

static void
upload_vbo_unsync(GLuint vbo, const void *data, GLsizeiptr bytes)
{
   glBindBuffer(GL_ARRAY_BUFFER, vbo);
   void *dst = glMapBufferRange(GL_ARRAY_BUFFER, 0, bytes, GL_MAP_WRITE_BIT | GL_MAP_UNSYNCHRONIZED_BIT);
   if (dst) {
      memcpy(dst, data, (size_t)bytes);
      glUnmapBuffer(GL_ARRAY_BUFFER);
   } else {
      glBufferSubData(GL_ARRAY_BUFFER, 0, bytes, data);
   }
}

static void
flush_sdf_batch(struct silex_compositor *comp)
{
   if (g_sdf_vcount <= 0) return;
   struct silex_gl *gl = &comp->gl;
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glUseProgram(gl->prog_sdf);
   upload_vbo_unsync(gl->sdf_vbo[gl->vbo_ring_idx], g_sdf_batch,
                     (GLsizeiptr)(g_sdf_vcount * (int)sizeof(struct sdf_vtx)));
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct sdf_vtx), (void *)0);
   glEnableVertexAttribArray(1);
   glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct sdf_vtx), (void *)8);
   glEnableVertexAttribArray(2);
   glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct sdf_vtx), (void *)16);
   glEnableVertexAttribArray(3);
   glVertexAttribPointer(3, 4, GL_FLOAT, GL_FALSE, sizeof(struct sdf_vtx), (void *)32);
   glEnableVertexAttribArray(4);
   glVertexAttribPointer(4, 4, GL_FLOAT, GL_FALSE, sizeof(struct sdf_vtx), (void *)48);
   glDrawArrays(GL_TRIANGLES, 0, g_sdf_vcount);
   g_sdf_vcount = 0;
   gl->vbo_ring_idx = (gl->vbo_ring_idx + 1U) % 16U;
   bind_quad_vbo(gl);
}

static void
draw_vertical_slider(struct silex_compositor *comp, float x, float y, float w, float h,
                     float radius, float fill_frac,
                     float bg_r, float bg_g, float bg_b, float bg_a,
                     float fg_r, float fg_g, float fg_b, float fg_a)
{
   float W = (float)comp->transform.phys_w;
   if (x + w <= 0.0f || x >= W) return;
   flush_sdf_batch(comp);
   struct silex_gl *gl = &comp->gl;
   float ndc[4];
   px_to_ndc_rect(&comp->transform, (int32_t)x, (int32_t)y, (uint32_t)w, (uint32_t)h, ndc);
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   bind_quad_vbo(gl);
   glUseProgram(gl->prog_slider);
   glUniform4fv(gl->u_sl_rect, 1, ndc);
   glUniform4f(gl->u_sl_size_rad_fill, w * 0.5f, h * 0.5f, radius, fill_frac);
   glUniform4f(gl->u_sl_bg, bg_r, bg_g, bg_b, bg_a);
   glUniform4f(gl->u_sl_fg, fg_r, fg_g, fg_b, fg_a);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
draw_solid_rect(struct silex_compositor *comp, int32_t x, int32_t y, uint32_t w, uint32_t h,
                float r, float g, float b, float a)
{
   flush_sdf_batch(comp);
   struct silex_gl *gl = &comp->gl;
   float ndc[4];
   px_to_ndc_rect(&comp->transform, x, y, w, h, ndc);
   if (a < 0.999f) {
      glEnable(GL_BLEND);
      glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   } else {
      glDisable(GL_BLEND);
   }
   bind_quad_vbo(gl);
   glUseProgram(gl->prog_solid);
   glUniform4fv(gl->u_solid_rect, 1, ndc);
   glUniform4f(gl->u_solid_color, r, g, b, a);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
draw_tex_rect_fx(struct silex_compositor *comp, GLuint tex, int32_t x, int32_t y,
                 uint32_t w, uint32_t h, float alpha, bool opaque, float dim, float blur_uv)
{
   flush_sdf_batch(comp);
   struct silex_gl *gl = &comp->gl;
   float ndc[4];
   px_to_ndc_rect(&comp->transform, x, y, w, h, ndc);
   if (opaque && alpha >= 0.999f) {
      glDisable(GL_BLEND);
   } else {
      glEnable(GL_BLEND);
      glBlendFunc(GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
   }
   bind_quad_vbo(gl);
   glUseProgram(gl->prog_tex);
   glActiveTexture(GL_TEXTURE0);
   glBindTexture(GL_TEXTURE_2D, tex);
   /* Use GL_LINEAR for scaled L1 apps (480 -> 720) and thumbnails; GL_NEAREST for 1:1 native buffers */
   GLint flt = GL_LINEAR;
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, flt);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, flt);
   glUniform1i(gl->u_tex_samp, 0);
   glUniform4fv(gl->u_tex_rect, 1, ndc);
   glUniform1f(gl->u_tex_alpha, alpha);
   glUniform2f(gl->u_tex_dim_blur, dim, blur_uv);
   glDrawArrays(GL_TRIANGLES, 0, 6);
}

static void
draw_tex_rect(struct silex_compositor *comp, GLuint tex, int32_t x, int32_t y,
              uint32_t w, uint32_t h, float alpha, bool opaque)
{
   draw_tex_rect_fx(comp, tex, x, y, w, h, alpha, opaque, 1.0f, 0.0f);
}

static float
measure_text(float px_h, const char *str)
{
   if (!str) return 0.0f;
   float sc = px_h / (float)SILEX_UI_FONT_PX_SIZE;
   float w = 0.0f;
   for (; *str; str++) {
      uint8_t c = (uint8_t)*str;
      if (c < 32 || c > 126) c = '?';
      w += silex_ui_font_glyphs[c - 32].adv * sc;
   }
   return w;
}

#define MAX_UI_BATCH_VERTS 16384
static struct glyph_vtx g_text_batch[MAX_UI_BATCH_VERTS];
static int g_text_vcount = 0;
static struct glyph_vtx g_icon_batch[2048];
static int g_icon_vcount = 0;
static struct glyph_vtx g_clock_batch[128];
static int g_clock_vcount = 0;

static void
flush_ui_batches(struct silex_compositor *comp)
{
   flush_sdf_batch(comp);
   struct silex_gl *gl = &comp->gl;
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glUseProgram(gl->prog_glyph);
   glActiveTexture(GL_TEXTURE0);

   if (g_icon_vcount > 0) {
      glBindTexture(GL_TEXTURE_2D, gl->icon_tex);
      upload_vbo_unsync(gl->icon_vbo[gl->vbo_ring_idx], g_icon_batch,
                        (GLsizeiptr)(g_icon_vcount * (int)sizeof(struct glyph_vtx)));
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)8);
      glEnableVertexAttribArray(2);
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)16);
      glDrawArrays(GL_TRIANGLES, 0, g_icon_vcount);
      g_icon_vcount = 0;
   }

   if (g_text_vcount > 0) {
      glBindTexture(GL_TEXTURE_2D, gl->font_tex);
      upload_vbo_unsync(gl->text_vbo[gl->vbo_ring_idx], g_text_batch,
                        (GLsizeiptr)(g_text_vcount * (int)sizeof(struct glyph_vtx)));
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)8);
      glEnableVertexAttribArray(2);
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)16);
      glDrawArrays(GL_TRIANGLES, 0, g_text_vcount);
      g_text_vcount = 0;
   }

   if (g_clock_vcount > 0) {
      glBindTexture(GL_TEXTURE_2D, gl->clock_font_tex);
      upload_vbo_unsync(gl->clock_vbo[gl->vbo_ring_idx], g_clock_batch,
                        (GLsizeiptr)(g_clock_vcount * (int)sizeof(struct glyph_vtx)));
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)8);
      glEnableVertexAttribArray(2);
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)16);
      glDrawArrays(GL_TRIANGLES, 0, g_clock_vcount);
      g_clock_vcount = 0;
   }
   gl->vbo_ring_idx = (gl->vbo_ring_idx + 1U) % 16U;
   bind_quad_vbo(gl);
}

static void
draw_text(struct silex_compositor *comp, float x, float y, float px_h,
          const char *str, float r, float g, float b, float a)
{
   if (!str || !*str) return;
   float W = (float)comp->transform.phys_w;
   float H = (float)comp->transform.phys_h;
   float sc = px_h / (float)SILEX_UI_FONT_PX_SIZE;
   float pen_x = x;

   for (size_t i = 0; str[i] && i < 96; i++) {
      if (g_text_vcount + 6 > MAX_UI_BATCH_VERTS) break;
      uint8_t c = (uint8_t)str[i];
      if (c < 32 || c > 126) c = '?';
      const struct silex_ui_font_glyph *glp = &silex_ui_font_glyphs[c - 32];
      if (glp->w > 0 && glp->h > 0) {
         float u0 = (float)glp->x / (float)SILEX_UI_FONT_ATLAS_W;
         float v0 = (float)glp->y / (float)SILEX_UI_FONT_ATLAS_H;
         float u1 = (float)(glp->x + glp->w) / (float)SILEX_UI_FONT_ATLAS_W;
         float v1 = (float)(glp->y + glp->h) / (float)SILEX_UI_FONT_ATLAS_H;

         float px0 = pen_x + (float)glp->xoff * sc;
         float py0 = y + (float)glp->yoff * sc;
         float px1 = px0 + (float)glp->w * sc;
         float py1 = py0 + (float)glp->h * sc;
         if (px1 <= 0.0f || px0 >= W) {
            pen_x += glp->adv * sc;
            continue;
         }
         float nx0 = (px0 / W) * 2.0f - 1.0f;
         float nx1 = (px1 / W) * 2.0f - 1.0f;
         float ny0 = 1.0f - (py0 / H) * 2.0f;
         float ny1 = 1.0f - (py1 / H) * 2.0f;
         struct glyph_vtx *q = &g_text_batch[g_text_vcount];
         q[0] = (struct glyph_vtx){ nx0, ny0, u0, v0, r, g, b, a };
         q[1] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
         q[2] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
         q[3] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
         q[4] = (struct glyph_vtx){ nx1, ny1, u1, v1, r, g, b, a };
         q[5] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
         g_text_vcount += 6;
      }
      pen_x += glp->adv * sc;
   }
}

static void
draw_round_rect(struct silex_compositor *comp, float x, float y, float w, float h,
                float radius, float r, float g, float b, float a,
                float border_w, float br, float bg, float bb, float ba,
                float shadow_blur)
{
   (void)shadow_blur;
   if (w <= 0.0f || h <= 0.0f) return;
   if (g_sdf_vcount + 6 > MAX_SDF_BATCH_VERTS)
      flush_sdf_batch(comp);
   float W = (float)comp->transform.phys_w;
   float H = (float)comp->transform.phys_h;
   if (x + w <= 0.0f || x >= W) return;
   float nx0 = (x / W) * 2.0f - 1.0f;
   float nx1 = ((x + w) / W) * 2.0f - 1.0f;
   float ny0 = 1.0f - (y / H) * 2.0f;
   float ny1 = 1.0f - ((y + h) / H) * 2.0f;
   float hw = w * 0.5f;
   float hh = h * 0.5f;
   float rad = radius;
   if (rad > hw) rad = hw;
   if (rad > hh) rad = hh;
   struct sdf_vtx *q = &g_sdf_batch[g_sdf_vcount];
   q[0] = (struct sdf_vtx){ nx0, ny0, -hw, -hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   q[1] = (struct sdf_vtx){ nx1, ny0,  hw, -hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   q[2] = (struct sdf_vtx){ nx0, ny1, -hw,  hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   q[3] = (struct sdf_vtx){ nx1, ny0,  hw, -hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   q[4] = (struct sdf_vtx){ nx1, ny1,  hw,  hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   q[5] = (struct sdf_vtx){ nx0, ny1, -hw,  hh, hw, hh, rad, border_w, r, g, b, a, br, bg, bb, ba };
   g_sdf_vcount += 6;
}

static void
draw_icon(struct silex_compositor *comp, int icon_id, float cx, float cy, float sz,
          float r, float g, float b, float a)
{
   if (g_icon_vcount + 6 > 2048) return;
   int gx = (icon_id % SILEX_ICON_COLS) * SILEX_ICON_SZ;
   int gy = (icon_id / SILEX_ICON_COLS) * SILEX_ICON_SZ;
   float u0 = (float)gx / (float)SILEX_ICON_ATLAS_W;
   float v0 = (float)gy / (float)SILEX_ICON_ATLAS_H;
   float u1 = (float)(gx + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_W;
   float v1 = (float)(gy + SILEX_ICON_SZ) / (float)SILEX_ICON_ATLAS_H;

   float W = (float)comp->transform.phys_w;
   float H = (float)comp->transform.phys_h;
   float x0 = cx - sz * 0.5f, x1 = cx + sz * 0.5f;
   if (x1 <= 0.0f || x0 >= W) return;
   float y0 = cy - sz * 0.5f, y1 = cy + sz * 0.5f;
   float nx0 = (x0 / W) * 2.0f - 1.0f, nx1 = (x1 / W) * 2.0f - 1.0f;
   float ny0 = 1.0f - (y0 / H) * 2.0f, ny1 = 1.0f - (y1 / H) * 2.0f;

   struct glyph_vtx *q = &g_icon_batch[g_icon_vcount];
   q[0] = (struct glyph_vtx){ nx0, ny0, u0, v0, r, g, b, a };
   q[1] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
   q[2] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
   q[3] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
   q[4] = (struct glyph_vtx){ nx1, ny1, u1, v1, r, g, b, a };
   q[5] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
   g_icon_vcount += 6;
}

static void
draw_overview(struct silex_compositor *comp, float alpha)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t top = comp->safe_area.top_px;

   /* Zero-overdraw: glClear already filled p->surface and foreground already fades out via (1-ov_alpha)! */
   draw_text(comp, 34.0f, (float)top + 22.0f, 42.0f, "Recents",
             p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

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

   int32_t pad = 28;
   int32_t cw = ((int32_t)W - pad * 3) / 2;
   int32_t ch = 420;
   float sc = 0.90f + 0.10f * alpha;
   int32_t gy = (int32_t)top + 96 + (int32_t)((1.0f - alpha) * 44.0f);
   int32_t max_y = (int32_t)(comp->transform.phys_h - comp->safe_area.bottom_px) - 16;

   for (int i = 0; i < n && i < 6; i++) {
      int col = i % 2, row = i / 2;
      int32_t base_cx = pad + col * (cw + pad);
      int32_t base_cy = gy + row * (ch + pad);
      if (base_cy + ch > max_y)
         break;
      int32_t scw = (int32_t)((float)cw * sc);
      int32_t sch = (int32_t)((float)ch * sc);
      int32_t cx = base_cx + (cw - scw) / 2;
      int32_t cy = base_cy + (ch - sch) / 2;
      bool focused = (cards[i] == comp->focused_surface);

      /* M3 Surface Container High card + Primary outline on focused (all cards fade & scale in sync!) */
      draw_round_rect(comp, (float)cx, (float)cy, (float)scw, (float)sch, 28.0f,
                      p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b, 0.98f * alpha,
                      focused ? 3.0f : 1.5f,
                      focused ? p->primary.r : p->outline_variant.r,
                      focused ? p->primary.g : p->outline_variant.g,
                      focused ? p->primary.b : p->outline_variant.b,
                      (focused ? 0.95f : 0.70f) * alpha, 0.0f);

      const char *lbl = cards[i]->title[0] ? cards[i]->title :
                        (cards[i]->app_id[0] ? cards[i]->app_id : "App");
      float max_tw = (cards[i]->layer == SILEX_LAYER_L1_APP) ? (float)(scw - 82) : (float)(scw - 36);
      char fit_lbl[64];
      snprintf(fit_lbl, sizeof(fit_lbl), "%s", lbl);
      if (measure_text(26.0f, fit_lbl) > max_tw) {
         size_t fl = strlen(fit_lbl);
         while (fl > 1) {
            fit_lbl[--fl] = '\0';
            char tmp[68];
            snprintf(tmp, sizeof(tmp), "%.59s...", fit_lbl);
            if (measure_text(26.0f, tmp) <= max_tw) {
               snprintf(fit_lbl, sizeof(fit_lbl), "%.63s", tmp);
               break;
            }
         }
      }
      draw_text(comp, (float)(cx + 16), (float)(cy + 15), 26.0f, fit_lbl,
                p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

      if (cards[i]->layer == SILEX_LAYER_L1_APP) {
         draw_round_rect(comp, (float)(cx + scw - 54), (float)(cy + 8), 44.0f, 44.0f, 22.0f,
                         p->error_container.r, p->error_container.g, p->error_container.b, 0.98f * alpha,
                         0.0f, 0,0,0,0, 0.0f);
         draw_icon(comp, ICON_CLOSE, (float)(cx + scw - 32), (float)(cy + 30), 22.0f,
                   p->on_error_container.r, p->on_error_container.g, p->on_error_container.b, alpha);
      }

      /* Live surface thumbnail inset (fades in sync with card!) */
      GLuint tex = cards[i]->dmabuf ? cards[i]->dmabuf->gl_tex : cards[i]->shm_tex;
      if (tex)
         draw_tex_rect(comp, tex, cx + 8, cy + 58, (uint32_t)(scw - 16), (uint32_t)(sch - 70), alpha, false);
      else
         draw_round_rect(comp, (float)(cx + 8), (float)(cy + 58), (float)(scw - 16), (float)(sch - 70),
                         16.0f, p->surface_container_low.r, p->surface_container_low.g, p->surface_container_low.b,
                         alpha, 0.0f, 0,0,0,0, 0.0f);
   }
}

static bool
dock_app_is_running(struct silex_compositor *comp, const struct silex_dock_app *a)
{
   if (strcmp(a->exec_cmd, "/opt/silex-gui/silex-term") == 0)
      return (comp->l0_surface && comp->l0_surface->mapped);
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (s->mapped && s->layer == SILEX_LAYER_L1_APP) {
         if ((s->app_id[0] && strcasestr(a->exec_cmd, s->app_id)) ||
             (s->title[0] && strcasestr(s->title, a->name)))
            return true;
      }
   }
   return false;
}

static float
cc_btn_scale(const struct silex_compositor *comp, int idx, uint32_t now)
{
   if (idx < 0 || idx >= 20) return 1.0f;
   uint32_t pop = comp->cc_btn_pop_ms[idx];
   if (!pop || now < pop || now - pop >= 240U) return 1.0f;
   float t = (float)(now - pop) / 240.0f;
   /* Crisp springy tactile dip (0.90) -> slight overshoot (1.025) -> 1.00 */
   return 1.0f - 0.11f * sinf(t * 4.71239f) * expf(-3.2f * t);
}

static void
draw_l3_control_panel(struct silex_compositor *comp, float alpha, float x_off)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t top = comp->safe_area.top_px;
   uint32_t now = silex_now_msec();

   /* Unified OriginOS 4-column Master Grid:
    * px=52, pw=616, gap=32 -> tile_sz = vsw = 130px, half_w = 292px, r1h = r2h = 284px (true square 2x2!)
    * Compact, airy, zero crowding, 100% aligned top-to-bottom! */
   float px = 52.0f + x_off, pw = (float)W - 104.0f; /* 616px */
   float py = (float)top + 14.0f - (1.0f - alpha) * 80.0f;
   float gap = 32.0f;
   float half_w = (pw - gap) * 0.5f; /* 292px */
   float rx = px + half_w + gap;
   float gr = p->surface_container.r * 0.72f + 0.16f;
   float gg = p->surface_container.g * 0.72f + 0.18f;
   float gb = p->surface_container.b * 0.72f + 0.22f;

   /* Row 0: Header bar (Telemetry left + 2 circular buttons right) */
   draw_icon(comp, ICON_GRID, px + 12.0f, py + 26.0f, 20.0f,
             0.96f, 0.97f, 1.0f, 0.95f * alpha);
   char stats[72];
   snprintf(stats, sizeof(stats), "Silex OS  BAT %d%%%s  CPU %d%% >",
            comp->telemetry.battery_pct >= 0 ? comp->telemetry.battery_pct : 100,
            comp->telemetry.charging ? "+" : "",
            comp->telemetry.cpu_avg);
   draw_text(comp, px + 34.0f, py + 14.0f, 23.0f, stats,
             0.97f, 0.98f, 1.0f, 0.96f * alpha);

   /* Header right 2 circular frosted glass buttons: Palette (Theme) & Power (52x52) */
   float s_th = cc_btn_scale(comp, 19, now);
   float th_sz = 52.0f * s_th;
   draw_round_rect(comp, px + pw - 96.0f - th_sz * 0.5f, py + 26.0f - th_sz * 0.5f,
                   th_sz, th_sz, th_sz * 0.5f,
                   gr, gg, gb, 0.78f * alpha, 1.2f, 1.0f, 1.0f, 1.0f, 0.24f * alpha, 0.0f);
   draw_icon(comp, ICON_PALETTE, px + pw - 96.0f, py + 26.0f, 26.0f * s_th,
             0.98f, 0.98f, 1.0f, alpha);
   draw_round_rect(comp, px + pw - 52.0f, py + 0.0f, 52.0f, 52.0f, 26.0f,
                   gr, gg, gb, 0.78f * alpha, 1.2f, 1.0f, 1.0f, 1.0f, 0.24f * alpha, 0.0f);
   draw_icon(comp, ICON_POWER, px + pw - 26.0f, py + 26.0f, 26.0f,
             0.98f, 0.98f, 1.0f, alpha);

   /* Row 1: Two true-square 2x2 rounded glass cards (292x284, r=42) */
   float r1y = py + 72.0f, r1h = 284.0f;

   /* Top-Left Card: WLAN (top) + midpoint divider + BT & Sleep aligned circles (bottom) */
   draw_round_rect(comp, px, r1y, half_w, r1h, 42.0f,
                   gr, gg, gb, 0.80f * alpha,
                   1.4f, 1.0f, 1.0f, 1.0f, 0.26f * alpha, 0.0f);
   /* WLAN circle (80x80) at exact left column center cx = px + 68, cy = r1y + 70 */
   float c_left_x  = px + 68.0f;
   float c_right_x = px + half_w - 68.0f;
   float w_f = comp->cc_btn_anim[12];
   float w_sc = cc_btn_scale(comp, 12, now);
   float w_sz = 80.0f * w_sc;
   draw_round_rect(comp, c_left_x - w_sz * 0.5f, r1y + 70.0f - w_sz * 0.5f,
                   w_sz, w_sz, w_sz * 0.5f,
                   0.90f + (p->primary.r - 0.90f) * w_f,
                   0.92f + (p->primary.g - 0.92f) * w_f,
                   0.96f + (p->primary.b - 0.96f) * w_f,
                   (0.22f + 0.74f * w_f) * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, comp->telemetry.wifi_on ? ICON_WIFI : ICON_WIFI_OFF,
             c_left_x, r1y + 70.0f, 36.0f * w_sc,
             0.96f + (p->on_primary.r - 0.96f) * w_f,
             0.97f + (p->on_primary.g - 0.97f) * w_f,
             1.00f + (p->on_primary.b - 1.00f) * w_f, alpha);
   draw_text(comp, px + 124.0f, r1y + 55.0f, 30.0f, "WLAN",
             0.98f, 0.99f, 1.0f, alpha);
   /* Midpoint horizontal divider */
   draw_round_rect(comp, px + 26.0f, r1y + 141.5f, half_w - 52.0f, 1.5f, 0.5f,
                   1.0f, 1.0f, 1.0f, 0.18f * alpha, 0,0,0,0,0, 0);
   /* Bottom 2 symmetrically aligned circles (80x80) at cy = r1y + 213 */
   float bt_f = comp->cc_btn_anim[13];
   float bt_sc = cc_btn_scale(comp, 13, now);
   float bt_sz = 80.0f * bt_sc;
   draw_round_rect(comp, c_left_x - bt_sz * 0.5f, r1y + 213.0f - bt_sz * 0.5f,
                   bt_sz, bt_sz, bt_sz * 0.5f,
                   0.92f + (0.94f - 0.92f) * bt_f,
                   0.94f + (0.29f - 0.94f) * bt_f,
                   0.98f + (0.34f - 0.98f) * bt_f,
                   (0.22f + 0.76f * bt_f) * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, ICON_BLUETOOTH, c_left_x, r1y + 204.0f, 32.0f * bt_sc,
             0.99f, 0.99f, 1.0f, alpha);
   const char *bt_s = comp->telemetry.bt_on ? "On" : "Off";
   float btsw = measure_text(17.0f, bt_s);
   draw_text(comp, c_left_x - btsw * 0.5f, r1y + 225.0f, 17.0f, bt_s,
             0.98f, 0.99f, 1.0f, 0.90f * alpha);

   float sl_sc = cc_btn_scale(comp, 17, now);
   float sl_sz = 80.0f * sl_sc;
   draw_round_rect(comp, c_right_x - sl_sz * 0.5f, r1y + 213.0f - sl_sz * 0.5f,
                   sl_sz, sl_sz, sl_sz * 0.5f,
                   0.92f, 0.94f, 0.98f, 0.22f * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, ICON_MOON, c_right_x, r1y + 204.0f, 30.0f * sl_sc,
             0.98f, 0.99f, 1.0f, alpha);
   float slw = measure_text(17.0f, "Sleep");
   draw_text(comp, c_right_x - slw * 0.5f, r1y + 225.0f, 17.0f, "Sleep",
             0.98f, 0.99f, 1.0f, 0.88f * alpha);

   /* Top-Right Card: Media/System Card (292x284, r=42) */
   draw_round_rect(comp, rx, r1y, half_w, r1h, 42.0f,
                   gr, gg, gb, 0.80f * alpha,
                   1.4f, 1.0f, 1.0f, 1.0f, 0.26f * alpha, 0.0f);
   draw_round_rect(comp, rx + 26.0f, r1y + 28.0f, 76.0f, 76.0f, 22.0f,
                   0.92f, 0.95f, 1.0f, 0.24f * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, ICON_TERMINAL, rx + 64.0f, r1y + 66.0f, 36.0f,
             0.99f, 0.99f, 1.0f, alpha);
   draw_icon(comp, ICON_PALETTE, rx + half_w - 44.0f, r1y + 48.0f, 26.0f,
             0.95f, 0.97f, 1.0f, 0.78f * alpha);
   draw_text(comp, rx + 26.0f, r1y + 128.0f, 27.0f, "Silex OS",
             0.98f, 0.99f, 1.0f, alpha);
   /* Bottom 3 evenly spaced quick-control icons (Keyboard | Lock | Theme) */
   float b3_y = r1y + 224.0f;
   float kbd_sc = cc_btn_scale(comp, 18, now);
   draw_icon(comp, ICON_KEYBOARD, rx + half_w * 0.20f, b3_y, 34.0f * kbd_sc,
             comp->kbd_visible ? p->primary.r : 0.98f,
             comp->kbd_visible ? p->primary.g : 0.99f,
             comp->kbd_visible ? p->primary.b : 1.0f, alpha);
   draw_icon(comp, ICON_LOCK, rx + half_w * 0.50f, b3_y, 34.0f,
             0.98f, 0.99f, 1.0f, alpha);
   draw_icon(comp, ICON_PALETTE, rx + half_w * 0.80f, b3_y, 34.0f * s_th,
             0.98f, 0.99f, 1.0f, alpha);

   /* Row 2: Middle Asymmetric Section (y = r1y + 284 + 28 = py + 384, h = 284) */
   float r2y = py + 384.0f, r2h = 284.0f;

   /* Mid-Left Top Pill: Vibrate | Mute dual-circle pill (h = 128, r = 38) */
   draw_round_rect(comp, px, r2y, half_w, 128.0f, 38.0f,
                   gr, gg, gb, 0.80f * alpha,
                   1.4f, 1.0f, 1.0f, 1.0f, 0.26f * alpha, 0.0f);
   float vib_f = comp->cc_btn_anim[14];
   float vib_sc = cc_btn_scale(comp, 14, now);
   float vib_sz = 80.0f * vib_sc;
   draw_round_rect(comp, c_left_x - vib_sz * 0.5f, r2y + 64.0f - vib_sz * 0.5f,
                   vib_sz, vib_sz, vib_sz * 0.5f,
                   0.92f + 0.04f * vib_f, 0.94f + 0.04f * vib_f, 0.98f + 0.02f * vib_f,
                   (0.22f + 0.76f * vib_f) * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, ICON_VIBRATE, c_left_x, r2y + 64.0f, 36.0f * vib_sc,
             0.98f + (0.90f - 0.98f) * vib_f,
             0.99f + (0.28f - 0.99f) * vib_f,
             1.00f + (0.34f - 1.00f) * vib_f, alpha);

   draw_round_rect(comp, px + half_w * 0.5f, r2y + 38.0f, 1.5f, 52.0f, 0.5f,
                   1.0f, 1.0f, 1.0f, 0.18f * alpha, 0,0,0,0,0, 0);

   float mut_f = comp->cc_btn_anim[15];
   float mut_sc = cc_btn_scale(comp, 15, now);
   float mut_sz = 80.0f * mut_sc;
   draw_round_rect(comp, c_right_x - mut_sz * 0.5f, r2y + 64.0f - mut_sz * 0.5f,
                   mut_sz, mut_sz, mut_sz * 0.5f,
                   0.92f + 0.04f * mut_f, 0.94f + 0.04f * mut_f, 0.98f + 0.02f * mut_f,
                   (0.22f + 0.76f * mut_f) * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, comp->telemetry.muted ? ICON_VOLUME_MUTE : ICON_VOLUME,
             c_right_x, r2y + 64.0f, 36.0f * mut_sc,
             0.98f + (0.90f - 0.98f) * mut_f,
             0.99f + (0.28f - 0.99f) * mut_f,
             1.00f + (0.34f - 1.00f) * mut_f, alpha);

   /* Mid-Left Bottom Pill: Eye Care / Reading Mode (y = r2y+156, h = 128, r = 38) */
   float ecy = r2y + 156.0f;
   float ec_f = comp->cc_btn_anim[16];
   float ec_sc = cc_btn_scale(comp, 16, now);
   float ec_w = half_w * ec_sc, ec_h = 128.0f * ec_sc;
   draw_round_rect(comp, px + (half_w - ec_w) * 0.5f, ecy + (128.0f - ec_h) * 0.5f,
                   ec_w, ec_h, 38.0f * ec_sc,
                   gr + (0.95f - gr) * ec_f, gg + (0.97f - gg) * ec_f, gb + (1.00f - gb) * ec_f,
                   (0.80f + 0.17f * ec_f) * alpha,
                   1.4f, 1.0f, 1.0f, 1.0f, (0.26f - 0.16f * ec_f) * alpha, 0.0f);
   draw_round_rect(comp, c_left_x - 36.0f, ecy + 28.0f, 72.0f, 72.0f, 20.0f,
                   0.92f + (0.90f - 0.92f) * ec_f,
                   0.94f + (0.28f - 0.94f) * ec_f,
                   0.98f + (0.34f - 0.98f) * ec_f,
                   (0.20f - 0.06f * ec_f) * alpha, 0, 0,0,0,0, 0);
   draw_icon(comp, ICON_EYE_CARE, c_left_x, ecy + 64.0f, 36.0f * ec_sc,
             0.98f + (0.90f - 0.98f) * ec_f,
             0.99f + (0.28f - 0.99f) * ec_f,
             1.00f + (0.34f - 1.00f) * ec_f, alpha);
   draw_text(comp, px + 124.0f, ecy + 49.0f, 28.0f, "Eye Care",
             0.98f + (0.12f - 0.98f) * ec_f,
             0.99f + (0.14f - 0.99f) * ec_f,
             1.00f + (0.18f - 1.00f) * ec_f, alpha);

   /* Rows 3..5: Bottom 4x3 OriginOS Squircle Quick Tiles (130x130, gap=32, flush with top cards!) */
   float gy = py + 700.0f;
   float tile_sz = (pw - 3.0f * gap) * 0.25f; /* 130.0f -> 4*130 + 3*32 = 616 = pw! */
   float row_step = 180.0f;
   const char *t_lbl[12] = {
      "Bluetooth", "Torch",    "Eye Care", "Vibrate",
      "Keyboard",  "Terminal", "Apps",     "Recents",
      "Theme",     "Lock",     "Notifs",   "Power"
   };
   int t_ico[12] = {
      ICON_BLUETOOTH, ICON_TORCH,    ICON_EYE_CARE, ICON_VIBRATE,
      ICON_KEYBOARD,  ICON_TERMINAL, ICON_GRID,     ICON_UP,
      ICON_PALETTE,   ICON_LOCK,     ICON_ENTER,    ICON_POWER
   };
   for (int i = 0; i < 12; i++) {
      int col = i % 4, row = i / 4;
      float tx = px + (float)col * (tile_sz + gap);
      float ty = gy + (float)row * row_step;
      float cx = tx + tile_sz * 0.5f;
      float cy = ty + tile_sz * 0.5f;
      float on_f = comp->cc_btn_anim[i];
      float sc = cc_btn_scale(comp, i, now);
      float sz = tile_sz * sc;
      draw_round_rect(comp, cx - sz * 0.5f, cy - sz * 0.5f, sz, sz, 36.0f * sc,
                      gr + (0.95f - gr) * on_f,
                      gg + (0.97f - gg) * on_f,
                      gb + (1.00f - gb) * on_f,
                      (0.78f + 0.20f * on_f) * alpha,
                      1.2f, 1.0f, 1.0f, 1.0f, (0.24f - 0.19f * on_f) * alpha, 0.0f);
      draw_icon(comp, t_ico[i], cx, cy, 42.0f * sc,
                0.97f + (0.90f - 0.97f) * on_f,
                0.98f + (0.29f - 0.98f) * on_f,
                1.00f + (0.35f - 1.00f) * on_f, alpha);
      float lw = measure_text(21.0f, t_lbl[i]);
      draw_text(comp, cx - lw * 0.5f, ty + tile_sz + 10.0f, 21.0f, t_lbl[i],
                0.97f, 0.98f, 1.0f, 0.94f * alpha);
   }

   /* Mid-Right: TWO TALL VERTICAL CAPSULE SLIDERS (dedicated prog_slider -> 0..100% continuous, 58.4 FPS!) */
   float vsw = (half_w - gap) * 0.5f; /* 130px — aligns 1:1 with bottom grid cols 2 & 3! */
   float v_frac = (float)comp->telemetry.volume_pct / 100.0f;
   if (v_frac < 0.0f) v_frac = 0.0f;
   if (v_frac > 1.0f) v_frac = 1.0f;
   draw_vertical_slider(comp, rx, r2y, vsw, r2h, 40.0f, v_frac,
                        gr, gg, gb, 0.80f * alpha,
                        0.95f, 0.97f, 1.00f, 0.98f * alpha);
   draw_icon(comp, comp->telemetry.volume_pct == 0 ? ICON_VOLUME_MUTE : ICON_VOLUME,
             rx + vsw * 0.5f, r2y + r2h - 50.0f, 38.0f,
             0.90f, 0.30f, 0.34f, alpha);

   float bx_sl = rx + vsw + gap;
   float b_frac = (float)comp->telemetry.brightness_pct / 100.0f;
   if (b_frac < 0.0f) b_frac = 0.0f;
   if (b_frac > 1.0f) b_frac = 1.0f;
   draw_vertical_slider(comp, bx_sl, r2y, vsw, r2h, 40.0f, b_frac,
                        gr, gg, gb, 0.80f * alpha,
                        0.96f, 0.98f, 1.00f, 0.99f * alpha);
   draw_icon(comp, ICON_SUN, bx_sl + vsw * 0.5f, r2y + r2h - 50.0f, 38.0f,
             0.94f, 0.62f, 0.16f, alpha);
}

static void
draw_l3_notif_panel(struct silex_compositor *comp, float alpha, float x_off)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t top = comp->safe_area.top_px;
   uint32_t bot = comp->safe_area.bottom_px;
   uint32_t nav_y = H - bot;

   float py = (float)top + 24.0f - (1.0f - alpha) * 90.0f;
   const char *date_s = comp->telemetry.date_str[0] ? comp->telemetry.date_str : "Silex OS";
   draw_text(comp, 34.0f + x_off, py + 6.0f, 24.0f, date_s,
             p->primary.r, p->primary.g, p->primary.b, alpha);
   draw_text(comp, 34.0f + x_off, py + 36.0f, 42.0f, "Notifications",
             p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

   if (comp->notif_count == 0) {
      draw_round_rect(comp, 24.0f + x_off, py + 106.0f, (float)(W - 48), 124.0f, 28.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.98f * alpha,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.65f * alpha, 0.0f);
      const char *empty = "No New Notifications";
      float ew = measure_text(30.0f, empty);
      draw_text(comp, ((float)W - ew) * 0.5f + x_off, py + 152.0f, 30.0f, empty,
                p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
   } else {
      float cy = py + 104.0f;
      for (int i = 0; i < comp->notif_count && i < 6; i++) {
         draw_round_rect(comp, 24.0f + x_off, cy, (float)(W - 48), 124.0f, 28.0f,
                         p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b,
                         0.99f * alpha, 1.5f,
                         p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.60f * alpha, 0.0f);
         draw_round_rect(comp, 46.0f + x_off, cy + 22.0f, 14.0f, 14.0f, 7.0f,
                         p->primary.r, p->primary.g, p->primary.b, alpha, 0, 0,0,0,0, 0);
         draw_text(comp, 72.0f + x_off, cy + 14.0f, 30.0f, comp->notifs[i].title,
                   p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);
         float tw_t = measure_text(22.0f, comp->notifs[i].time_str);
         draw_text(comp, (float)(W - 48) - tw_t + x_off, cy + 18.0f, 22.0f,
                   comp->notifs[i].time_str, p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
         char body_line[46];
         snprintf(body_line, sizeof(body_line), "%.42s", comp->notifs[i].body);
         draw_text(comp, 46.0f + x_off, cy + 66.0f, 25.0f, body_line,
                   p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
         cy += 138.0f;
      }
      /* One-handed bottom-right M3 Tonal Clear All pill button */
      float cbx = (float)W - 236.0f + x_off;
      float cby = (float)nav_y - 106.0f + (1.0f - alpha) * 40.0f;
      draw_round_rect(comp, cbx, cby, 208.0f, 72.0f, 36.0f,
                      p->secondary_container.r, p->secondary_container.g, p->secondary_container.b, 0.99f * alpha,
                      1.0f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.50f * alpha, 0.0f);
      float cw_t = measure_text(28.0f, "Clear All");
      draw_text(comp, cbx + (208.0f - cw_t) * 0.5f, cby + 21.0f, 28.0f, "Clear All",
                p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, alpha);
   }
}

static void
draw_l3_overlay(struct silex_compositor *comp, float alpha)
{
   enum silex_l3_mode mode = (comp->l3_mode != SILEX_L3_NONE) ? comp->l3_mode : comp->anim.last_l3_mode;
   if (mode == SILEX_L3_NONE) return;

   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t bot = comp->safe_area.bottom_px;
   uint32_t nav_y = H - bot;

   if (mode == SILEX_L3_CONTROL) {
      draw_l3_control_panel(comp, alpha, 0.0f);
   } else if (mode == SILEX_L3_NOTIF) {
      draw_l3_notif_panel(comp, alpha, 0.0f);
   } else if (mode == SILEX_L3_DOCK) {
      int32_t dock_h = 620;
      int32_t dock_y = (int32_t)nav_y - dock_h + (int32_t)((1.0f - alpha) * 160.0f);

      /* M3 Bottom Sheet (Surface Container, 36px rounded) */
      draw_round_rect(comp, 14.0f, (float)dock_y, (float)(W - 28), (float)(dock_h - 10), 36.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.99f * alpha,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.70f * alpha, 0.0f);
      draw_round_rect(comp, (float)W * 0.5f - 36.0f, (float)(dock_y + 14), 72.0f, 7.0f, 3.5f,
                      p->outline.r, p->outline.g, p->outline.b, 0.55f * alpha, 0, 0,0,0,0, 0);
      draw_text(comp, 38.0f, (float)(dock_y + 30), 36.0f, "Applications",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

      int cols = 3;
      int32_t pad = 30;
      int32_t cw = ((int32_t)W - pad * 2) / cols;
      int32_t ch = 132;
      int32_t gy = dock_y + 88;
      for (int i = 0; i < comp->dock_count && i < 12; i++) {
         int col = i % cols, row = i / cols;
         int32_t cx = pad + col * cw + 10;
         int32_t cy = gy + row * ch + 6;
         int32_t bw = cw - 20;
         const struct silex_dock_app *a = &comp->dock_apps[i];

         /* Material You Themed Squircle App Icon + Running Indicator Dot */
         float icon_sz = 76.0f;
         float ix = (float)cx + ((float)bw - icon_sz) * 0.5f;
         struct m3_rgb ibg = (i == 0) ? p->primary_container :
                             (i == 1) ? p->tertiary_container :
                             (i == 2) ? p->secondary_container :
                             (i == 3) ? p->surface_container_highest :
                             (struct m3_rgb){ a->r, a->g, a->b };
         struct m3_rgb ifg = (i == 0) ? p->on_primary_container :
                             (i == 1) ? p->on_tertiary_container :
                             (i == 2) ? p->on_secondary_container :
                             (i == 3) ? p->primary :
                             (struct m3_rgb){ 0.98f, 0.98f, 1.0f };
         draw_round_rect(comp, ix, (float)cy, icon_sz, icon_sz, 24.0f,
                         ibg.r, ibg.g, ibg.b, 0.98f * alpha, 1.0f,
                         p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.35f * alpha, 0.0f);
         if (i == 0) {
            draw_icon(comp, ICON_TERMINAL, ix + icon_sz * 0.5f, (float)cy + icon_sz * 0.5f, 38.0f, ifg.r, ifg.g, ifg.b, alpha);
         } else if (i == 2) {
            draw_icon(comp, ICON_KEYBOARD, ix + icon_sz * 0.5f, (float)cy + icon_sz * 0.5f, 38.0f, ifg.r, ifg.g, ifg.b, alpha);
         } else if (i == 3) {
            draw_icon(comp, ICON_SUN, ix + icon_sz * 0.5f, (float)cy + icon_sz * 0.5f, 38.0f, ifg.r, ifg.g, ifg.b, alpha);
         } else {
            char init[2] = { a->name[0], '\0' };
            float iw = measure_text(38.0f, init);
            draw_text(comp, ix + (icon_sz - iw) * 0.5f, (float)cy + 17.0f, 38.0f, init, ifg.r, ifg.g, ifg.b, alpha);
         }

         char short_name[14];
         snprintf(short_name, sizeof(short_name), "%.11s", a->name);
         float nw = measure_text(23.0f, short_name);
         draw_text(comp, (float)cx + ((float)bw - nw) * 0.5f, (float)cy + icon_sz + 7.0f,
                   23.0f, short_name, p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

         /* M3 running-app indicator pill dot */
         if (dock_app_is_running(comp, a)) {
            draw_round_rect(comp, (float)cx + (float)bw * 0.5f - 8.0f, (float)cy + icon_sz + 36.0f,
                            16.0f, 5.0f, 2.5f, p->primary.r, p->primary.g, p->primary.b, alpha, 0, 0,0,0,0, 0);
         }
      }
   }
}

static void
draw_ios_battery(struct silex_compositor *comp, float rx, float cy, int pct, bool charging)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   float bw = 46.0f, bh = 24.0f;
   float bx = rx - bw - 6.0f;
   float by = cy - bh * 0.5f;
   /* Outer rounded battery shell */
   draw_round_rect(comp, bx, by, bw, bh, 7.0f, 0.0f, 0.0f, 0.0f, 0.0f,
                   2.0f, p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, 0.85f, 0.0f);
   /* Positive terminal nub */
   draw_round_rect(comp, bx + bw + 2.0f, cy - 5.0f, 4.0f, 10.0f, 2.0f,
                   p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, 0.80f, 0.0f, 0,0,0,0, 0.0f);
   /* Dynamic colored fill bar */
   if (pct < 0) pct = 100;
   if (pct > 100) pct = 100;
   float fw = ((bw - 8.0f) * (float)pct) / 100.0f;
   if (fw < 4.0f) fw = 4.0f;
   struct m3_rgb fc = charging ? p->tertiary : p->primary;
   if (!charging && pct <= 20) fc = p->error;
   draw_round_rect(comp, bx + 4.0f, by + 4.0f, fw, bh - 8.0f, 3.5f,
                   fc.r, fc.g, fc.b, 1.0f, 0.0f, 0,0,0,0, 0.0f);
}

static void
draw_predictive_back(struct silex_compositor *comp)
{
   if (comp->back_edge_side == 0 || comp->back_edge_prog <= 0.02f)
      return;
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   float prog = comp->back_edge_prog;
   float pw = 48.0f + 56.0f * prog;
   float ph = 72.0f;
   float cy = comp->back_edge_y;
   if (cy < 180.0f) cy = 180.0f;
   if (cy > (float)comp->transform.phys_h - 240.0f) cy = (float)comp->transform.phys_h - 240.0f;

   float x = (comp->back_edge_side < 0) ? (-18.0f + 24.0f * prog) : ((float)W - pw + 18.0f - 24.0f * prog);
   draw_round_rect(comp, x, cy - ph * 0.5f, pw, ph, ph * 0.5f,
                   p->primary_container.r, p->primary_container.g, p->primary_container.b, 0.96f * prog,
                   1.5f, p->primary.r, p->primary.g, p->primary.b, 0.55f * prog, 0.0f);
   float ix = (comp->back_edge_side < 0) ? (x + pw - 34.0f) : (x + 34.0f);
   draw_icon(comp, (comp->back_edge_side < 0) ? ICON_RIGHT : ICON_LEFT,
             ix, cy, 30.0f, p->on_primary_container.r, p->on_primary_container.g, p->on_primary_container.b, prog);
}

static void
draw_top_status_bar(struct silex_compositor *comp, bool transparent_bg, bool lock_icon_left, float alpha)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t top_h = comp->safe_area.top_px;
   float cy_top = (float)top_h * 0.5f;
   if (!transparent_bg)
      draw_solid_rect(comp, 0, 0, W, top_h, p->surface.r, p->surface.g, p->surface.b, alpha);
   if (lock_icon_left) {
      draw_icon(comp, ICON_LOCK, 42.0f, cy_top, 24.0f, p->primary.r, p->primary.g, p->primary.b, 0.95f * alpha);
   } else {
      draw_text(comp, 28.0f, cy_top - 14.0f, 28.0f,
                comp->telemetry.clock_str[0] ? comp->telemetry.clock_str : "00:00",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);
   }

   draw_ios_battery(comp, (float)W - 24.0f, cy_top, comp->telemetry.battery_pct, comp->telemetry.charging);
   char bpct[12];
   snprintf(bpct, sizeof(bpct), "%d%%", comp->telemetry.battery_pct >= 0 ? comp->telemetry.battery_pct : 100);
   float bpw = measure_text(22.0f, bpct);
   draw_text(comp, (float)W - 86.0f - bpw, cy_top - 11.0f, 22.0f, bpct,
             p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
   draw_icon(comp, comp->telemetry.wifi_on ? ICON_WIFI : ICON_WIFI_OFF,
             (float)W - 110.0f - bpw, cy_top, 26.0f,
             comp->telemetry.wifi_on ? p->on_surface.r : p->outline.r,
             comp->telemetry.wifi_on ? p->on_surface.g : p->outline.g,
             comp->telemetry.wifi_on ? p->on_surface.b : p->outline.b, alpha);
}

static void
draw_nav_bar(struct silex_compositor *comp)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t nav_h = comp->safe_area.bottom_px;
   uint32_t nav_y = H - nav_h;

   /* M3 L4 Bottom Navigation Bar (Surface Container + Active Indicator Pill) */
   draw_solid_rect(comp, 0, (int32_t)nav_y, W, nav_h,
                   p->surface_container.r, p->surface_container.g, p->surface_container.b, 1.0f);
   draw_solid_rect(comp, 0, (int32_t)nav_y, W, 1,
                   p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.70f);

   uint32_t cell_w = W / 3;
   for (int k = 0; k < 3; k++) {
      float cx = (float)(k * (int32_t)cell_w + (int32_t)cell_w / 2);
      float cy = (float)nav_y + (float)nav_h * 0.5f;
      bool is_active = (k == 0 && comp->overview_active) || (k == 2 && comp->l3_mode == SILEX_L3_DOCK);
      if (is_active || comp->input.pressed_nav_key == k) {
         float pill_w = (k == 1) ? 164.0f : 76.0f;
         float pill_h = 30.0f;
         draw_round_rect(comp, cx - pill_w * 0.5f, cy - pill_h * 0.5f, pill_w, pill_h, pill_h * 0.5f,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         is_active ? 0.98f : 0.65f, 0.0f, 0,0,0,0, 0.0f);
      }
      if (k == 0) {
         struct m3_rgb ic = is_active ? p->on_secondary_container : p->on_surface_variant;
         draw_round_rect(comp, cx - 11.0f, cy - 11.0f, 22.0f, 22.0f, 6.0f,
                         0,0,0,0, 2.4f, ic.r, ic.g, ic.b, 0.95f, 0.0f);
      } else if (k == 1) {
         struct m3_rgb hc = comp->kbd_visible ? p->primary : p->on_surface;
         draw_round_rect(comp, cx - 60.0f, cy - 3.5f, 120.0f, 7.0f, 3.5f,
                         hc.r, hc.g, hc.b, 0.95f, 0.0f, 0,0,0,0, 0.0f);
      } else {
         struct m3_rgb ic = is_active ? p->on_secondary_container : p->on_surface_variant;
         draw_icon(comp, ICON_GRID, cx, cy, 24.0f, ic.r, ic.g, ic.b, 0.95f);
      }
   }
}

static void
draw_shell_chrome(struct silex_compositor *comp)
{
   if (comp->is_locked)
      return;
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;

   /* Layer 1: L1 Overview (strictly flushed before L3 & L4!) */
   if (comp->anim.ov_alpha > 0.01f) {
      draw_overview(comp, comp->anim.ov_alpha);
      flush_ui_batches(comp);
      /* When L3 opens on top of Overview, smoothly dim Overview so cards never collide! */
      if (comp->anim.l3_alpha > 0.01f)
         draw_solid_rect(comp, 0, 0, W, H, 0.0f, 0.0f, 0.0f, 0.80f * comp->anim.l3_alpha);
   }

   /* Layer 2: L3 Overlays (strictly flushed before L4 bars so text never bleeds over Nav Bar!) */
   if (comp->anim.l3_alpha > 0.01f) {
      draw_l3_overlay(comp, comp->anim.l3_alpha);
      flush_ui_batches(comp);
   }

   /* Layer 3: Persistent L4 Top Status Bar + Bottom Nav Bar + Predictive Back */
   draw_top_status_bar(comp, false, false, 1.0f);
   draw_predictive_back(comp);
   draw_nav_bar(comp);
   flush_ui_batches(comp);
}

/* 1:1 Native-Resolution 136px Inter-Variable HD Clock (razor-sharp flagship typography!) */
static void
draw_hd_clock(struct silex_compositor *comp, float cx, float y, float px_h, const char *str,
              float r, float g, float b, float a)
{
   if (!str || !*str) return;
   float W = (float)comp->transform.phys_w;
   float H = (float)comp->transform.phys_h;
   float sc = px_h / (float)SILEX_CLOCK_FONT_PX_SIZE;
   float total_w = 0.0f;
   for (size_t i = 0; str[i]; i++) {
      uint8_t c = (uint8_t)str[i];
      if (c >= '0' && c <= ':')
         total_w += silex_clock_font_glyphs[c - '0'].adv * sc;
   }
   float pen_x = cx - total_w * 0.5f;
   for (size_t i = 0; str[i]; i++) {
      if (g_clock_vcount + 6 > 128) break;
      uint8_t c = (uint8_t)str[i];
      if (c < '0' || c > ':') continue;
      const struct silex_clock_font_glyph *glp = &silex_clock_font_glyphs[c - '0'];
      if (glp->w > 0 && glp->h > 0) {
         float u0 = (float)glp->x / (float)SILEX_CLOCK_FONT_ATLAS_W;
         float v0 = (float)glp->y / (float)SILEX_CLOCK_FONT_ATLAS_H;
         float u1 = (float)(glp->x + glp->w) / (float)SILEX_CLOCK_FONT_ATLAS_W;
         float v1 = (float)(glp->y + glp->h) / (float)SILEX_CLOCK_FONT_ATLAS_H;
         float px0 = pen_x + (float)glp->xoff * sc;
         float py0 = y + (float)glp->yoff * sc;
         float px1 = px0 + (float)glp->w * sc;
         float py1 = py0 + (float)glp->h * sc;
         if (px1 <= 0.0f || px0 >= W) {
            pen_x += glp->adv * sc;
            continue;
         }
         float nx0 = (px0 / W) * 2.0f - 1.0f;
         float nx1 = (px1 / W) * 2.0f - 1.0f;
         float ny0 = 1.0f - (py0 / H) * 2.0f;
         float ny1 = 1.0f - (py1 / H) * 2.0f;
         struct glyph_vtx *q = &g_clock_batch[g_clock_vcount];
         q[0] = (struct glyph_vtx){ nx0, ny0, u0, v0, r, g, b, a };
         q[1] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
         q[2] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
         q[3] = (struct glyph_vtx){ nx1, ny0, u1, v0, r, g, b, a };
         q[4] = (struct glyph_vtx){ nx1, ny1, u1, v1, r, g, b, a };
         q[5] = (struct glyph_vtx){ nx0, ny1, u0, v1, r, g, b, a };
         g_clock_vcount += 6;
      }
      pen_x += glp->adv * sc;
   }
}

static void
draw_lock_screen(struct silex_compositor *comp, float lock_a)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   struct silex_lock *lk = &comp->lock;
   uint32_t now = silex_now_msec();

   /* Deep Material You Surface backdrop (smooth unlock fade!) */
   draw_solid_rect(comp, 0, 0, W, H, p->surface.r, p->surface.g, p->surface.b, lock_a);

   if (!lk->pin_mode) {
      float unlock_lift = (1.0f - lock_a) * 140.0f;
      float lift = lk->swipe_offset * 150.0f + unlock_lift;
      float fade = (1.0f - lk->swipe_offset * 0.45f) * lock_a;
      if (fade < 0.0f) fade = 0.0f;

      /* Unified Material You Clock + Date Pill (moves as ONE unit) */
      draw_round_rect(comp, 48.0f, 118.0f - lift, (float)W - 96.0f, 232.0f, 48.0f,
                      p->surface_container_low.r, p->surface_container_low.g, p->surface_container_low.b, 0.96f * fade,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.60f * fade, 0.0f);

      const char *date_s = comp->telemetry.date_str[0] ? comp->telemetry.date_str : "Silex OS";
      float dw = measure_text(30.0f, date_s);
      draw_text(comp, ((float)W - dw) * 0.5f, 144.0f - lift, 30.0f, date_s,
                p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, fade);

      /* Razor-sharp 1:1 Native 136px Inter-Variable HD Clock */
      const char *clk = comp->telemetry.clock_str[0] ? comp->telemetry.clock_str : "00:00";
      draw_hd_clock(comp, (float)W * 0.5f, 188.0f - lift, 136.0f, clk,
                    p->primary.r, p->primary.g, p->primary.b, fade);

      /* Asymmetric Bento Hardware Dashboard in Material You Tonal Surface Containers */
      float by = 382.0f - lift;
      float gap = 18.0f;
      float pad_b = 32.0f;
      float left_w = 382.0f;
      float right_x = pad_b + left_w + gap;
      float right_w = (float)W - right_x - pad_b;
      float bento_h = 304.0f;
      float half_h = (bento_h - gap) * 0.5f;

      /* Left Tall Card: 8-Core CPU Live Bar Chart */
      draw_round_rect(comp, pad_b, by, left_w, bento_h, 32.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.98f * fade,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.55f * fade, 0.0f);
      draw_text(comp, pad_b + 24.0f, by + 20.0f, 28.0f, "CPU Cores",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, fade);
      char cavg[20];
      snprintf(cavg, sizeof(cavg), "%d%%", comp->telemetry.cpu_avg);
      float caw = measure_text(28.0f, cavg);
      draw_text(comp, pad_b + left_w - caw - 24.0f, by + 20.0f, 28.0f, cavg,
                p->primary.r, p->primary.g, p->primary.b, fade);

      int nc = comp->telemetry.cpu_cores > 0 ? comp->telemetry.cpu_cores : 8;
      if (nc > 8) nc = 8;
      float bar_area_w = left_w - 48.0f;
      float bar_step = bar_area_w / (float)nc;
      float bar_w = bar_step - 12.0f;
      float bar_max_h = 166.0f;
      float bar_bot = by + bento_h - 46.0f;
      for (int i = 0; i < nc; i++) {
         float bx = pad_b + 24.0f + (float)i * bar_step + 6.0f;
         int pct = comp->telemetry.cpu_pct[i];
         draw_round_rect(comp, bx, bar_bot - bar_max_h, bar_w, bar_max_h, bar_w * 0.45f,
                         p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b,
                         0.95f * fade, 0, 0,0,0,0, 0);
         float fh = (bar_max_h * (float)(pct < 8 ? 8 : pct)) / 100.0f;
         struct m3_rgb bc = (pct > 75) ? p->error : ((pct > 45) ? p->tertiary : p->primary);
         draw_round_rect(comp, bx, bar_bot - fh, bar_w, fh, bar_w * 0.45f,
                         bc.r, bc.g, bc.b, 0.98f * fade, 0, 0,0,0,0, 0);
         char clbl[4];
         snprintf(clbl, sizeof(clbl), "%d", i);
         float clw = measure_text(20.0f, clbl);
         draw_text(comp, bx + (bar_w - clw) * 0.5f, bar_bot + 10.0f, 20.0f, clbl,
                   p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, fade);
      }

      /* Top-Right Card: GPU Info */
      draw_round_rect(comp, right_x, by, right_w, half_h, 30.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.98f * fade,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.55f * fade, 0.0f);
      draw_text(comp, right_x + 20.0f, by + 18.0f, 26.0f, "GPU",
                p->primary.r, p->primary.g, p->primary.b, fade);
      draw_round_rect(comp, right_x + right_w - 32.0f, by + 24.0f, 12.0f, 12.0f, 6.0f,
                      p->tertiary.r, p->tertiary.g, p->tertiary.b, fade, 0, 0,0,0,0, 0);
      draw_text(comp, right_x + 20.0f, by + 58.0f, 28.0f, "GE8320",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, fade);
      char gfreq[28];
      snprintf(gfreq, sizeof(gfreq), "%d MHz  ES3", comp->telemetry.gpu_mhz ? comp->telemetry.gpu_mhz : 650);
      draw_text(comp, right_x + 20.0f, by + 98.0f, 22.0f, gfreq,
                p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, fade);

      /* Bottom-Right Card: RAM Info + M3 Capsule Progress Bar */
      float ram_y = by + half_h + gap;
      draw_round_rect(comp, right_x, ram_y, right_w, half_h, 30.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.98f * fade,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.55f * fade, 0.0f);
      int rpct = (comp->telemetry.mem_total_mb > 0)
                 ? (comp->telemetry.mem_used_mb * 100) / comp->telemetry.mem_total_mb : 0;
      draw_text(comp, right_x + 20.0f, ram_y + 18.0f, 26.0f, "Memory",
                p->tertiary.r, p->tertiary.g, p->tertiary.b, fade);
      char rstr[32];
      snprintf(rstr, sizeof(rstr), "%d / %dM", comp->telemetry.mem_used_mb, comp->telemetry.mem_total_mb);
      draw_text(comp, right_x + 20.0f, ram_y + 56.0f, 24.0f, rstr,
                p->on_surface.r, p->on_surface.g, p->on_surface.b, fade);
      float rbw = right_w - 40.0f;
      draw_round_rect(comp, right_x + 20.0f, ram_y + 98.0f, rbw, 16.0f, 8.0f,
                      p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b,
                      0.98f * fade, 0, 0,0,0,0, 0);
      float rfw = (rbw * (float)(rpct < 6 ? 6 : rpct)) / 100.0f;
      draw_round_rect(comp, right_x + 20.0f, ram_y + 98.0f, rfw, 16.0f, 8.0f,
                      p->tertiary.r, p->tertiary.g, p->tertiary.b, 0.98f * fade, 0, 0,0,0,0, 0);

      if (comp->notif_count > 0) {
         char nmsg[40];
         snprintf(nmsg, sizeof(nmsg), "%d Notification%s", comp->notif_count, comp->notif_count > 1 ? "s" : "");
         float nmw = measure_text(26.0f, nmsg);
         draw_round_rect(comp, (float)W * 0.5f - 170.0f, by + bento_h + 28.0f, 340.0f, 56.0f, 28.0f,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b, 0.95f * fade,
                         0.0f, 0,0,0,0, 0.0f);
         draw_text(comp, ((float)W - nmw) * 0.5f, by + bento_h + 42.0f, 26.0f, nmsg,
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, fade);
      }

      const char *hint = "Swipe up to unlock";
      float hw = measure_text(28.0f, hint);
      draw_text(comp, ((float)W - hw) * 0.5f, (float)H - 134.0f - lift * 0.5f,
                28.0f, hint, p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, 0.90f * fade);
      draw_round_rect(comp, (float)W * 0.5f - 110.0f, (float)H - 54.0f, 220.0f, 10.0f, 5.0f,
                      p->on_surface.r, p->on_surface.g, p->on_surface.b, 0.85f * fade, 0, 0,0,0,0, 0);
      return;
   }

   /* Material You PIN Keypad with Circle -> Rounded-Square Morphing + Smooth Unlock Fade/Lift! */
   float pin_lift = (1.0f - lock_a) * 90.0f;
   bool locked_out = (lk->lockout_until_ms && now < lk->lockout_until_ms);
   bool err_flash  = (lk->error_flash_ms && now < lk->error_flash_ms);
   float shake_x = 0.0f;
   if (err_flash) {
      float rem = (float)(lk->error_flash_ms - now) / 800.0f;
      shake_x = sinf(rem * 28.0f) * 20.0f * rem;
   }

   const char *prompt = locked_out ? "Try again in 15s" :
                        (err_flash ? "Incorrect Passcode" : "Enter Passcode");
   float pw_t = measure_text(36.0f, prompt);
   struct m3_rgb pc = (locked_out || err_flash) ? p->error : p->on_surface;
   draw_text(comp, ((float)W - pw_t) * 0.5f + shake_x * 0.5f, 200.0f - pin_lift, 36.0f, prompt, pc.r, pc.g, pc.b, lock_a);

   /* M3 PIN Dots with pop-in scale & wrong-PIN shake */
   int target_len = (lk->pin_target_len >= 4 && lk->pin_target_len <= 8) ? lk->pin_target_len : 6;
   int32_t dot_sp = 56;
   int32_t start_x = (int32_t)W / 2 - (target_len * dot_sp) / 2 + 14;
   for (int i = 0; i < target_len; i++) {
      bool filled = (i < lk->pin_len);
      float pop = 1.0f;
      if (filled && now >= lk->dot_pop_ms[i] && now - lk->dot_pop_ms[i] < 180U) {
         float t = (float)(now - lk->dot_pop_ms[i]) / 180.0f;
         pop = 1.0f + 0.40f * sinf(t * 3.14159f);
      }
      float dsz = 28.0f * pop;
      float dcx = (float)(start_x + i * dot_sp) + 14.0f + shake_x;
      float dcy = 310.0f - pin_lift;
      struct m3_rgb dc = err_flash ? p->error : p->primary;
      draw_round_rect(comp, dcx - dsz * 0.5f, dcy - dsz * 0.5f, dsz, dsz, dsz * 0.5f,
                      filled ? dc.r : 0.0f, filled ? dc.g : 0.0f, filled ? dc.b : 0.0f,
                      filled ? 0.99f * lock_a : 0.0f,
                      2.2f, dc.r, dc.g, dc.b, 0.85f * lock_a, 0.0f);
   }

   static const char *labels[12] = {
      "1", "2", "3",
      "4", "5", "6",
      "7", "8", "9",
      "",  "0", ""
   };
   int32_t pad_x = 72;
   int32_t gx = pad_x;
   int32_t gw = (int32_t)W - pad_x * 2;
   int32_t cw = gw / 3;
   int32_t ch = 152;
   int32_t gy = (int32_t)H - 4 * ch - 120;

   for (int i = 0; i < 12; i++) {
      int col = i % 3, row = i / 3;
      float cx = (float)(gx + col * cw) + (float)cw * 0.5f;
      float cy = (float)(gy + row * ch) + (float)ch * 0.5f - pin_lift;
      float press_t = 0.0f;
      if (lk->pressed_key == i && lk->press_until_ms && now < lk->press_until_ms)
         press_t = (float)(lk->press_until_ms - now) / 180.0f;

      float dia = 124.0f;
      /* M3 Signature Shape Morph: Circle (dia*0.5) -> Rounded Square (26px) on press! */
      float morph_r = (dia * 0.5f) * (1.0f - press_t) + 26.0f * press_t;
      bool fn = (i == 9 || i == 11);
      if (!fn) {
         float br = p->surface_container_high.r * (1.0f - press_t) + p->primary_container.r * press_t;
         float bg = p->surface_container_high.g * (1.0f - press_t) + p->primary_container.g * press_t;
         float bb = p->surface_container_high.b * (1.0f - press_t) + p->primary_container.b * press_t;
         float tr = p->on_surface.r * (1.0f - press_t) + p->on_primary_container.r * press_t;
         float tg = p->on_surface.g * (1.0f - press_t) + p->on_primary_container.g * press_t;
         float tb = p->on_surface.b * (1.0f - press_t) + p->on_primary_container.b * press_t;
         draw_round_rect(comp, cx - dia * 0.5f, cy - dia * 0.5f, dia, dia, morph_r,
                         br, bg, bb, 0.98f * lock_a, 0.0f, 0,0,0,0, 0.0f);
         float tw = measure_text(54.0f, labels[i]);
         draw_text(comp, cx - tw * 0.5f, cy - 27.0f, 54.0f, labels[i], tr, tg, tb, lock_a);
      } else if (i == 9) {
         draw_round_rect(comp, cx - dia * 0.5f, cy - dia * 0.5f, dia, dia, morph_r,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         (0.35f + 0.55f * press_t) * lock_a, 0.0f, 0,0,0,0, 0.0f);
         float tw = measure_text(28.0f, "Cancel");
         draw_text(comp, cx - tw * 0.5f, cy - 14.0f, 28.0f, "Cancel",
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, 0.95f * lock_a);
      } else {
         draw_round_rect(comp, cx - dia * 0.5f, cy - dia * 0.5f, dia, dia, morph_r,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         (0.35f + 0.55f * press_t) * lock_a, 0.0f, 0,0,0,0, 0.0f);
         draw_icon(comp, ICON_BACKSPACE, cx, cy, 42.0f + 4.0f * press_t,
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, 0.95f * lock_a);
      }
   }
}

static void
draw_volume_hud(struct silex_compositor *comp)
{
   uint32_t now = silex_now_msec();
   if (!comp->vol_hud_until_ms || now >= comp->vol_hud_until_ms)
      return;
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t rem = comp->vol_hud_until_ms - now;
   float a = (rem < 400U) ? ((float)rem / 400.0f) : 1.0f;

   uint32_t W = comp->transform.phys_w;
   float hx = (float)W - 96.0f;
   float hy = 340.0f;
   float hw = 68.0f;
   float hh = 340.0f;

   /* Vertical Material You Floating Volume Capsule */
   draw_round_rect(comp, hx, hy, hw, hh, 34.0f,
                   p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b, 0.97f * a,
                   1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.70f * a, 0.0f);

   /* Inner track + continuous SDF-clipped active fill from bottom up (touch-draggable!) */
   float tx = hx + 16.0f, tw = hw - 32.0f;
   float ty = hy + 24.0f, th = hh - 94.0f;
   float v_frac = (float)comp->telemetry.volume_pct / 100.0f;
   if (v_frac < 0.0f) v_frac = 0.0f;
   if (v_frac > 1.0f) v_frac = 1.0f;
   draw_vertical_slider(comp, tx, ty, tw, th, tw * 0.5f, v_frac,
                        p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b, 0.98f * a,
                        p->primary.r, p->primary.g, p->primary.b, 0.99f * a);
   draw_icon(comp, comp->telemetry.volume_pct == 0 ? ICON_VOLUME_MUTE : ICON_VOLUME,
             hx + hw * 0.5f, hy + hh - 38.0f, 30.0f,
             p->on_surface.r, p->on_surface.g, p->on_surface.b, a);
}

static void
draw_power_menu(struct silex_compositor *comp)
{
   if (!comp->power_menu_active)
      return;
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;

   /* Clean scrim */
   draw_solid_rect(comp, 0, 0, W, H, 0.0f, 0.0f, 0.0f, 0.72f);

   float mw = 540.0f, mx = ((float)W - mw) * 0.5f;
   float mh = 510.0f, my = ((float)H - mh) * 0.5f;
   draw_round_rect(comp, mx, my, mw, mh, 36.0f,
                   p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.99f,
                   1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.75f, 0.0f);

   const char *hdr = "Power Options";
   float hw = measure_text(38.0f, hdr);
   draw_text(comp, mx + (mw - hw) * 0.5f, my + 26.0f, 38.0f, hdr,
             p->on_surface.r, p->on_surface.g, p->on_surface.b, 1.0f);

   const char *labels[4] = { "Power Off", "Reboot", "Reboot Recovery", "Cancel" };
   struct m3_rgb bgs[4] = {
      p->error_container,
      p->primary_container,
      p->tertiary_container,
      p->surface_container_high,
   };
   struct m3_rgb fgs[4] = {
      p->on_error_container,
      p->on_primary_container,
      p->on_tertiary_container,
      p->on_surface,
   };
   float by = my + 92.0f;
   for (int i = 0; i < 4; i++) {
      float ry = by + (float)i * 100.0f;
      draw_round_rect(comp, mx + 28.0f, ry, mw - 56.0f, 84.0f, 42.0f,
                      bgs[i].r, bgs[i].g, bgs[i].b, 0.99f,
                      0.0f, 0,0,0,0, 0.0f);
      float lw = measure_text(32.0f, labels[i]);
      draw_text(comp, mx + (mw - lw) * 0.5f, ry + 26.0f, 32.0f, labels[i], fgs[i].r, fgs[i].g, fgs[i].b, 1.0f);
   }
}

void
silex_gl_render_frame(struct silex_compositor *comp)
{
   struct silex_gl *gl = &comp->gl;
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;

   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   glViewport(0, 0, (GLsizei)W, (GLsizei)H);
   glDisable(GL_SCISSOR_TEST);
   if (!comp->drm.powered_on) {
      /* Pure black frame for incell sleep */
      glClearColor(0.0f, 0.0f, 0.0f, 1.0f);
      glClear(GL_COLOR_BUFFER_BIT);
      eglSwapBuffers(gl->dpy, gl->surf);
      return;
   }
   glClearColor(p->surface.r, p->surface.g, p->surface.b, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   bind_quad_vbo(gl);

   gl->vbo_ring_idx = (gl->vbo_ring_idx + 1U) % 16U;
   g_sdf_vcount = 0;
   g_text_vcount = 0;
   g_clock_vcount = 0;
   g_icon_vcount = 0;

   /* Draw active foreground L0 or L1 surface (fades in sync with Overview & dims for L3/Power Menu!) */
   if (!comp->is_locked || comp->lock_alpha < 0.99f) {
      float bg_cover = comp->anim.l3_alpha > comp->anim.ov_alpha ? comp->anim.l3_alpha : comp->anim.ov_alpha;
      if (comp->power_menu_active && bg_cover < 0.85f) bg_cover = 0.85f;
      float bg_dim  = 1.0f - 0.88f * bg_cover;   /* clean 12% brightness dimming in-shader, zero extra full-screen quad! */
      float fg_alpha = 1.0f - comp->anim.ov_alpha; /* synchronized fade-out during multitasking! */
      float bg_blur = 0.0f;

      struct silex_surface *fg = (comp->active_l1 && comp->active_l1->mapped)
                                 ? comp->active_l1 : comp->l0_surface;
      uint32_t kbd_anim_h = (comp->l2_surface && comp->l2_surface->mapped)
                            ? (uint32_t)((float)comp->safe_area.kbd_px * comp->anim.kbd_pos) : 0;
      uint32_t slot_h = (H > comp->safe_area.top_px + comp->safe_area.bottom_px + kbd_anim_h)
                        ? (H - comp->safe_area.top_px - comp->safe_area.bottom_px - kbd_anim_h) : 200;
      if (fg && fg->mapped && fg_alpha > 0.01f) {
         GLuint tex = fg->dmabuf ? fg->dmabuf->gl_tex : fg->shm_tex;
         if (tex) {
            draw_tex_rect_fx(comp, tex, 0, (int32_t)comp->safe_area.top_px, W, slot_h,
                             fg_alpha, fg_alpha >= 0.999f, bg_dim, bg_blur);
         }
         /* Render any mapped xdg_popup menus/popovers above the active L1 app! */
         uint32_t ref_w = fg->configured_w ? fg->configured_w : 360U;
         struct silex_surface *ps;
         wl_list_for_each(ps, &comp->surfaces, link) {
            if (!ps->mapped || !ps->is_popup || ps->popup_parent != fg)
               continue;
            GLuint ptex = ps->dmabuf ? ps->dmabuf->gl_tex : ps->shm_tex;
            if (ptex && ps->width > 0 && ps->height > 0) {
               uint32_t bsc = (ps->buffer_scale > 0) ? (uint32_t)ps->buffer_scale : 1;
               uint32_t pw = (ps->width * W) / (ref_w * bsc);
               uint32_t ph = (ps->height * W) / (ref_w * bsc);
               draw_tex_rect_fx(comp, ptex, ps->x, ps->y, pw, ph,
                                fg_alpha, false, bg_dim, bg_blur);
            }
         }
      }

      /* Draw L2 Keyboard sliding smoothly from bottom with its own background synced */
      if (comp->l2_surface && comp->l2_surface->mapped && comp->anim.kbd_pos > 0.01f && fg_alpha > 0.01f) {
         struct silex_surface *k = comp->l2_surface;
         GLuint tex = k->dmabuf ? k->dmabuf->gl_tex : k->shm_tex;
         if (tex) {
            int32_t slide_y = (int32_t)(H - comp->safe_area.bottom_px) - (int32_t)kbd_anim_h;
            draw_tex_rect_fx(comp, tex, 0, slide_y, W, comp->safe_area.kbd_px,
                             fg_alpha, fg_alpha >= 0.999f, bg_dim, bg_blur);
         }
      }
   }

   /* Built-in Top Status Bar + Overview + L3 Overlays + L4 3-Key Nav Bar */
   draw_shell_chrome(comp);

   /* Draw L5 Lock surface (with smooth spring unlock fade-out!) */
   bool drew_ext_lock = false;
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (!s->mapped || s->layer != SILEX_LAYER_L5_LOCK)
         continue;
      GLuint tex = s->dmabuf ? s->dmabuf->gl_tex : s->shm_tex;
      if (tex) {
         draw_tex_rect(comp, tex, s->x, s->y, s->width, s->height, 1.0f, true);
         drew_ext_lock = true;
      }
   }
   /* Layer 4: L5 Lock Screen (with unified status bar & strict per-layer flush!) */
   float la = comp->is_locked ? 1.0f : comp->lock_alpha;
   if (la > 0.01f && !drew_ext_lock) {
      draw_lock_screen(comp, la);
      draw_top_status_bar(comp, true, !comp->lock.pin_mode && comp->anim.l3_alpha < 0.05f, la);
      flush_ui_batches(comp);
   }

   /* Allow Notification Center & Control Center on top of Lock Screen (preserving Lock Screen cards!) */
   if (comp->is_locked && comp->anim.l3_alpha > 0.01f) {
      draw_solid_rect(comp, 0, 0, W, H, 0.0f, 0.0f, 0.0f, 0.58f * comp->anim.l3_alpha);
      draw_l3_overlay(comp, comp->anim.l3_alpha);
      draw_top_status_bar(comp, true, false, 1.0f);
      flush_ui_batches(comp);
   }

   /* Layer 5: Floating Volume HUD (strictly above Lock Screen & L3) */
   draw_volume_hud(comp);
   flush_ui_batches(comp);

   if (comp->power_menu_active) {
      draw_power_menu(comp);
      flush_ui_batches(comp);
   }

   /* Unified Single-Pass Hardware Multiply Filter:
    * 1) Ultra-low-brightness DC-like Software Dimming (1..15%: HW locked at 64, GPU dims 0.36..1.00, 0 flicker!)
    * 2) Eye Care Warm Color Temperature (4000K blue-light reduction) */
   float dc_dim = 1.0f;
   if (comp->telemetry.brightness_pct > 0 && comp->telemetry.brightness_pct < 15) {
      float t = (float)(comp->telemetry.brightness_pct - 1) / 14.0f;
      if (t < 0.0f) t = 0.0f;
      dc_dim = 0.36f + 0.64f * t;
   }
   if (comp->telemetry.eye_care_on || dc_dim < 0.999f) {
      float mr = dc_dim * (comp->telemetry.eye_care_on ? 1.00f : 1.0f);
      float mg = dc_dim * (comp->telemetry.eye_care_on ? 0.84f : 1.0f);
      float mb = dc_dim * (comp->telemetry.eye_care_on ? 0.62f : 1.0f);
      float ndc[4] = { -1.0f, -1.0f, 2.0f, 2.0f };
      glEnable(GL_BLEND);
      glBlendFunc(GL_DST_COLOR, GL_ZERO);
      bind_quad_vbo(gl);
      glUseProgram(gl->prog_solid);
      glUniform4fv(gl->u_solid_rect, 1, ndc);
      glUniform4f(gl->u_solid_color, mr, mg, mb, 1.0f);
      glDrawArrays(GL_TRIANGLES, 0, 6);
   }

   glDisable(GL_BLEND);
   if (gl->last_fence_fd >= 0) {
      close(gl->last_fence_fd);
      gl->last_fence_fd = -1;
   }
   if (gl->create_sync && gl->destroy_sync && gl->dup_native_fence_fd && comp->drm.props.plane_in_fence_fd) {
      EGLSyncKHR sync = gl->create_sync(gl->dpy, EGL_SYNC_NATIVE_FENCE_ANDROID, NULL);
      if (sync != EGL_NO_SYNC_KHR) {
         glFlush();
         gl->last_fence_fd = gl->dup_native_fence_fd(gl->dpy, sync);
         gl->destroy_sync(gl->dpy, sync);
      }
   }
   eglSwapBuffers(gl->dpy, gl->surf);
}

void
silex_sw_render_frame(struct silex_compositor *comp)
{
   struct silex_drm *drm = &comp->drm;
   uint8_t *dst = drm->dumb_map[drm->dumb_idx];
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   /* Fill dark slate background */
   for (uint32_t y = 0; y < H; y++) {
      uint32_t *row = (uint32_t *)(dst + y * drm->dumb_pitch);
      uint32_t bg = comp->is_locked ? 0xff000000U : 0xff12141aU;
      for (uint32_t x = 0; x < W; x++)
         row[x] = bg;
   }
   /* Blit SHM surfaces in Z-order */
   for (int layer = SILEX_LAYER_L0_TERMINAL; layer < SILEX_LAYER_COUNT; layer++) {
      if (comp->is_locked && layer != SILEX_LAYER_L5_LOCK)
         continue;
      struct silex_surface *s;
      wl_list_for_each(s, &comp->surfaces, link) {
         if (!s->mapped || s->layer != (enum silex_layer)layer || !s->buffer_res || s->dmabuf)
            continue;
         struct wl_shm_buffer *shm = wl_shm_buffer_get(s->buffer_res);
         if (!shm) continue;
         uint32_t sw = (uint32_t)wl_shm_buffer_get_width(shm);
         uint32_t sh = (uint32_t)wl_shm_buffer_get_height(shm);
         uint32_t sp = (uint32_t)wl_shm_buffer_get_stride(shm);
         uint8_t *src = wl_shm_buffer_get_data(shm);
         wl_shm_buffer_begin_access(shm);
         for (uint32_t y = 0; y < sh && (uint32_t)(s->y + (int32_t)y) < H; y++) {
            uint32_t cw = sw;
            if ((uint32_t)(s->x + (int32_t)cw) > W) cw = W - (uint32_t)s->x;
            memcpy(dst + (s->y + y) * drm->dumb_pitch + s->x * 4, src + y * sp, cw * 4);
         }
         wl_shm_buffer_end_access(shm);
      }
   }
}
