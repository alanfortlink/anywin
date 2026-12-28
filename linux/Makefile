PKGS = gtk4 gtk4-wayland libavcodec libavutil libva libdrm libpulse opus zlib libqrencode
CFLAGS = -O2 -g -Wall -Wextra $(shell pkg-config --cflags $(PKGS))
LDLIBS = $(shell pkg-config --libs $(PKGS)) -lm -pthread
PREFIX = $(HOME)/.local
OBJ = build/main.o build/launcher.o build/computer.o build/decode.o build/sound.o build/link.o

build/anywin: $(OBJ)
	$(CC) -o $@ $(OBJ) $(LDLIBS)
build/%.o: %.c app.h link.h sound.h decode.h
	@mkdir -p build
	$(CC) $(CFLAGS) -c -o $@ $<
install: build/anywin
	install -Dm755 build/anywin -t $(PREFIX)/bin
	install -Dm644 anywin.desktop -t $(PREFIX)/share/applications
	install -Dm644 anywin.png -t $(PREFIX)/share/icons/hicolor/512x512/apps
.PHONY: install
