# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-panel — Pomelo 選單列與 Dock
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

DBUS_CFLAGS ?= $(shell pkg-config --cflags dbus-1)
DBUS_LIBS   ?= $(shell pkg-config --libs dbus-1)

pomelo-panel: pomelo-panel.c panel-wl.c sni.c sni.h panel-config.h
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) $(DBUS_CFLAGS) -o $@ pomelo-panel.c sni.c $(POMELO_LIBS) $(DBUS_LIBS) -lm $(LDFLAGS)

install: pomelo-panel
	install -Dm755 pomelo-panel $(DESTDIR)$(PREFIX)/bin/pomelo-panel

clean:
	rm -f pomelo-panel

.PHONY: install clean
