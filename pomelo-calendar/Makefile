# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-calendar — Pomelo 行事曆（月／週／日／議程、iCalendar、提醒、CalDAV）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)
DBUS_CFLAGS ?= $(shell pkg-config --cflags dbus-1)
DBUS_LIBS   ?= $(shell pkg-config --libs dbus-1)

CORE = cal.o ics.o store.o lunar.o holiday.o holiday-data.o
APP  = app.o cli.o caldav.o gui.o main.o

all: pomelo-calendar pomelo-calendar.png

cal.o ics.o store.o lunar.o holiday.o holiday-data.o: cal.h
%.o: %.c cal.h app.h
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) $(DBUS_CFLAGS) -c -o $@ $<

pomelo-calendar: $(CORE) $(APP)
	$(CC) $(CFLAGS) -o $@ $(CORE) $(APP) $(POMELO_LIBS) $(DBUS_LIBS) -lm $(LDFLAGS)

pomelo-calendar.png: pomelo-calendar
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-calendar --icon $@

# 單元測試（核心不需要 libpomelo 與顯示器）：make test
test/test-cal: test/test-cal.c $(CORE:.o=.c) cal.h
	$(CC) -g -O1 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -o $@ test/test-cal.c $(CORE:.o=.c) -lm

test: test/test-cal
	TZ=Asia/Taipei test/test-cal test/fixtures $(BIG)

install: all
	install -Dm755 pomelo-calendar $(DESTDIR)$(PREFIX)/bin/pomelo-calendar
	install -Dm644 pomelo-calendar.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-calendar.desktop
	install -Dm644 pomelo-calendar.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-calendar.png

clean:
	rm -f pomelo-calendar pomelo-calendar.png *.o test/test-cal

.PHONY: all install clean test
