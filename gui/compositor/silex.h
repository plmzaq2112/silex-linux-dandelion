#ifndef SILEX_H
#define SILEX_H

#include <stdbool.h>
#include <stdint.h>
#include <sys/types.h>
#include <wayland-server-core.h>
#include <xf86drm.h>
#include <xf86drmMode.h>
#include <drm_fourcc.h>
#include <gbm.h>
#include <EGL/egl.h>
#include <EGL/eglext.h>
#include <GLES3/gl3.h>
#include <GLES2/gl2ext.h>
#include <libinput.h>
#include <libudev.h>
#include <xkbcommon/xkbcommon.h>
#include "m3_theme.h"

/* Frozen Phase 0 Z-Order (bottom to top) */
enum silex_layer {
   SILEX_LAYER_L0_TERMINAL = 0,
   SILEX_LAYER_L1_APP      = 1,
   SILEX_LAYER_L2_KEYBOARD = 2,
   SILEX_LAYER_L3_OVERLAY  = 3,
   SILEX_LAYER_L4_NAVBAR   = 4,
   SILEX_LAYER_L5_LOCK     = 5,
   SILEX_LAYER_COUNT       = 6,
};

enum silex_l3_mode {
   SILEX_L3_NONE    = 0,
   SILEX_L3_NOTIF   = 1,
   SILEX_L3_CONTROL = 2,
   SILEX_L3_DOCK    = 3,
};

/* Virtual keyboard -> compositor injection packet (over Unix DGRAM socket) */
#define SILEX_VKBD_SOCK_NAME "silex-vkbd.sock"
struct silex_vkbd_msg {
   uint32_t type;     /* 1 = key press/release, 2 = modifiers update, 3 = toggle keyboard */
   uint32_t keycode;  /* Linux evdev keycode (e.g. KEY_A = 30) */
   uint32_t state;    /* 1 = pressed, 0 = released */
   uint32_t mods;     /* bit0=Shift, bit1=Ctrl, bit2=Alt */
};

/* Unified display & input coordinate transform */
struct silex_transform {
   uint32_t phys_w;
   uint32_t phys_h;
   uint32_t scale;      /* 2 -> 360x800 dp on 720x1600 */
   uint32_t rotation;   /* 0, 90, 180, 270 */
};

/* Frozen safe-area deductions (in physical pixels) */
struct silex_safe_area {
   uint32_t top_px;     /* Status bar: 26dp = 52px */
   uint32_t bottom_px;  /* L4 nav bar: 40dp = 80px */
   uint32_t kbd_px;     /* L2 keyboard: 232dp = 464px (when visible) */
};

/* Imported Linux DMA-BUF buffer */
struct silex_dmabuf {
   struct wl_resource *buffer_res;
   uint32_t width;
   uint32_t height;
   uint32_t format;
   uint32_t flags;
   int fd;
   uint32_t offset;
   uint32_t stride;
   uint64_t modifier;

   /* Cached GPU/DRM imports */
   EGLImageKHR egl_image;
   GLuint gl_tex;
   uint32_t drm_handle;
   uint32_t drm_fb_id;
   int drm_fd;
};

struct silex_frame_cb {
   struct wl_resource *res;
   struct wl_list link;
};

struct silex_surface {
   struct silex_compositor *comp;
   struct wl_resource *res;
   struct wl_list link; /* comp->surfaces */

   enum silex_layer layer;
   int32_t x, y;
   uint32_t width, height;
   int32_t buffer_scale;
   bool mapped;
   bool opaque;
   char app_id[64];
   char title[64];

   /* Committed buffer (either wl_shm or silex_dmabuf) */
   struct wl_resource *buffer_res;
   struct silex_dmabuf *dmabuf; /* non-NULL if buffer_res is a dmabuf */
   struct wl_listener buffer_destroy_listener;

   /* Pending state */
   struct wl_resource *pending_buffer;
   bool pending_buffer_set;
   bool pending_damage;

   /* GL texture for SHM upload (dmabuf uses dmabuf->gl_tex) */
   GLuint shm_tex;
   uint32_t shm_tex_w, shm_tex_h;

   /* xdg-shell role */
   struct wl_resource *xdg_surface_res;
   struct wl_resource *xdg_toplevel_res;
   struct wl_resource *xdg_popup_res;
   struct silex_surface *parent_toplevel;
   struct silex_surface *popup_parent;
   bool is_popup;
   bool xdg_configured;
   uint32_t configured_w, configured_h;

   /* Pending frame callbacks */
   struct wl_list frame_cbs;
   struct wl_list pending_frame_cbs;
};

