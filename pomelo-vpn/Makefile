# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-vpn — Pomelo VPN 伺服器精靈（OpenVPN 伺服器與 Tailscale）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)
LIBEXECDIR = $(PREFIX)/libexec/pomelo
LIBEXEC_DEF = -DLIBEXEC_DEFAULT='"$(LIBEXECDIR)"' -DLIBEXEC='"$(LIBEXECDIR)"'

# 核心：不需要 libpomelo 與顯示器（命令列、輔助程式、單元測試共用）
CORE = util.c gen.c parse.c state.c cli.c
HDR  = vpn.h
GUIH = gui-kit.h gui-pages.h gui-wiz.h gui-ts.h gui-ts2.h gui-install.h
DBG  = -g -O1 -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation

all: pomelo-vpn pomelo-vpn-admin pomelo-vpn-status pomelo-vpn.png

pomelo-vpn: $(CORE) gui.c main.c $(HDR) $(GUIH)
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) $(LIBEXEC_DEF) -DVP_USE_PM_TR -D'_(s)=pm_tr(s)' -o $@ $(CORE) gui.c main.c $(POMELO_LIBS) -lm $(LDFLAGS)

# 特權輔助程式：只接受固定的子命令，不連 libpomelo
pomelo-vpn-admin: admin.c admin-main.c util.c gen.c parse.c state.c cli.c $(HDR)
	$(CC) $(CFLAGS) $(LIBEXEC_DEF) -o $@ admin.c admin-main.c util.c gen.c parse.c state.c cli.c $(LDFLAGS)

# 唯讀的小程式：只把 OpenVPN 狀態檔印出來（polkit 對本機登入的使用者免密碼）
pomelo-vpn-status: status-main.c $(HDR)
	$(CC) $(CFLAGS) -o $@ status-main.c $(LDFLAGS)

pomelo-vpn.png: pomelo-vpn
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-vpn --icon $@

# 沒有圖形介面的版本與測試
test/pvpn: $(CORE) main.c $(HDR)
	$(CC) $(DBG) -DVP_NO_GUI $(LIBEXEC_DEF) -o $@ $(CORE) main.c
test/pvpn-admin-test: admin.c admin-main.c util.c gen.c parse.c state.c cli.c $(HDR)
	$(CC) $(DBG) -DVPN_TEST_HOOKS $(LIBEXEC_DEF) -o $@ admin.c admin-main.c util.c gen.c parse.c state.c cli.c
test/test-vpn: test/test-vpn.c $(CORE) $(HDR)
	$(CC) $(DBG) $(LIBEXEC_DEF) -o $@ test/test-vpn.c util.c gen.c parse.c state.c cli.c
test: test/test-vpn test/pvpn pomelo-vpn-admin
	test/test-vpn

install: all
	install -Dm755 pomelo-vpn $(DESTDIR)$(PREFIX)/bin/pomelo-vpn
	install -Dm644 pomelo-vpn.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-vpn.desktop
	install -Dm644 pomelo-vpn.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-vpn.png
	install -Dm755 pomelo-vpn-admin $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-vpn-admin
	install -Dm755 pomelo-vpn-status $(DESTDIR)$(PREFIX)/libexec/pomelo/pomelo-vpn-status
	install -Dm644 tw.fedora.pomelo.vpn.policy $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.vpn.policy
	sed -i 's|/usr/libexec/pomelo|$(PREFIX)/libexec/pomelo|' $(DESTDIR)$(PREFIX)/share/polkit-1/actions/tw.fedora.pomelo.vpn.policy

clean:
	rm -f pomelo-vpn pomelo-vpn-admin pomelo-vpn-status pomelo-vpn.png *.o test/pvpn test/test-vpn test/pvpn-admin-test

.PHONY: all clean test install
