#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <wayland-server-protocol.h>

#include "silex.h"
#include "font_ios_ui.h"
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

   gl->create_image = (PFNEGLCREATEIMAGEKHRPROC)eglGetProcAddress("eglCreateImageKHR");
   gl->destroy_image = (PFNEGLDESTROYIMAGEKHRPROC)eglGetProcAddress("eglDestroyImageKHR");
   gl->image_target_tex2d = (PFNGLEGLIMAGETARGETTEXTURE2DOESPROC)eglGetProcAddress("glEGLImageTargetTexture2DOES");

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
      "  o_col = vec4(c.rgb * u_dim_blur.x, c.a * u_alpha);\n"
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
   glGenBuffers(1, &gl->text_vbo);
   glGenBuffers(1, &gl->icon_vbo);

   glGenTextures(1, &gl->font_tex);
   glBindTexture(GL_TEXTURE_2D, gl->font_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_UI_FONT_ATLAS_W, SILEX_UI_FONT_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_ui_font_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   glGenTextures(1, &gl->icon_tex);
   glBindTexture(GL_TEXTURE_2D, gl->icon_tex);
   glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_R8, SILEX_ICON_ATLAS_W, SILEX_ICON_ATLAS_H,
                0, GL_RED, GL_UNSIGNED_BYTE, silex_icon_atlas);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);

   /* Single-pass SDF rounded-rect + glass border + analytical soft shadow shader */
   const char *vs_sdf =
      "#version 300 es\n"
      "layout(location=0) in vec2 a_pos;\n"
      "uniform vec4 u_rect;\n"
      "uniform vec2 u_size;\n"
      "out vec2 v_local;\n"
      "void main() {\n"
      "  vec2 p = u_rect.xy + a_pos * u_rect.zw;\n"
      "  gl_Position = vec4(p, 0.0, 1.0);\n"
      "  v_local = (a_pos - 0.5) * u_size;\n"
      "}\n";
   const char *fs_sdf =
      "#version 300 es\n"
      "precision highp float;\n"
      "uniform vec2 u_size;\n"
      "uniform vec4 u_color;\n"
      "uniform vec4 u_border_col;\n"
      "uniform vec4 u_params;\n" /* x=radius, y=border_w, z=shadow_blur, w=pad */
      "in vec2 v_local;\n"
      "out vec4 o_col;\n"
      "void main() {\n"
      "  vec2 half_sz = u_size * 0.5 - vec2(u_params.w);\n"
      "  float rad = min(u_params.x, min(half_sz.x, half_sz.y));\n"
      "  vec2 q = abs(v_local) - half_sz + vec2(rad);\n"
      "  float d = length(max(q, 0.0)) + min(max(q.x, q.y), 0.0) - rad;\n"
      "  float fill_a = smoothstep(0.8, -0.8, d);\n"
      "  vec4 col = u_color;\n"
      "  if (u_params.y > 0.01) {\n"
      "    float ba = smoothstep(-u_params.y - 0.8, -u_params.y + 0.8, d) * fill_a;\n"
      "    col.rgb = mix(col.rgb, u_border_col.rgb, ba * u_border_col.a);\n"
      "    col.a = max(col.a, ba * u_border_col.a);\n"
      "  }\n"
      "  if (fill_a > 0.001) {\n"
      "    o_col = vec4(col.rgb, col.a * fill_a);\n"
      "  } else if (u_params.z > 0.5) {\n"
      "    float t = clamp(1.0 - max(d, 0.0) / u_params.z, 0.0, 1.0);\n"
      "    o_col = vec4(0.0, 0.0, 0.0, t * t * 0.45 * u_color.a);\n"
      "  } else {\n"
      "    discard;\n"
      "  }\n"
      "}\n";
   gl->prog_sdf = compile_program(vs_sdf, fs_sdf);
   gl->u_sdf_rect = glGetUniformLocation(gl->prog_sdf, "u_rect");
   gl->u_sdf_size = glGetUniformLocation(gl->prog_sdf, "u_size");
   gl->u_sdf_color = glGetUniformLocation(gl->prog_sdf, "u_color");
   gl->u_sdf_border_col = glGetUniformLocation(gl->prog_sdf, "u_border_col");
   gl->u_sdf_params = glGetUniformLocation(gl->prog_sdf, "u_params");

   float quad[12] = { 0,0,  1,0,  0,1,  1,0,  1,1,  0,1 };
   glGenBuffers(1, &gl->quad_vbo);
   glBindBuffer(GL_ARRAY_BUFFER, gl->quad_vbo);
   glBufferData(GL_ARRAY_BUFFER, sizeof(quad), quad, GL_STATIC_DRAW);

   fprintf(stderr, "[silex-gl] GLES 3.0 ready: %s / %s / %s\n",
           glGetString(GL_VENDOR), glGetString(GL_RENDERER), glGetString(GL_VERSION));
   return (gl->prog_solid && gl->prog_tex && gl->prog_glyph && gl->prog_sdf);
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
   if (!surf->shm_tex)
      glGenTextures(1, &surf->shm_tex);
   glBindTexture(GL_TEXTURE_2D, surf->shm_tex);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
   glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
   glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)w, (GLsizei)h, 0, GL_BGRA_EXT, GL_UNSIGNED_BYTE, data);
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