/* Atomic KMS property IDs */
struct silex_drm_props {
   uint32_t conn_crtc_id;
   uint32_t crtc_active;
   uint32_t crtc_mode_id;
   uint32_t plane_fb_id;
   uint32_t plane_crtc_id;
   uint32_t plane_src_x, plane_src_y, plane_src_w, plane_src_h;
   uint32_t plane_crtc_x, plane_crtc_y, plane_crtc_w, plane_crtc_h;
   uint32_t plane_in_fence_fd;
   /* Hardware Overlay Plane (MTK disp_ovl0 plane-1, zpos=1) */
   uint32_t ovl_fb_id;
   uint32_t ovl_crtc_id;
   uint32_t ovl_src_x, ovl_src_y, ovl_src_w, ovl_src_h;
   uint32_t ovl_crtc_x, ovl_crtc_y, ovl_crtc_w, ovl_crtc_h;
};

struct silex_drm {
   int fd;
   dev_t render_dev;
   uint32_t conn_id;
   uint32_t crtc_id;
   uint32_t plane_id;
   uint32_t ovl_plane_id;
   bool ovl_active;
   drmModeModeInfo mode;
   uint32_t mode_blob_id;
   struct silex_drm_props props;

   struct gbm_device *gbm;
   struct gbm_surface *gbm_surf;
   struct gbm_bo *current_bo;
   struct gbm_bo *next_bo;

   /* Direct scanout & HW overlay tracking */
   struct wl_resource *scanout_buf_cur;
   struct wl_resource *scanout_buf_next;
   uint64_t direct_scanout_frames;
   uint64_t hw_overlay_frames;
   uint64_t composed_frames;

   bool powered_on;
   bool modeset_needed;
   bool page_flip_pending;

   /* CPU software fallback dumb buffer */
   bool sw_mode;
   uint32_t dumb_handle[2];
   uint32_t dumb_fb[2];
   uint32_t dumb_pitch;
   uint32_t dumb_size;
   uint8_t *dumb_map[2];
   int dumb_idx;

   struct wl_event_source *event_src;
};

struct silex_gl {
   EGLDisplay dpy;
   EGLContext ctx;
   EGLSurface surf;
   EGLConfig cfg;

   PFNEGLCREATEIMAGEKHRPROC create_image;
   PFNEGLDESTROYIMAGEKHRPROC destroy_image;
   PFNGLEGLIMAGETARGETTEXTURE2DOESPROC image_target_tex2d;
   PFNEGLCREATESYNCKHRPROC create_sync;
   PFNEGLDESTROYSYNCKHRPROC destroy_sync;
   PFNEGLDUPNATIVEFENCEFDANDROIDPROC dup_native_fence_fd;
   int last_fence_fd;

   GLuint prog_solid;
   GLint u_solid_rect;
   GLint u_solid_color;

   GLuint prog_tex;
   GLint u_tex_rect;
   GLint u_tex_samp;
   GLint u_tex_alpha;
   GLint u_tex_dim_blur;

   GLuint prog_glyph;
   GLuint font_tex;
   GLuint clock_font_tex;
   GLuint icon_tex;
   GLuint text_vbo[16];
   GLuint clock_vbo[16];
   GLuint icon_vbo[16];

   /* Single-pass Batched SDF rounded-rect + border shader (PowerVR Rogue FP16) */
   GLuint prog_sdf;
   GLuint sdf_vbo[16];
   uint32_t vbo_ring_idx;

   /* Dedicated lightweight vertical capsule slider shader (0..100% SDF-clipped fill) */
   GLuint prog_slider;
   GLint u_sl_rect;
   GLint u_sl_size_rad_fill;
   GLint u_sl_bg;
   GLint u_sl_fg;

   GLuint quad_vbo;
};

#define SILEX_NOTIFY_SOCK_NAME "silex-notify.sock"
#define SILEX_MAX_NOTIFS       12
#define SILEX_MAX_DOCK_APPS    18

struct silex_notif {
   char title[48];
   char body[96];
   char time_str[16];
};

struct silex_dock_app {
   char name[32];
   char exec_cmd[160];
   float r, g, b;
};

struct silex_telemetry {
   int battery_pct;
   bool charging;
   int brightness_pct;
   int brightness_max;
   int volume_pct;
   char backlight_path[128];
   bool wifi_on;
   bool bt_on;
   bool torch_on;
   bool eye_care_on;
   bool muted;
   bool vibrate_mode;
   bool power_save;
   int mem_used_mb;
   int mem_total_mb;
   int cpu_cores;
   int cpu_pct[8];
   int cpu_avg;
   uint64_t prev_cpu_tot[8];
   uint64_t prev_cpu_idle[8];
   int gpu_mhz;
   char clock_str[16];
   char date_str[32];
};

