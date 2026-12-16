# SPDX-License-Identifier: GPL-3.0-or-later
# intr.mk — 入侵檢查／日誌／時間線／處置（pomelo-doctor/intrusion/）併入主機醫生的編譯、測試與安裝
# 由 pomelo-doctor/Makefile 在 INC 定義之後、all 規則之前 include（補丁 01-build.patch 只加那一行）。
INTR_SRC = intrusion/intr-util.c intrusion/intr-data.c intrusion/intr-persist.c intrusion/intr-procs.c intrusion/intr-kmod.c intrusion/intr-fs.c \
           intrusion/intr-integrity.c intrusion/intrusion.c intrusion/intr-admin.c intrusion/utmp.c intrusion/logclass.c intrusion/logview.c \
           intrusion/logcli.c intrusion/timeline.c intrusion/crosstool.c intrusion/evidence.c intrusion/intr-cli.c
OBJ += $(INTR_SRC:.c=.o)
INC += intrusion/gui-intr.h intrusion/gui-logs.h intrusion/gui-resp.h intrusion/intr.h
.DEFAULT_GOAL := all

install: install-intr
test: test-intr
clean: clean-intr

install-intr:
	# 管理員那一份（只讀，經過 pkexec；固定只做 pomelo-doctor --intr-admin，操作有白名單）
	install -Dm755 intrusion/pomelo-doctor-intr-admin $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-intr-admin
	sed -i 's|/usr/bin/pomelo-doctor|$(PREFIX)/bin/pomelo-doctor|' $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-intr-admin
	install -Dm644 intrusion/tw.fedora.pomelo.doctor-intr.policy $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor-intr.policy
	sed -i 's|/usr/libexec/pomelo|$(PREFIX)/libexec/pomelo|' $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor-intr.policy
	# 每週一次的輕量入侵檢查（systemd 使用者定時器，預設啟用；沒有常駐行程，時間到才執行，跑完就結束）
	install -Dm644 intrusion/systemd/pomelo-doctor-intrusion.service $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-intrusion.service
	install -Dm644 intrusion/systemd/pomelo-doctor-intrusion.timer $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-intrusion.timer
	sed -i 's|/usr/bin/pomelo-doctor|$(PREFIX)/bin/pomelo-doctor|' $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-doctor-intrusion.service
	mkdir -p $(DESTDIR)$(PREFIX)/lib/systemd/user/timers.target.wants
	ln -sf ../pomelo-doctor-intrusion.timer $(DESTDIR)$(PREFIX)/lib/systemd/user/timers.target.wants/pomelo-doctor-intrusion.timer

test-intr:
	$(MAKE) -C intrusion test

clean-intr:
	rm -f intrusion/*.o intrusion/test/pomelo-intr-tool intrusion/test/test-intr

.PHONY: install-intr test-intr clean-intr
