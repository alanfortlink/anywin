PKGS = wlroots-0.20 wayland-server xkbcommon libavcodec libavutil libdrm pixman-1 zlib xcb xcb-ewmh xcb-icccm libpulse opus
PROTO = $(shell pkg-config --variable=pkgdatadir wayland-protocols)
CFLAGS = -O2 -g -Wall -Wextra -DWLR_USE_UNSTABLE -Ibuild -I$(SHARED) $(shell pkg-config --cflags $(PKGS))
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lm -pthread
SHARED = ../shared
GEN = build/xdg-shell-protocol.h build/cursor-shape-v1-protocol.h
BIN = $(HOME)/.local/bin
LIB = $(HOME)/.local/lib/anywin

build/anywin-server: main.c enc.c audio.c enc.h audio.h $(SHARED)/net.c $(SHARED)/net.h $(GEN)
	$(CC) $(CFLAGS) -o $@ main.c enc.c audio.c $(SHARED)/net.c $(LDLIBS)
build/xdg-shell-protocol.h:
	@mkdir -p build
	wayland-scanner server-header $(PROTO)/stable/xdg-shell/xdg-shell.xml $@
build/cursor-shape-v1-protocol.h:
	@mkdir -p build
	wayland-scanner server-header $(PROTO)/staging/cursor-shape/cursor-shape-v1.xml $@

SCREEN_PKGS = wayland-client gbm libdrm
build/anywin-screen: screen.c screen-protocols.sh protocols/virtual-input.xml
	sh screen-protocols.sh
	$(CC) -O2 -g -Wall -Wextra -std=gnu17 -Ibuild/screen $(shell pkg-config --cflags $(SCREEN_PKGS)) \
		-o $@ screen.c build/screen/*.c $(shell pkg-config --libs $(SCREEN_PKGS))

install: build/anywin-server build/anywin-screen
	install -Dm755 build/anywin-server build/anywin-screen anywin-apps anywin-pair -t $(BIN)
	install -Dm755 shims/* -t $(LIB)/shims
	install -Dm644 anywin.service $(HOME)/.config/systemd/user/anywin.service
	systemctl --user daemon-reload
.PHONY: install
