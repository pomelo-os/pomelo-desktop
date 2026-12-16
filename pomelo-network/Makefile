# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-network — Pomelo 網路
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-network pomelo-network.png

pomelo-network: pomelo-network.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-network.c $(POMELO_LIBS) -lm $(LDFLAGS)

pomelo-network.png: pomelo-network
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-network --icon $@

install: all
	install -Dm755 pomelo-network $(DESTDIR)$(PREFIX)/bin/pomelo-network
	install -Dm644 pomelo-network.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-network.desktop
	install -Dm644 pomelo-network.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-network.png

clean:
	rm -f pomelo-network pomelo-network.png

.PHONY: all install clean
