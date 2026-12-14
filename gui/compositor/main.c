#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <wayland-server-core.h>

#include "silex.h"

static struct silex_compositor *g_comp = NULL;

static int
signal_cb(int sig, void *data)
{
   struct silex_compositor *comp = data;
   if (sig == SIGUSR1) {
      /* Toggle display power for Gate 1 sleep/wake test */
      silex_drm_set_power(comp, !comp->drm.powered_on);
      return 0;
   }
   fprintf(stderr, "[silex] Caught signal %d, shutting down (composed=%llu direct_scanout=%llu idle_skips=%llu)\n",
           sig,
           (unsigned long long)comp->drm.composed_frames,
           (unsigned long long)comp->drm.direct_scanout_frames,
           (unsigned long long)comp->idle_skips);
   comp->running = false;
   wl_display_terminate(comp->display);
   return 0;
}

int
main(int argc, char **argv)
{
   const char *card = "/dev/dri/card1";
   bool sw_mode = false;
   const char *startup_cmd = NULL;

   for (int i = 1; i < argc; i++) {
      if (strcmp(argv[i], "--sw") == 0)
         sw_mode = true;
      else if (strcmp(argv[i], "--card") == 0 && i + 1 < argc)
         card = argv[++i];
      else if (strcmp(argv[i], "-e") == 0 && i + 1 < argc)
         startup_cmd = argv[++i];
   }

   struct silex_compositor comp = { 0 };
   g_comp = &comp;
   comp.drm.fd = -1;
   comp.running = true;

   comp.display = wl_display_create();
   if (!comp.display) {
      fprintf(stderr, "[silex] wl_display_create failed\n");
      return 1;
   }
   comp.loop = wl_display_get_event_loop(comp.display);

   if (!silex_drm_init(&comp, card, sw_mode)) {
      fprintf(stderr, "[silex] DRM backend init failed\n");
      return 1;
   }
   if (!sw_mode && !silex_gl_init(&comp)) {
      fprintf(stderr, "[silex] GLES 3.0 renderer init failed\n");
      silex_drm_fini(&comp);
      return 1;
   }
   if (!silex_wayland_init(&comp)) {
      fprintf(stderr, "[silex] Wayland server init failed\n");
      return 1;
   }
   silex_input_init(&comp);
   silex_shell_ui_init(&comp);
   silex_lock_init(&comp);

   struct wl_event_source *s_int  = wl_event_loop_add_signal(comp.loop, SIGINT,  signal_cb, &comp);
   struct wl_event_source *s_term = wl_event_loop_add_signal(comp.loop, SIGTERM, signal_cb, &comp);
   struct wl_event_source *s_usr1 = wl_event_loop_add_signal(comp.loop, SIGUSR1, signal_cb, &comp);

   /* Initial modeset + clear frame */
   silex_drm_schedule_repaint(&comp);

   if (startup_cmd) {
      setenv("WAYLAND_DISPLAY", comp.socket_name, 1);
      if (fork() == 0) {
         execl("/bin/sh", "sh", "-c", startup_cmd, (char *)NULL);
         _exit(127);
      }
   }

   wl_display_run(comp.display);

   comp.running = false;
   wl_display_destroy_clients(comp.display);
   wl_event_source_remove(s_int);
   wl_event_source_remove(s_term);
   wl_event_source_remove(s_usr1);
   silex_shell_ui_fini(&comp);
   silex_input_fini(&comp);
   silex_wayland_fini(&comp);
   silex_drm_fini(&comp);
   wl_display_destroy(comp.display);
   return 0;
}
