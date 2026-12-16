# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-doctor — 主機醫生（體檢歷史與趨勢、為什麼變慢、安全總覽）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)
DBUS_CFLAGS ?= $(shell pkg-config --cflags dbus-1)
DBUS_LIBS   ?= $(shell pkg-config --libs dbus-1)

# 核心：不需要顯示器，單元測試直接編
CORE = store.c trend.c events.c util.c logparse.c sec.c snap.c rules.c sample.c hardening/harden.c
SHELL_SRC = chart.c conf.c checkrun.c fix.c secmerge.c report.c gui.c cli.c virus-cli.c main.c backup.c
SRC = $(CORE) $(SHELL_SRC)
OBJ = $(SRC:.c=.o)
INC = gui-fix.h gui-pages.h gui-diag.h gui-sec.h gui-check.h gui-report.h virus.h sbompage.h backup-card.h backup.h
include intrusion/intr.mk   # 入侵檢查／日誌／時間線／處置（OBJ、INC、install、test、clean 都在裡面追加）
include hardening/hard.mk   # 安全強化（偵測、套用、備份、還原；hardening/ 的範本與管理員輔助程式）

all: pomelo-doctor pomelo-doctor.png

%.o: %.c doctor.h ui.h gui.h
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) $(DBUS_CFLAGS) -c -o $@ $<
gui.o: $(INC)

pomelo-doctor: $(OBJ)
	$(CC) $(CFLAGS) -o $@ $(OBJ) $(POMELO_LIBS) $(DBUS_LIBS) -lm -lpthread $(LDFLAGS)

pomelo-doctor.png: pomelo-doctor
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-doctor --icon $@

# 單元測試（核心不需要 libpomelo 與顯示器）：make test
test/test-doctor: test/test-doctor.c $(CORE) doctor.h
	$(CC) -g -O1 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -DDR_CORE_TEST -o $@ test/test-doctor.c $(CORE) $(DBUS_CFLAGS) $(DBUS_LIBS) -lm

test: test/test-doctor
	TESTTMP=$${TESTTMP:-/tmp} TZ=Asia/Taipei test/test-doctor test/fixtures

install: all
	install -Dm755 pomelo-doctor $(DESTDIR)$(PREFIX)/bin/pomelo-doctor
	install -Dm644 pomelo-doctor.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-doctor.desktop
	install -Dm644 pomelo-doctor.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-doctor.png
	# 安全總覽的管理員那一份（只讀，經過 pkexec）
	install -Dm755 pomelo-doctor-admin $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-admin
	sed -i 's|/usr/bin/pomelo-doctor|$(PREFIX)/bin/pomelo-doctor|' $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-admin
	install -Dm644 tw.fedora.pomelo.doctor.policy $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor.policy
	sed -i 's|/usr/libexec/pomelo|$(PREFIX)/libexec/pomelo|' $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor.policy
	# systemd 使用者定時器（預設啟用：timers.target.wants 裡放連結，使用者不用自己 enable）
	for u in sample check; do \
		install -Dm644 systemd/pomelo-doctor-$$u.service $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-$$u.service; \
		install -Dm644 systemd/pomelo-doctor-$$u.timer $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-$$u.timer; \
		sed -i 's|/usr/bin/pomelo-doctor|$(PREFIX)/bin/pomelo-doctor|' $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-$$u.service; \
		mkdir -p $(DESTDIR)$(PREFIX)/lib/systemd/user/timers.target.wants; \
		ln -sf ../pomelo-doctor-$$u.timer $(DESTDIR)$(PREFIX)/lib/systemd/user/timers.target.wants/pomelo-doctor-$$u.timer; \
	done

clean:
	rm -f pomelo-doctor pomelo-doctor.png *.o test/test-doctor

.PHONY: all clean test install
