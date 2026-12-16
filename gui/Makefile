CC       := aarch64-linux-gnu-gcc
SCANNER  := wayland-scanner
PKGCFG   := PKG_CONFIG_PATH=/usr/lib/aarch64-linux-gnu/pkgconfig pkg-config

PROTO_DIR := /usr/share/wayland-protocols
GEN_DIR   := protocols

CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11 \
          -Icompositor -Iclients -Icommon -I$(GEN_DIR) \
          $(shell $(PKGCFG) --cflags wayland-server libdrm gbm egl glesv2 libinput libudev xkbcommon)

LDFLAGS := $(shell $(PKGCFG) --libs wayland-server libdrm gbm egl glesv2 libinput libudev xkbcommon) -lm -lpthread -ldl

CLIENT_CFLAGS := -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11 \
                 -I$(GEN_DIR) -Iclients -Icommon \
                 $(shell $(PKGCFG) --cflags wayland-client wayland-egl egl glesv2 xkbcommon)

CLIENT_LDFLAGS := $(shell $(PKGCFG) --libs wayland-client wayland-egl egl glesv2 xkbcommon) -lm -lutil

PROTO_HDRS := $(GEN_DIR)/xdg-shell-server-protocol.h \
              $(GEN_DIR)/xdg-shell-client-protocol.h \
              $(GEN_DIR)/linux-dmabuf-unstable-v1-server-protocol.h

PROTO_SRCS := $(GEN_DIR)/xdg-shell-protocol.c \
              $(GEN_DIR)/linux-dmabuf-unstable-v1-protocol.c

COMP_SRCS := compositor/main.c \
             compositor/drm_backend.c \
             compositor/gl_renderer.c \
             compositor/wayland_server.c \
             compositor/input_backend.c \
             compositor/shell_ui.c \
             compositor/lock_screen.c \
             $(PROTO_SRCS)

.PHONY: all clean

all: build/silex-comp build/gles3-client build/silex-term build/silex-kbd build/silex-charger

$(GEN_DIR):
	mkdir -p $(GEN_DIR)

build:
	mkdir -p build

$(GEN_DIR)/xdg-shell-server-protocol.h: | $(GEN_DIR)
	$(SCANNER) server-header $(PROTO_DIR)/stable/xdg-shell/xdg-shell.xml $@

$(GEN_DIR)/xdg-shell-client-protocol.h: | $(GEN_DIR)
	$(SCANNER) client-header $(PROTO_DIR)/stable/xdg-shell/xdg-shell.xml $@

$(GEN_DIR)/xdg-shell-protocol.c: | $(GEN_DIR)
	$(SCANNER) private-code $(PROTO_DIR)/stable/xdg-shell/xdg-shell.xml $@

$(GEN_DIR)/linux-dmabuf-unstable-v1-server-protocol.h: | $(GEN_DIR)
	$(SCANNER) server-header $(PROTO_DIR)/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml $@

$(GEN_DIR)/linux-dmabuf-unstable-v1-protocol.c: | $(GEN_DIR)
	$(SCANNER) private-code $(PROTO_DIR)/unstable/linux-dmabuf/linux-dmabuf-unstable-v1.xml $@

build/silex-comp: $(PROTO_HDRS) $(COMP_SRCS) compositor/silex.h common/m3_theme.h clients/font_ios_ui.h clients/icons_ios.h | build
	$(CC) $(CFLAGS) $(COMP_SRCS) -o $@ $(LDFLAGS)

build/gles3-client: $(PROTO_HDRS) tests/gles3_client.c $(GEN_DIR)/xdg-shell-protocol.c | build
	$(CC) $(CLIENT_CFLAGS) tests/gles3_client.c $(GEN_DIR)/xdg-shell-protocol.c -o $@ $(CLIENT_LDFLAGS)

build/silex-term: $(PROTO_HDRS) clients/silex_term.c common/m3_theme.h clients/font_term_mono.h clients/font_ios_ui.h clients/icons_ios.h $(GEN_DIR)/xdg-shell-protocol.c | build
	$(CC) $(CLIENT_CFLAGS) clients/silex_term.c $(GEN_DIR)/xdg-shell-protocol.c -o $@ $(CLIENT_LDFLAGS)

build/silex-kbd: $(PROTO_HDRS) clients/silex_kbd.c common/m3_theme.h clients/font_ios_ui.h clients/icons_ios.h $(GEN_DIR)/xdg-shell-protocol.c | build
	$(CC) $(CLIENT_CFLAGS) clients/silex_kbd.c $(GEN_DIR)/xdg-shell-protocol.c -o $@ $(CLIENT_LDFLAGS)

build/silex-charger: clients/silex_charger.c clients/font_ios_ui.h clients/font_clock_hd.h | build
	$(CC) -O2 -Wall -Wextra -Wno-unused-parameter -std=gnu11 -Iclients $(shell $(PKGCFG) --cflags libdrm) clients/silex_charger.c -o $@ $(shell $(PKGCFG) --libs libdrm) -lm

clean:
	rm -rf build $(GEN_DIR)
