# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-monitor — Pomelo 活動監視器
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-monitor pomelo-monitor.png

pomelo-monitor: pomelo-monitor.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-monitor.c $(POMELO_LIBS) -lm $(LDFLAGS)

pomelo-monitor.png: pomelo-monitor
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-monitor --icon $@

install: all
	install -Dm755 pomelo-monitor $(DESTDIR)$(PREFIX)/bin/pomelo-monitor
	install -Dm644 pomelo-monitor.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-monitor.desktop
	install -Dm644 pomelo-monitor.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-monitor.png

clean:
	rm -f pomelo-monitor pomelo-monitor.png

.PHONY: all install clean
