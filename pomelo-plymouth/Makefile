# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-plymouth — 開機畫面（plymouth 主題）：小柚陪你開機，背景跟登入畫面一樣；
# 另外產生 GRUB 主題（雙系統開機選單、安裝光碟開機選單：左邊小柚、右邊半透明選單）
PREFIX ?= /usr
THEMEDIR = $(PREFIX)/share/plymouth/themes/pomelo
GRUBTHEMEDIR ?= /boot/grub/themes/pomelo
CFLAGS ?= -O2 -pipe -Wall -Wextra
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
# GRUB 用的點陣字型從這個字型檔轉出來（只轉英文字母、拉丁字母、箭頭，檔案很小）
GRUBFONT ?= /usr/share/fonts/opentype/noto/NotoSansCJK-Regular.ttc
GRUBRANGE = 0x20-0x7e,0xa0-0x17f,0x2190-0x2193,0x2026-0x2026

all: assets/.done grub-theme/.done

mkassets: mkassets.c ../pomelo-assistant/robot.c ../pomelo-assistant/robot.h
	$(CC) $(CFLAGS) $(shell pkg-config --cflags cairo) -o $@ mkassets.c ../pomelo-assistant/robot.c $(shell pkg-config --libs cairo) -lm $(LDFLAGS)

assets/.done: mkassets
	rm -rf assets && mkdir assets && ./mkassets assets && touch $@

grub-theme/.done: mkassets grub-theme.txt grub-theme-sb.txt
	rm -rf grub-theme && mkdir grub-theme && ./mkassets --grub grub-theme
	grub-mkfont -n Pomelo -s 22 -r $(GRUBRANGE) -o grub-theme/pomelo-22.pf2 $(GRUBFONT)
	grub-mkfont -n Pomelo -s 16 -r $(GRUBRANGE) -o grub-theme/pomelo-16.pf2 $(GRUBFONT)
	cp grub-theme.txt grub-theme/theme.txt
	cp grub-theme-sb.txt grub-theme/theme-sb.txt
	touch $@

install: all
	install -d $(DESTDIR)$(THEMEDIR) $(DESTDIR)$(GRUBTHEMEDIR)/icons
	install -m644 pomelo.plymouth pomelo.script assets/*.png $(DESTDIR)$(THEMEDIR)/
	install -m644 grub-theme/theme.txt grub-theme/theme-sb.txt grub-theme/*.png grub-theme/*.pf2 $(DESTDIR)$(GRUBTHEMEDIR)/
	install -m644 grub-theme/icons/*.png $(DESTDIR)$(GRUBTHEMEDIR)/icons/
	install -Dm755 06_pomelo_theme $(DESTDIR)/etc/grub.d/06_pomelo_theme

clean:
	rm -rf mkassets assets grub-theme
.PHONY: all install clean
