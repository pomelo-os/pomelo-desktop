# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-power — Pomelo 電源管理
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

pomelo-power: pomelo-power.c ../pomelo-screensaver/saver-idle.h
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -I../pomelo-screensaver $$(pkg-config --cflags dbus-1) -o $@ pomelo-power.c $(POMELO_LIBS) $$(pkg-config --libs dbus-1) -lm $(LDFLAGS)

install: pomelo-power
	install -Dm755 pomelo-power $(DESTDIR)$(PREFIX)/bin/pomelo-power

clean:
	rm -f pomelo-power

.PHONY: install clean
