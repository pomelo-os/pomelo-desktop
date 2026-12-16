# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-slides — Pomelo 簡報（開啟、編輯、存檔 .pptx／.odp）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)
SLIDES_CFLAGS ?= $(shell pkg-config --cflags zlib cairo)
SLIDES_LIBS   ?= $(shell pkg-config --libs zlib) -lm

OBJS = zip.o xml.o slide.o design.o pptx.o odp.o pomelo-slides.o

all: pomelo-slides pomelo-slides.png

%.o: %.c zip.h xml.h slide.h design.h pptx.h odp.h
	$(CC) $(CFLAGS) $(SLIDES_CFLAGS) $(POMELO_CFLAGS) -c -o $@ $<

pomelo-slides: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) $(POMELO_LIBS) $(SLIDES_LIBS) $(LDFLAGS)

pomelo-slides.png: pomelo-slides
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-slides --icon $@

install: all
	install -Dm755 pomelo-slides $(DESTDIR)$(PREFIX)/bin/pomelo-slides
	install -Dm644 pomelo-slides.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-slides.desktop
	install -Dm644 pomelo-slides.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-slides.png

clean:
	rm -f pomelo-slides pomelo-slides.png *.o

.PHONY: all install clean
