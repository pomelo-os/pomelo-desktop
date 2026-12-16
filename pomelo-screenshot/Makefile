# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-screenshot — Pomelo 螢幕截圖與螢幕錄影
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-screenshot pomelo-screenshot.png

pomelo-screenshot: pomelo-screenshot.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-screenshot.c $(POMELO_LIBS) -lm $(LDFLAGS)

pomelo-screenshot.png: pomelo-screenshot
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-screenshot --icon $@

install: all
	install -Dm755 pomelo-screenshot $(DESTDIR)$(PREFIX)/bin/pomelo-screenshot
	install -Dm644 pomelo-screenshot.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-screenshot.desktop
	install -Dm644 pomelo-screenshot.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-screenshot.png

clean:
	rm -f pomelo-screenshot pomelo-screenshot.png

.PHONY: all install clean
