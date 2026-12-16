# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-cluster — Pomelo 容器叢集（k3s 的部署與管理）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

all: pomelo-cluster pomelo-cluster.png

pomelo-cluster: pomelo-cluster.c json.c ssh.c probe.c advise.c deploy.c kube.c services.c ops.c access.c overview.c topology.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-cluster.c $(POMELO_LIBS) -lm -lpthread $(LDFLAGS)

pomelo-cluster.png: pomelo-cluster
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-cluster --icon $@

install: all
	install -Dm755 pomelo-cluster $(DESTDIR)$(PREFIX)/bin/pomelo-cluster
	install -Dm644 pomelo-cluster.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-cluster.desktop
	install -Dm644 pomelo-cluster.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-cluster.png
	# 背景監看（使用者自己在「維運」頁開關：systemctl --user enable --now pomelo-cluster-watch.timer）
	install -d $(DESTDIR)$(PREFIX)/lib/systemd/user
	sed 's|@BINDIR@|$(PREFIX)/bin|' pomelo-cluster-watch.service.in > $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-cluster-watch.service
	install -Dm644 pomelo-cluster-watch.timer $(DESTDIR)$(PREFIX)/lib/systemd/user/pomelo-cluster-watch.timer

clean:
	rm -f pomelo-cluster pomelo-cluster.png

.PHONY: all install clean