static void
bind_quad_vbo(struct silex_gl *gl)
{
   glBindBuffer(GL_ARRAY_BUFFER, gl->quad_vbo);
   glDisableVertexAttribArray(1);
   glDisableVertexAttribArray(2);
   glEnableVertexAttribArray(0);
   glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, 0, 0);
}

static void
draw_solid_rect(struct silex_compositor *comp, int32_t x, int32_t y, uint32_t w, uint32_t h,
                float r, float g, float b, float a)
{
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

static void
flush_ui_batches(struct silex_compositor *comp)
{
   struct silex_gl *gl = &comp->gl;
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   glUseProgram(gl->prog_glyph);
   glActiveTexture(GL_TEXTURE0);

   if (g_icon_vcount > 0) {
      glBindTexture(GL_TEXTURE_2D, gl->icon_tex);
      glBindBuffer(GL_ARRAY_BUFFER, gl->icon_vbo);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g_icon_vcount * (int)sizeof(struct glyph_vtx)),
                   g_icon_batch, GL_STREAM_DRAW);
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
      glBindBuffer(GL_ARRAY_BUFFER, gl->text_vbo);
      glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(g_text_vcount * (int)sizeof(struct glyph_vtx)),
                   g_text_batch, GL_STREAM_DRAW);
      glEnableVertexAttribArray(0);
      glVertexAttribPointer(0, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)0);
      glEnableVertexAttribArray(1);
      glVertexAttribPointer(1, 2, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)8);
      glEnableVertexAttribArray(2);
      glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(struct glyph_vtx), (void *)16);
      glDrawArrays(GL_TRIANGLES, 0, g_text_vcount);
      g_text_vcount = 0;
   }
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
   struct silex_gl *gl = &comp->gl;
   float pad = (shadow_blur > 0.5f) ? shadow_blur : 0.0f;
   float qx = x - pad, qy = y - pad, qw = w + pad * 2.0f, qh = h + pad * 2.0f;
   float ndc[4];
   px_to_ndc_rect(&comp->transform, (int32_t)qx, (int32_t)qy, (uint32_t)qw, (uint32_t)qh, ndc);
   glEnable(GL_BLEND);
   glBlendFunc(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA);
   bind_quad_vbo(gl);
   glUseProgram(gl->prog_sdf);
   glUniform4fv(gl->u_sdf_rect, 1, ndc);
   glUniform2f(gl->u_sdf_size, qw, qh);
   glUniform4f(gl->u_sdf_color, r, g, b, a);
   glUniform4f(gl->u_sdf_border_col, br, bg, bb, ba);
   glUniform4f(gl->u_sdf_params, radius, border_w, shadow_blur, pad);
   glDrawArrays(GL_TRIANGLES, 0, 6);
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
   uint32_t H = comp->transform.phys_h;
   uint32_t top = comp->safe_area.top_px;
   uint32_t bot = comp->safe_area.bottom_px;

   draw_solid_rect(comp, 0, (int32_t)top, W, H - top - bot,
                   p->surface.r, p->surface.g, p->surface.b, 0.90f * alpha);
   draw_text(comp, 34.0f, (float)top + 22.0f, 42.0f, "Recents",
             p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

   struct silex_surface *cards[16];
   int n = 0;
   if (comp->l0_surface && comp->l0_surface->mapped)
      cards[n++] = comp->l0_surface;
   struct silex_surface *s;
   wl_list_for_each(s, &comp->surfaces, link) {
      if (s->mapped && s->layer == SILEX_LAYER_L1_APP && n < 16)
         cards[n++] = s;
   }

   int32_t pad = 28;
   int32_t cw = ((int32_t)W - pad * 3) / 2;
   int32_t ch = 420;
   int32_t gy = (int32_t)top + 96 + (int32_t)((1.0f - alpha) * 44.0f);

   for (int i = 0; i < n; i++) {
      int col = i % 2, row = i / 2;
      int32_t cx = pad + col * (cw + pad);
      int32_t cy = gy + row * (ch + pad);
      bool focused = (cards[i] == comp->focused_surface);

      /* M3 Surface Container High card + Primary outline on focused */
      draw_round_rect(comp, (float)cx, (float)cy, (float)cw, (float)ch, 28.0f,
                      p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b, 0.98f * alpha,
                      focused ? 3.0f : 1.5f,
                      focused ? p->primary.r : p->outline_variant.r,
                      focused ? p->primary.g : p->outline_variant.g,
                      focused ? p->primary.b : p->outline_variant.b,
                      (focused ? 0.95f : 0.70f) * alpha, 0.0f);

      const char *lbl = cards[i]->title[0] ? cards[i]->title :
                        (cards[i]->app_id[0] ? cards[i]->app_id : "App");
      float max_tw = (cards[i]->layer == SILEX_LAYER_L1_APP) ? (float)(cw - 82) : (float)(cw - 36);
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
         draw_round_rect(comp, (float)(cx + cw - 54), (float)(cy + 8), 44.0f, 44.0f, 22.0f,
                         p->error_container.r, p->error_container.g, p->error_container.b, 0.98f * alpha,
                         0.0f, 0,0,0,0, 0.0f);
         draw_icon(comp, ICON_CLOSE, (float)(cx + cw - 32), (float)(cy + 30), 22.0f,
                   p->on_error_container.r, p->on_error_container.g, p->on_error_container.b, alpha);
      }

      /* Live surface thumbnail inset */
      GLuint tex = cards[i]->dmabuf ? cards[i]->dmabuf->gl_tex : cards[i]->shm_tex;
      if (tex)
         draw_tex_rect(comp, tex, cx + 8, cy + 58, (uint32_t)(cw - 16), (uint32_t)(ch - 70), alpha, true);
      else
         draw_round_rect(comp, (float)(cx + 8), (float)(cy + 58), (float)(cw - 16), (float)(ch - 70),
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

static void
draw_l3_overlay(struct silex_compositor *comp, float alpha)
{
   enum silex_l3_mode mode = (comp->l3_mode != SILEX_L3_NONE) ? comp->l3_mode : comp->anim.last_l3_mode;
   if (mode == SILEX_L3_NONE) return;

   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t top = comp->safe_area.top_px;
   uint32_t bot = comp->safe_area.bottom_px;
   uint32_t nav_y = H - bot;

   /* Background dimming is done in-shader on L0/L1/L2 (zero extra overdraw, zero blur!) */
   if (mode == SILEX_L3_CONTROL) {
      int32_t px = 24, pw = (int32_t)W - 48;
      int32_t py = (int32_t)top + 20 - (int32_t)((1.0f - alpha) * 90.0f);

      /* Main M3 Surface Container Quick Settings Sheet */
      draw_round_rect(comp, (float)px, (float)py, (float)pw, 720.0f, 36.0f,
                      p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.99f * alpha,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.75f * alpha, 0.0f);
      /* Centered M3 Drag Handle */
      draw_round_rect(comp, (float)W * 0.5f - 36.0f, (float)(py + 12), 72.0f, 7.0f, 3.5f,
                      p->outline.r, p->outline.g, p->outline.b, 0.55f * alpha, 0, 0,0,0,0, 0);

      draw_text(comp, (float)(px + 28), (float)(py + 28), 36.0f, "Quick Settings",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

      /* Top Telemetry Pill */
      char stats[72];
      snprintf(stats, sizeof(stats), "BAT %d%%%s  |  CPU %d%%  |  RAM %d/%dM",
               comp->telemetry.battery_pct >= 0 ? comp->telemetry.battery_pct : 100,
               comp->telemetry.charging ? "+" : "",
               comp->telemetry.cpu_avg,
               comp->telemetry.mem_used_mb, comp->telemetry.mem_total_mb);
      draw_round_rect(comp, (float)(px + 24), (float)(py + 72), (float)(pw - 48), 38.0f, 19.0f,
                      p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b, 0.98f * alpha,
                      0.0f, 0,0,0,0, 0.0f);
      draw_text(comp, (float)(px + 42), (float)(py + 79), 22.0f, stats,
                p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);

      /* 1. Thick M3 Capsule Brightness Slider */
      int32_t sx = px + 24, sw = pw - 48, sy = py + 124, sh = 74;
      draw_round_rect(comp, (float)sx, (float)sy, (float)sw, (float)sh, 37.0f,
                      p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b,
                      0.98f * alpha, 0.0f, 0,0,0,0, 0.0f);
      float fill_w = (float)((sw * comp->telemetry.brightness_pct) / 100);
      if (fill_w < 74.0f) fill_w = 74.0f;
      draw_round_rect(comp, (float)sx, (float)sy, fill_w, (float)sh, 37.0f,
                      p->primary.r, p->primary.g, p->primary.b, 0.99f * alpha, 0.0f, 0,0,0,0, 0.0f);
      draw_icon(comp, ICON_SUN, (float)(sx + 38), (float)(sy + sh / 2), 34.0f,
                p->on_primary.r, p->on_primary.g, p->on_primary.b, alpha);
      char bpct[16];
      snprintf(bpct, sizeof(bpct), "%d%%", comp->telemetry.brightness_pct);
      float bpw = measure_text(28.0f, bpct);
      bool on_pri_b = (fill_w > (float)sw - bpw - 36.0f);
      draw_text(comp, (float)(sx + sw) - bpw - 26.0f, (float)(sy + 22), 28.0f, bpct,
                on_pri_b ? p->on_primary.r : p->on_surface.r,
                on_pri_b ? p->on_primary.g : p->on_surface.g,
                on_pri_b ? p->on_primary.b : p->on_surface.b, alpha);

      /* 2. Thick M3 Capsule Volume Slider */
      int32_t vy = py + 216;
      draw_round_rect(comp, (float)sx, (float)vy, (float)sw, (float)sh, 37.0f,
                      p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b,
                      0.98f * alpha, 0.0f, 0,0,0,0, 0.0f);
      float vfill_w = (float)((sw * comp->telemetry.volume_pct) / 100);
      if (vfill_w > 0.0f && vfill_w < 74.0f) vfill_w = 74.0f;
      if (vfill_w > 0.0f) {
         draw_round_rect(comp, (float)sx, (float)vy, vfill_w, (float)sh, 37.0f,
                         p->primary.r, p->primary.g, p->primary.b, 0.99f * alpha, 0.0f, 0,0,0,0, 0.0f);
      }
      bool on_pri_vl = (vfill_w >= 86.0f);
      draw_text(comp, (float)(sx + 26), (float)(vy + 22), 26.0f, "VOL",
                on_pri_vl ? p->on_primary.r : p->on_surface.r,
                on_pri_vl ? p->on_primary.g : p->on_surface.g,
                on_pri_vl ? p->on_primary.b : p->on_surface.b, alpha);
      char vpct[16];
      snprintf(vpct, sizeof(vpct), "%d%%", comp->telemetry.volume_pct);
      float vpw = measure_text(28.0f, vpct);
      bool on_pri_v = (vfill_w > (float)sw - vpw - 36.0f);
      draw_text(comp, (float)(sx + sw) - vpw - 26.0f, (float)(vy + 22), 28.0f, vpct,
                on_pri_v ? p->on_primary.r : p->on_surface.r,
                on_pri_v ? p->on_primary.g : p->on_surface.g,
                on_pri_v ? p->on_primary.b : p->on_surface.b, alpha);

      /* 3. 2x3 Material You Large Pill Tiles (Active=primary_container, Inactive=surface_container_high) */
      int32_t tw = (pw - 64) / 2, th = 112;
      const char *titles[6] = {
         "Wi-Fi",
         "Keyboard",
         "Theme",
         "Power",
         "Sleep",
         "Lock"
      };
      const char *subs[6] = {
         comp->telemetry.wifi_on ? "Connected" : "Off",
         comp->kbd_visible ? "Visible" : "Hidden",
         p->name,
         "Menu",
         "Display Off",
         "Secure L5"
      };
      int icons[6] = {
         comp->telemetry.wifi_on ? ICON_WIFI : ICON_WIFI_OFF,
         ICON_KEYBOARD,
         ICON_SUN,
         ICON_CLOSE,
         ICON_MOON,
         ICON_LOCK
      };
      bool active[6] = {
         comp->telemetry.wifi_on,
         comp->kbd_visible,
         true,   /* Theme tile always highlighted with dynamic palette */
         false,
         false,
         false
      };
      for (int i = 0; i < 6; i++) {
         int col = i % 2, row = i / 2;
         int32_t tx = px + 24 + col * (tw + 16);
         int32_t ty = py + 318 + row * (th + 16);
         struct m3_rgb bg = active[i] ? (i == 2 ? p->tertiary_container : p->primary_container)
                                      : p->surface_container_high;
         struct m3_rgb fg = active[i] ? (i == 2 ? p->on_tertiary_container : p->on_primary_container)
                                      : p->on_surface;
         struct m3_rgb sub_c = active[i] ? fg : p->on_surface_variant;

         draw_round_rect(comp, (float)tx, (float)ty, (float)tw, (float)th, 28.0f,
                         bg.r, bg.g, bg.b, 0.99f * alpha,
                         1.0f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b,
                         (active[i] ? 0.25f : 0.55f) * alpha, 0.0f);
         /* M3 icon circle badge */
         draw_round_rect(comp, (float)(tx + 18), (float)(ty + 24), 64.0f, 64.0f, 32.0f,
                         fg.r, fg.g, fg.b, 0.14f * alpha, 0.0f, 0,0,0,0, 0.0f);
         draw_icon(comp, icons[i], (float)(tx + 50), (float)(ty + 56), 34.0f, fg.r, fg.g, fg.b, alpha);
         draw_text(comp, (float)(tx + 96), (float)(ty + 24), 28.0f, titles[i], fg.r, fg.g, fg.b, alpha);
         draw_text(comp, (float)(tx + 96), (float)(ty + 60), 22.0f, subs[i], sub_c.r, sub_c.g, sub_c.b, 0.85f * alpha);
      }
   } else if (mode == SILEX_L3_NOTIF) {
      int32_t py = (int32_t)top + 24 - (int32_t)((1.0f - alpha) * 90.0f);
      const char *date_s = comp->telemetry.date_str[0] ? comp->telemetry.date_str : "Silex OS";
      draw_text(comp, 34.0f, (float)(py + 6), 24.0f, date_s,
                p->primary.r, p->primary.g, p->primary.b, alpha);
      draw_text(comp, 34.0f, (float)(py + 36), 42.0f, "Notifications",
                p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);

      if (comp->notif_count == 0) {
         draw_round_rect(comp, 24.0f, (float)(py + 106), (float)(W - 48), 124.0f, 28.0f,
                         p->surface_container.r, p->surface_container.g, p->surface_container.b, 0.98f * alpha,
                         1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.65f * alpha, 0.0f);
         const char *empty = "No New Notifications";
         float ew = measure_text(30.0f, empty);
         draw_text(comp, ((float)W - ew) * 0.5f, (float)(py + 152), 30.0f, empty,
                   p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
      } else {
         int32_t cy = py + 104;
         for (int i = 0; i < comp->notif_count && i < 6; i++) {
            draw_round_rect(comp, 24.0f, (float)cy, (float)(W - 48), 124.0f, 28.0f,
                            p->surface_container_high.r, p->surface_container_high.g, p->surface_container_high.b,
                            0.99f * alpha, 1.5f,
                            p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.60f * alpha, 0.0f);
            draw_round_rect(comp, 46.0f, (float)(cy + 22), 14.0f, 14.0f, 7.0f,
                            p->primary.r, p->primary.g, p->primary.b, alpha, 0, 0,0,0,0, 0);
            draw_text(comp, 72.0f, (float)(cy + 14), 30.0f, comp->notifs[i].title,
                      p->on_surface.r, p->on_surface.g, p->on_surface.b, alpha);
            float tw_t = measure_text(22.0f, comp->notifs[i].time_str);
            draw_text(comp, (float)(W - 48) - tw_t, (float)(cy + 18), 22.0f,
                      comp->notifs[i].time_str, p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
            char body_line[46];
            snprintf(body_line, sizeof(body_line), "%.42s", comp->notifs[i].body);
            draw_text(comp, 46.0f, (float)(cy + 66), 25.0f, body_line,
                      p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, alpha);
            cy += 138;
         }
         /* One-handed bottom-right M3 Tonal Clear All pill button */
         float cbx = (float)W - 236.0f;
         float cby = (float)nav_y - 106.0f + (1.0f - alpha) * 40.0f;
         draw_round_rect(comp, cbx, cby, 208.0f, 72.0f, 36.0f,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b, 0.99f * alpha,
                         1.0f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.50f * alpha, 0.0f);
         float cw_t = measure_text(28.0f, "Clear All");
         draw_text(comp, cbx + (208.0f - cw_t) * 0.5f, cby + 21.0f, 28.0f, "Clear All",
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, alpha);
      }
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
draw_shell_chrome(struct silex_compositor *comp)
{
   if (comp->is_locked)
      return;
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   uint32_t top_h = comp->safe_area.top_px;
   uint32_t nav_h = comp->safe_area.bottom_px;
   uint32_t nav_y = H - nav_h;

   /* Top Status Bar (36dp = 72px notch-clear): M3 Surface */
   draw_solid_rect(comp, 0, 0, W, top_h, p->surface.r, p->surface.g, p->surface.b, 1.0f);
   draw_text(comp, 32.0f, 20.0f, 32.0f,
             comp->telemetry.clock_str[0] ? comp->telemetry.clock_str : "00:00",
             p->on_surface.r, p->on_surface.g, p->on_surface.b, 1.0f);

   /* Right side: Wi-Fi icon + Battery % + M3 Battery graphic */
   float cy_top = (float)top_h * 0.5f + 2.0f;
   draw_ios_battery(comp, (float)W - 28.0f, cy_top, comp->telemetry.battery_pct, comp->telemetry.charging);
   char bpct[12];
   snprintf(bpct, sizeof(bpct), "%d%%", comp->telemetry.battery_pct >= 0 ? comp->telemetry.battery_pct : 100);
   float bpw = measure_text(24.0f, bpct);
   draw_text(comp, (float)W - 92.0f - bpw, 24.0f, 24.0f, bpct,
             p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, 1.0f);
   draw_icon(comp, comp->telemetry.wifi_on ? ICON_WIFI : ICON_WIFI_OFF,
             (float)W - 118.0f - bpw, cy_top, 30.0f,
             comp->telemetry.wifi_on ? p->on_surface.r : p->outline.r,
             comp->telemetry.wifi_on ? p->on_surface.g : p->outline.g,
             comp->telemetry.wifi_on ? p->on_surface.b : p->outline.b, 1.0f);

   /* Animated L1 Overview */
   if (comp->anim.ov_alpha > 0.01f)
      draw_overview(comp, comp->anim.ov_alpha);

   /* Animated L3 Overlays (strictly above L0-L2, strictly below L4!) */
   if (comp->anim.l3_alpha > 0.01f)
      draw_l3_overlay(comp, comp->anim.l3_alpha);

   /* M3 Predictive Back Edge Indicator */
   draw_predictive_back(comp);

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
         /* Material Design 3 Active Indicator Pill */
         draw_round_rect(comp, cx - 54.0f, cy - 26.0f, 108.0f, 52.0f, 26.0f,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         is_active ? 0.98f : 0.60f, 0.0f, 0,0,0,0, 0.0f);
      }
      if (k == 0) {
         /* Left [Overview]: crisp rounded square icon */
         struct m3_rgb ic = is_active ? p->on_secondary_container : p->on_surface_variant;
         draw_round_rect(comp, cx - 15.0f, cy - 15.0f, 30.0f, 30.0f, 8.0f,
                         0,0,0,0, 2.8f, ic.r, ic.g, ic.b, 0.95f, 0.0f);
      } else if (k == 1) {
         /* Center [Home Pill]: single-tap returns to L0 Terminal */
         struct m3_rgb hc = comp->kbd_visible ? p->primary : p->on_surface;
         draw_round_rect(comp, cx - 72.0f, cy - 5.0f, 144.0f, 10.0f, 5.0f,
                         hc.r, hc.g, hc.b, 0.95f, 0.0f, 0,0,0,0, 0.0f);
      } else {
         /* Right [Dock]: crisp 2x2 rounded app grid icon */
         struct m3_rgb ic = is_active ? p->on_secondary_container : p->on_surface_variant;
         draw_icon(comp, ICON_GRID, cx, cy, 34.0f, ic.r, ic.g, ic.b, 0.95f);
      }
   }
}

static void
draw_lock_screen(struct silex_compositor *comp)
{
   const struct m3_palette *p = m3_theme_get(comp->theme_idx);
   uint32_t W = comp->transform.phys_w;
   uint32_t H = comp->transform.phys_h;
   struct silex_lock *lk = &comp->lock;
   uint32_t now = silex_now_msec();

   /* Deep Material You Surface backdrop */
   draw_solid_rect(comp, 0, 0, W, H, p->surface.r, p->surface.g, p->surface.b, 1.0f);

   /* Top notch-clear status */
   draw_icon(comp, ICON_LOCK, 46.0f, 38.0f, 28.0f, p->primary.r, p->primary.g, p->primary.b, 0.95f);
   draw_ios_battery(comp, (float)W - 28.0f, 38.0f, comp->telemetry.battery_pct, comp->telemetry.charging);

   if (!lk->pin_mode) {
      float lift = lk->swipe_offset * 130.0f;
      float fade = 1.0f - lk->swipe_offset * 0.55f;

      /* Unified Material You Clock + Date Pill (moves as ONE unit) */
      draw_round_rect(comp, 48.0f, 124.0f - lift, (float)W - 96.0f, 228.0f, 48.0f,
                      p->surface_container_low.r, p->surface_container_low.g, p->surface_container_low.b, 0.96f * fade,
                      1.5f, p->outline_variant.r, p->outline_variant.g, p->outline_variant.b, 0.60f * fade, 0.0f);

      const char *date_s = comp->telemetry.date_str[0] ? comp->telemetry.date_str : "Silex OS";
      float dw = measure_text(32.0f, date_s);
      draw_text(comp, ((float)W - dw) * 0.5f, 154.0f - lift, 32.0f, date_s,
                p->on_surface_variant.r, p->on_surface_variant.g, p->on_surface_variant.b, fade);

      const char *clk = comp->telemetry.clock_str[0] ? comp->telemetry.clock_str : "00:00";
      float clk_w = measure_text(132.0f, clk);
      draw_text(comp, ((float)W - clk_w) * 0.5f, 196.0f - lift, 132.0f, clk,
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
      snprintf(gfreq, sizeof(gfreq), "%d MHz  ES3", comp->telemetry.gpu_mhz ? comp->telemetry.gpu_mhz : 390);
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
                      p->on_surface.r, p->on_surface.g, p->on_surface.b, 0.85f, 0, 0,0,0,0, 0);
      return;
   }

   /* Material You PIN Keypad with Circle -> Rounded-Square Morphing Micro-interaction! */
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
   draw_text(comp, ((float)W - pw_t) * 0.5f + shake_x * 0.5f, 200.0f, 36.0f, prompt, pc.r, pc.g, pc.b, 1.0f);

   /* M3 PIN Dots with pop-in scale & wrong-PIN shake */
   int target_len = (int)strlen(lk->expected_pin);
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
      float dcy = 310.0f;
      struct m3_rgb dc = err_flash ? p->error : p->primary;
      draw_round_rect(comp, dcx - dsz * 0.5f, dcy - dsz * 0.5f, dsz, dsz, dsz * 0.5f,
                      filled ? dc.r : 0.0f, filled ? dc.g : 0.0f, filled ? dc.b : 0.0f,
                      filled ? 0.99f : 0.0f,
                      2.2f, dc.r, dc.g, dc.b, 0.85f, 0.0f);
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
      float cy = (float)(gy + row * ch) + (float)ch * 0.5f;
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
                         br, bg, bb, 0.98f, 0.0f, 0,0,0,0, 0.0f);
         float tw = measure_text(54.0f, labels[i]);
         draw_text(comp, cx - tw * 0.5f, cy - 27.0f, 54.0f, labels[i], tr, tg, tb, 1.0f);
      } else if (i == 9) {
         draw_round_rect(comp, cx - dia * 0.5f, cy - dia * 0.5f, dia, dia, morph_r,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         0.35f + 0.55f * press_t, 0.0f, 0,0,0,0, 0.0f);
         float tw = measure_text(28.0f, "Cancel");
         draw_text(comp, cx - tw * 0.5f, cy - 14.0f, 28.0f, "Cancel",
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, 0.95f);
      } else {
         draw_round_rect(comp, cx - dia * 0.5f, cy - dia * 0.5f, dia, dia, morph_r,
                         p->secondary_container.r, p->secondary_container.g, p->secondary_container.b,
                         0.35f + 0.55f * press_t, 0.0f, 0,0,0,0, 0.0f);
         draw_icon(comp, ICON_BACKSPACE, cx, cy, 42.0f + 4.0f * press_t,
                   p->on_secondary_container.r, p->on_secondary_container.g, p->on_secondary_container.b, 0.95f);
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

   /* Inner track + M3 primary active fill from bottom up */
   float tx = hx + 16.0f, tw = hw - 32.0f;
   float ty = hy + 24.0f, th = hh - 88.0f;
   draw_round_rect(comp, tx, ty, tw, th, tw * 0.5f,
                   p->surface_container_highest.r, p->surface_container_highest.g, p->surface_container_highest.b,
                   0.98f * a, 0, 0,0,0,0, 0);
   float fh = (th * (float)comp->telemetry.volume_pct) / 100.0f;
   if (fh > 0.0f) {
      if (fh < tw) fh = tw;
      draw_round_rect(comp, tx, ty + th - fh, tw, fh, tw * 0.5f,
                      p->primary.r, p->primary.g, p->primary.b, 0.99f * a, 0, 0,0,0,0, 0);
   }

   char vstr[8];
   snprintf(vstr, sizeof(vstr), "%d", comp->telemetry.volume_pct);
   float vw = measure_text(24.0f, vstr);
   draw_text(comp, hx + (hw - vw) * 0.5f, hy + hh - 46.0f, 24.0f, vstr,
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
   glClearColor(p->surface.r, p->surface.g, p->surface.b, 1.0f);
   glClear(GL_COLOR_BUFFER_BIT);

   bind_quad_vbo(gl);

   g_text_vcount = 0;
   g_icon_vcount = 0;

   /* Draw active foreground L0 or L1 surface (with zero-overdraw pure dimming when L3/Overview open!) */
   if (!comp->is_locked) {
      float bg_cover = comp->anim.l3_alpha > comp->anim.ov_alpha ? comp->anim.l3_alpha : comp->anim.ov_alpha;
      float bg_dim  = 1.0f - 0.80f * bg_cover;   /* clean 20% brightness dimming, no blur */
      float bg_blur = 0.0f;

      struct silex_surface *fg = (comp->active_l1 && comp->active_l1->mapped)
                                 ? comp->active_l1 : comp->l0_surface;
      uint32_t kbd_anim_h = (comp->l2_surface && comp->l2_surface->mapped)
                            ? (uint32_t)((float)comp->safe_area.kbd_px * comp->anim.kbd_pos) : 0;
      uint32_t slot_h = (H > comp->safe_area.top_px + comp->safe_area.bottom_px + kbd_anim_h)
                        ? (H - comp->safe_area.top_px - comp->safe_area.bottom_px - kbd_anim_h) : 200;
      if (fg && fg->mapped) {
         GLuint tex = fg->dmabuf ? fg->dmabuf->gl_tex : fg->shm_tex;
         if (tex) {
            /* Always fill smoothly right down to the sliding keyboard top edge (zero detached gap!) */
            draw_tex_rect_fx(comp, tex, 0, (int32_t)comp->safe_area.top_px, W, slot_h,
                             1.0f, true, bg_dim, bg_blur);
         }
      }

      /* Draw L2 Keyboard sliding smoothly from bottom with its own background synced */
      if (comp->l2_surface && comp->l2_surface->mapped && comp->anim.kbd_pos > 0.01f) {
         struct silex_surface *k = comp->l2_surface;
         GLuint tex = k->dmabuf ? k->dmabuf->gl_tex : k->shm_tex;
         if (tex) {
            int32_t slide_y = (int32_t)(H - comp->safe_area.bottom_px) - (int32_t)kbd_anim_h;
            draw_tex_rect_fx(comp, tex, 0, slide_y, W, comp->safe_area.kbd_px,
                             1.0f, true, bg_dim, bg_blur);
         }
      }
   }

   /* Built-in Top Status Bar + Overview + L3 Overlays + L4 3-Key Nav Bar */
   draw_shell_chrome(comp);

   /* Draw L5 Lock surface (or built-in failsafe iOS-style Lock Screen) on absolute top */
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
   if (comp->is_locked && !drew_ext_lock)
      draw_lock_screen(comp);

   /* Floating Volume HUD & Long-Press Power Menu (always on absolute top!) */
   draw_volume_hud(comp);
   draw_power_menu(comp);

   /* Flush ALL text & SF icons in 2 single batched draw calls (zero VBO race, zero drop!) */
   flush_ui_batches(comp);

   glDisable(GL_BLEND);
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
