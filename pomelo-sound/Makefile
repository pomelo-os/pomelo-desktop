# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-sound — Pomelo 音效
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-sound pomelo-sound.png

pomelo-sound: pomelo-sound.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-sound.c $(POMELO_LIBS) -lm $(LDFLAGS)

pomelo-sound.png: pomelo-sound
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-sound --icon $@

install: all
	install -Dm755 pomelo-sound $(DESTDIR)$(PREFIX)/bin/pomelo-sound
	install -Dm644 pomelo-sound.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-sound.desktop
	install -Dm644 pomelo-sound.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-sound.png

clean:
	rm -f pomelo-sound pomelo-sound.png

.PHONY: all install clean
