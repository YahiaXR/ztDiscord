ARCH ?= aarch64
SYSROOT ?= /tmp/x662-sysroot
PREFIX ?= /usr/local
DEPLOY_HOST ?= root@172.16.42.1

ifeq ($(ARCH),aarch64)
CC = aarch64-linux-gnu-gcc
PKG_CONFIG = PKG_CONFIG_LIBDIR=$(SYSROOT)/usr/lib/pkgconfig:$(SYSROOT)/usr/share/pkgconfig PKG_CONFIG_SYSROOT_DIR=$(SYSROOT) pkg-config
SYSROOT_FLAGS = --sysroot=$(SYSROOT)
WP = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
else
CC ?= cc
PKG_CONFIG = pkg-config
SYSROOT_FLAGS =
WP = $(shell $(PKG_CONFIG) --variable=pkgdatadir wayland-protocols)
endif

CFLAGS ?= -O3 -flto -funwind-tables
WARN = -std=c11 -Wall -Wno-unused-parameter

XDG_XML = $(WP)/stable/xdg-shell/xdg-shell.xml
VP_XML = $(WP)/stable/viewporter/viewporter.xml
TI_XML = $(WP)/unstable/text-input/text-input-unstable-v3.xml

PKGS = xkbcommon wayland-client wayland-egl egl glesv2 cairo pangocairo pangoft2 freetype2 harfbuzz fontconfig libpng libjpeg libcurl json-c sqlite3 openssl zlib libqrencode dbus-1 libwebp libwebpdemux libavcodec libavformat libavutil libswscale libswresample libpipewire-0.3 opus ogg

PROTO_HEADERS = \
	core/xdg-shell-client-protocol.h \
	core/viewporter-client-protocol.h \
	core/text-input-unstable-v3-client-protocol.h

PROTO_SRCS = \
	core/xdg-shell-protocol.c \
	core/viewporter-protocol.c \
	core/text-input-unstable-v3-protocol.c

CORE_SRCS = \
	core/zrnmetrocore.c \
	core/zrnmetrogpu.c \
	$(PROTO_SRCS) \
	retro/dotmatrix.c \
	retro/dm-chrome.c \
	retro/dm-wrap.c

APP_SRCS = \
	src/main.c \
	src/perf.c \
	src/gpu_batch.c \
	src/gpu_text.c \
	src/async_snap.c \
	src/platform.c \
	src/store.c \
	src/media.c \
	src/auth_qr.c \
	src/rest.c \
	src/gateway.c \
	src/ui_login.c \
	src/ui_pivot.c \
	src/ui_chat.c \
	src/ui_boards.c \
	src/ui_media.c \
	src/audio_msg.c

DM_WRAP_LDFLAGS = -Wl,--wrap=cairo_fill,--wrap=cairo_fill_preserve,--wrap=cairo_stroke,--wrap=cairo_stroke_preserve,--wrap=cairo_paint

PKG_CFLAGS := $(shell $(PKG_CONFIG) --cflags $(PKGS))
PKG_LIBS := $(shell $(PKG_CONFIG) --libs $(PKGS))

ifneq ($(wildcard $(SYSROOT)/usr/local/lib/librlottie.a),)
RLOTTIE_CFLAGS = -DHAVE_RLOTTIE=1 -I$(SYSROOT)/usr/local/include
RLOTTIE_LIBS = $(SYSROOT)/usr/local/lib/librlottie.a -lstdc++
else
RLOTTIE_CFLAGS =
RLOTTIE_LIBS =
endif

all: ztdiscord

core/xdg-shell-client-protocol.h:
	wayland-scanner client-header $(XDG_XML) $@

core/xdg-shell-protocol.c:
	wayland-scanner private-code $(XDG_XML) $@

core/viewporter-client-protocol.h:
	wayland-scanner client-header $(VP_XML) $@

core/viewporter-protocol.c:
	wayland-scanner private-code $(VP_XML) $@

core/text-input-unstable-v3-client-protocol.h:
	wayland-scanner client-header $(TI_XML) $@

core/text-input-unstable-v3-protocol.c:
	wayland-scanner private-code $(TI_XML) $@

ztdiscord: $(APP_SRCS) src/ztdiscord.h src/gpu_batch.h src/gpu_text.h src/async_snap.h core/zrnmetrocore.h core/ztlivetile.h $(PROTO_HEADERS) $(CORE_SRCS)
	$(CC) $(SYSROOT_FLAGS) $(CFLAGS) $(WARN) -Icore -Isrc $(PKG_CFLAGS) $(RLOTTIE_CFLAGS) \
		-o $@ $(APP_SRCS) $(CORE_SRCS) $(DM_WRAP_LDFLAGS) -rdynamic $(PKG_LIBS) $(RLOTTIE_LIBS) -lm -lpthread

deploy: ztdiscord
	scp ztdiscord $(DEPLOY_HOST):$(PREFIX)/bin/ztdiscord.new && \
	ssh $(DEPLOY_HOST) 'mv $(PREFIX)/bin/ztdiscord.new $(PREFIX)/bin/ztdiscord && chmod 755 $(PREFIX)/bin/ztdiscord'

clean:
	rm -f ztdiscord $(PROTO_HEADERS) $(PROTO_SRCS)

.PHONY: all deploy clean