struct silex_lock {
   bool pin_mode;          /* false = clock/swipe view, true = PIN keypad */
   char pin_buf[12];
   int pin_len;
   int pin_target_len;     /* number of PIN digits (default 6, verified via /etc/shadow) */
   int fail_count;
   uint32_t lockout_until_ms;
   uint32_t error_flash_ms;
   int pressed_key;        /* -1 or 0..11 for press highlight */
   uint32_t press_until_ms;
   uint32_t dot_pop_ms[8]; /* timestamp when each PIN dot was entered */
   double swipe_start_y;
   bool swiping;
   float swipe_offset;     /* 0..1 visual pull-up feedback */
};

struct silex_anim {
   float kbd_pos, kbd_vel;
   float l3_alpha, l3_vel;
   float ov_alpha, ov_vel;
   enum silex_l3_mode last_l3_mode;
   uint32_t last_ms;
   bool active;
};

#define SILEX_MAX_TOUCH_SLOTS 10

enum silex_gesture_type {
   SILEX_GEST_NONE = 0,
   SILEX_GEST_TOP_LEFT,
   SILEX_GEST_TOP_RIGHT,
   SILEX_GEST_EDGE_LEFT,
   SILEX_GEST_EDGE_RIGHT,
   SILEX_GEST_NAVBAR,
};

struct silex_touch_slot {
   bool active;
   int32_t id;
   double x, y;
   double start_x, start_y;
   uint32_t start_ms;
   struct silex_surface *target;
   enum silex_gesture_type gesture;
   int navbar_key; /* 0=Overview, 1=Home, 2=Dock */
   bool gesture_fired;
};

struct silex_client_res {
   struct wl_resource *res;
   struct wl_list link;
};

struct silex_input {
   struct udev *udev;
   struct libinput *li;
   struct wl_event_source *li_src;

   struct xkb_context *xkb_ctx;
   struct xkb_keymap *xkb_keymap;
   struct xkb_state *xkb_state;
   char *keymap_str;
   size_t keymap_len;

   struct wl_list touches;    /* struct silex_client_res */
   struct wl_list keyboards;  /* struct silex_client_res */

   struct silex_touch_slot slots[SILEX_MAX_TOUCH_SLOTS];
   uint32_t last_overview_tap_ms;
   int pressed_nav_key;       /* -1 = none, 0..2 for visual highlight */

   /* Android-style Double-Tap-to-Wake (DT2W) */
   uint32_t dt2w_last_ms;
   double dt2w_last_x, dt2w_last_y;

   /* Long-press Power button -> Power Menu */
   struct wl_event_source *power_timer;
   bool power_held;
   bool power_menu_triggered;

   /* Virtual keyboard Unix DGRAM socket */
   int vkbd_fd;
   struct wl_event_source *vkbd_src;
};

struct silex_compositor {
   struct wl_display *display;
   struct wl_event_loop *loop;
   const char *socket_name;

   struct silex_transform transform;
   struct silex_safe_area safe_area;
   struct silex_drm drm;
   struct silex_gl gl;
   struct silex_input input;

   struct wl_list surfaces;
   struct wl_list outputs;

   /* Shell focus & layer state */
   struct silex_surface *focused_surface;
   struct silex_surface *l0_surface;
   struct silex_surface *l2_surface;
   struct silex_surface *active_l1;
   struct silex_surface *prev_l1;
   bool kbd_visible;
   bool l0_kbd_memory;
   enum silex_l3_mode l3_mode;
   bool overview_active;

   /* Wayland clipboard (wl_data_device_manager) */
   struct wl_list data_devices;   /* struct silex_client_res */
   struct wl_resource *selection_source;
   char selection_mime[64];

   /* L3 Overlays, Telemetry, Lock & Animations */
   struct silex_telemetry telemetry;
   struct silex_lock lock;
   struct silex_anim anim;
   struct wl_event_source *telemetry_timer;
   int notif_fd;
   struct wl_event_source *notif_src;
   struct silex_notif notifs[SILEX_MAX_NOTIFS];
   int notif_count;
   struct silex_dock_app dock_apps[SILEX_MAX_DOCK_APPS];
   int dock_count;
   bool dragging_brightness;
   bool dragging_volume;
   bool dragging_vol_hud;
   uint32_t vol_hud_until_ms;
   bool power_menu_active;

   /* Android-style 60s auto-sleep (50s dim -> 60s sleep) */
   struct wl_event_source *idle_timer;
   uint32_t last_activity_ms;
   bool idle_dimmed;

   /* Lock/unlock smooth transition (0.0=unlocked, 1.0=locked) */
   float lock_alpha;
   float lock_vel;

   /* Control Center per-button smooth state transition & spring tap bounce */
   float cc_btn_anim[20];
   uint32_t cc_btn_pop_ms[20];
   bool cc_anim_inited;

