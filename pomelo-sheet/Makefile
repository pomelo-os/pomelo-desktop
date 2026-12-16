# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-sheet — Pomelo 試算表（開啟、編輯、存檔 .xlsx／.ods）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)
SHEET_CFLAGS ?= $(shell pkg-config --cflags zlib)
SHEET_LIBS   ?= $(shell pkg-config --libs zlib) -lm

OBJS = zip.o xml.o sheet.o formula.o tools.o xlsx.o ods.o pomelo-sheet.o

all: pomelo-sheet pomelo-sheet.png

%.o: %.c formula_funcs.inc zip.h xml.h sheet.h formula.h tools.h xlsx.h ods.h
	$(CC) $(CFLAGS) $(SHEET_CFLAGS) $(POMELO_CFLAGS) -c -o $@ $<

pomelo-sheet: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(POMELO_LIBS) $(SHEET_LIBS) $(LDFLAGS)

pomelo-sheet.png: pomelo-sheet
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-sheet --icon $@

install: all
	install -Dm755 pomelo-sheet $(DESTDIR)$(PREFIX)/bin/pomelo-sheet
	install -Dm644 pomelo-sheet.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-sheet.desktop
	install -Dm644 pomelo-sheet.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-sheet.png

clean:
	rm -f pomelo-sheet pomelo-sheet.png *.o

.PHONY: all install clean
