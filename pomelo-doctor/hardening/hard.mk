# SPDX-License-Identifier: GPL-3.0-or-later
# hard.mk — 安全強化（pomelo-doctor/hardening/）併入主機醫生的編譯、測試與安裝
# 由 pomelo-doctor/Makefile 在 intr.mk 之後 include。
HARD_SRC = hardening/harden-cli.c   # harden.c 在 CORE 裡（單元測試直接編）
OBJ += $(HARD_SRC:.c=.o)
INC += hardening/gui-harden.h
# 範本資料夾（程式在套用時從這裡讀範本；測試用 POMELO_DOCTOR_HARDEN_SHARE 改）
HARDEN_SHARE ?= $(PREFIX)/share/pomelo/hardening
hardening/harden.o: override CFLAGS += -DHARDEN_SHARE='"$(HARDEN_SHARE)"'
HARD_TEMPLATES = 90-pomelo-hardening.conf 91-pomelo-hardening-extra.conf 00-pomelo-hardening.conf apt-52pomelo-auto-security \
                 dnf5-automatic.conf dnf4-pomelo-automatic.conf dnf4-service-dropin.conf

install: install-hard
test: test-hard
clean: clean-hard

install-hard:
	# 管理員那一份（會寫設定檔，經過 pkexec；固定只做 pomelo-doctor --harden-admin，參數有白名單；polkit 每次都要輸入密碼）
	install -Dm755 hardening/pomelo-doctor-harden-admin $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-harden-admin
	sed -i 's|/usr/bin/pomelo-doctor|$(PREFIX)/bin/pomelo-doctor|' $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-doctor-harden-admin
	install -Dm644 hardening/tw.fedora.pomelo.doctor-harden.policy $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor-harden.policy
	sed -i 's|/usr/libexec/pomelo|$(PREFIX)/libexec/pomelo|' $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.doctor-harden.policy
	# 範本（程式套用第二層項目時讀；套件裡是一般資料檔）
	for f in $(HARD_TEMPLATES); do install -Dm644 hardening/$$f $(DESTDIR)$(HARDEN_SHARE)/$$f; done
	# 第一層：預設就生效的核心網路與檔案保護（/etc 底下的檔案：deb 標 conffile、rpm 標 %config(noreplace)，使用者改過的升級不會被蓋掉；刪掉就還原）
	install -Dm644 hardening/90-pomelo-hardening.conf $(DESTDIR)/etc/sysctl.d/90-pomelo-hardening.conf

# 引擎的單元測試（假根目錄、假指令；不碰真的系統）與命令列測試
hardening/test/test-harden: hardening/test/test-harden.c $(CORE) doctor.h
	$(CC) -g -O1 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -DDR_CORE_TEST -o $@ hardening/test/test-harden.c $(CORE) $(DBUS_CFLAGS) $(DBUS_LIBS) -lm

test-hard: hardening/test/test-harden
	TESTTMP=$${TESTTMP:-/tmp} TZ=Asia/Taipei hardening/test/test-harden hardening/test
	sh hardening/test/harden-cli-test.sh

clean-hard:
	rm -f hardening/*.o hardening/test/test-harden

.PHONY: install-hard test-hard clean-hard