   /* Material You (M3) Dynamic Theme & Predictive Back Indicator */
   int theme_idx;
   int back_edge_side;       /* -1=left, +1=right, 0=none */
   float back_edge_y;
   float back_edge_prog;     /* 0.0 .. 1.0 */

   bool running;
   bool is_locked;
   bool output_dirty;
   bool chrome_dirty;
   uint32_t serial;
   uint64_t idle_skips;
};

/* drm_backend.c */
bool silex_drm_init(struct silex_compositor *comp, const char *card_path, bool sw_mode);
void silex_drm_fini(struct silex_compositor *comp);
bool silex_drm_set_power(struct silex_compositor *comp, bool on);
void silex_drm_schedule_repaint(struct silex_compositor *comp);
void silex_drm_schedule_client_repaint(struct silex_compositor *comp);
void silex_drm_dmabuf_destroy_fb(struct silex_dmabuf *db);

/* gl_renderer.c */
bool silex_gl_init(struct silex_compositor *comp);
void silex_gl_fini(struct silex_compositor *comp);
bool silex_gl_import_dmabuf(struct silex_compositor *comp, struct silex_dmabuf *db);
void silex_gl_destroy_dmabuf(struct silex_compositor *comp, struct silex_dmabuf *db);
void silex_gl_upload_shm(struct silex_compositor *comp, struct silex_surface *surf);
void silex_gl_render_frame(struct silex_compositor *comp);
void silex_sw_render_frame(struct silex_compositor *comp);

/* wayland_server.c */
bool silex_wayland_init(struct silex_compositor *comp);
void silex_wayland_fini(struct silex_compositor *comp);
void silex_wayland_send_frame_done(struct silex_compositor *comp, uint32_t msec);
void silex_shell_relayout(struct silex_compositor *comp);
void silex_shell_set_kbd_visible(struct silex_compositor *comp, bool visible);
void silex_shell_set_focus(struct silex_compositor *comp, struct silex_surface *surf);
struct silex_surface *silex_shell_surface_at(struct silex_compositor *comp, double px, double py);
uint32_t silex_now_msec(void);

/* input_backend.c */
bool silex_input_init(struct silex_compositor *comp);
void silex_input_fini(struct silex_compositor *comp);
void silex_input_cancel_surface_touches(struct silex_compositor *comp, struct silex_surface *surf);
void silex_input_send_keymap(struct silex_compositor *comp, struct wl_resource *kbd_res);
void silex_input_send_key(struct silex_compositor *comp, uint32_t keycode, uint32_t state, uint32_t mods_override, bool use_override);

/* wayland_server.c clipboard & close helpers */
void silex_wayland_send_selection(struct silex_compositor *comp, struct wl_client *client);
void silex_shell_close_surface(struct silex_surface *surf);
void silex_shell_alt_tab(struct silex_compositor *comp);

/* shell_ui.c */
void silex_shell_ui_init(struct silex_compositor *comp);
void silex_shell_ui_fini(struct silex_compositor *comp);
void silex_shell_poll_telemetry(struct silex_compositor *comp);
void silex_shell_set_brightness(struct silex_compositor *comp, int pct);
void silex_shell_set_backlight_raw(struct silex_compositor *comp, int hw_val);
void silex_shell_set_bl_power(struct silex_compositor *comp, int bl_power);
void silex_shell_set_volume(struct silex_compositor *comp, int pct, bool show_hud);
void silex_shell_adjust_volume(struct silex_compositor *comp, int delta);
void silex_shell_cycle_theme(struct silex_compositor *comp);
void silex_shell_toggle_eye_care(struct silex_compositor *comp);
void silex_shell_toggle_torch(struct silex_compositor *comp);
void silex_shell_toggle_bt(struct silex_compositor *comp);
void silex_shell_note_activity(struct silex_compositor *comp);
bool silex_shell_vol_hud_hit(struct silex_compositor *comp, double x, double y);
void silex_shell_vol_hud_drag(struct silex_compositor *comp, double y);
bool silex_shell_tick_anim(struct silex_compositor *comp);
bool silex_shell_ui_touch_down(struct silex_compositor *comp, double x, double y);
bool silex_shell_ui_touch_motion(struct silex_compositor *comp, double x, double y);
bool silex_shell_ui_touch_up(struct silex_compositor *comp, double x, double y);

/* lock_screen.c */
void silex_lock_init(struct silex_compositor *comp);
void silex_lock_engage(struct silex_compositor *comp);
void silex_lock_touch_down(struct silex_compositor *comp, double x, double y);
void silex_lock_touch_motion(struct silex_compositor *comp, double x, double y);
void silex_lock_touch_up(struct silex_compositor *comp, double x, double y);
void silex_lock_handle_key(struct silex_compositor *comp, uint32_t keycode, bool pressed);

#endif /* SILEX_H */
