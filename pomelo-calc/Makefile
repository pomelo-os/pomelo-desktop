# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-calc — Pomelo 計算機
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-calc pomelo-calc.png

pomelo-calc: pomelo-calc.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-calc.c $(POMELO_LIBS) -lm $(LDFLAGS)

pomelo-calc.png: pomelo-calc
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-calc --icon $@

install: all
	install -Dm755 pomelo-calc $(DESTDIR)$(PREFIX)/bin/pomelo-calc
	install -Dm644 pomelo-calc.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-calc.desktop
	install -Dm644 pomelo-calc.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-calc.png

clean:
	rm -f pomelo-calc pomelo-calc.png

.PHONY: all install clean
