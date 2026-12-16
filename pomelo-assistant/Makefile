# SPDX-License-Identifier: GPL-3.0-or-later
# pomelo-assistant — Pomelo 小幫手（本機 AI）
PREFIX ?= /usr/local
CFLAGS ?= -Os -pipe -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation
# 編譯防護（Ubuntu 的 gcc 預設就有，Fedora／Rocky 要自己加）：堆疊保護、PIE、FORTIFY、完整 RELRO
override CFLAGS += -fstack-protector-strong -fstack-clash-protection -D_FORTIFY_SOURCE=3 -fPIE -pie
override LDFLAGS += -Wl,-z,relro,-z,now
POMELO_CFLAGS ?= $(shell pkg-config --cflags pomelo)
POMELO_LIBS   ?= $(shell pkg-config --libs pomelo)

# 裝進知識庫的說明文件（docs/ 裡給使用者看的；Wayland轉移計畫、效能預算、安裝光碟、PDF 設計稿這類開發文件不裝）
KB_DOCS = AI小幫手.md VPN伺服器.md 主機醫生.md 備份.md 入侵檢查與日誌.md 壓縮管理員.md 容器叢集.md 封包分析器.md 小柚瀏覽器效能比較.md \
          登入管理員.md 網路探索.md 螢幕保護程式.md 行事曆.md 輸入法.md 鑰匙圈.md 防火牆.md 顯卡監視.md 使用手冊.md.in

# 文件、試算表、簡報（doctools.c）：直接編進小柚文書、小柚試算表、小柚簡報的讀寫程式（docx／odt、xlsx／ods、pptx／odp 與公式引擎、設計主題），
# 不重寫格式處理；三個格式族各一個編譯單元（型別名稱會互相衝突），zip.c、xml.c 三邊一樣，只編一份。
.DEFAULT_GOAL := all
vpath %.c ../pomelo-writer ../pomelo-sheet ../pomelo-slides
DOCOBJ = $(addprefix docobj/,docfmt-writer.o docfmt-sheet.o docfmt-slides.o zip.o xml.o doc.o docx.o odt.o sheet.o formula.o xlsx.o ods.o slide.o pptx.o odp.o design.o)
ZLIB_CFLAGS ?= $(shell pkg-config --cflags zlib 2>/dev/null)
ZLIB_LIBS   ?= $(shell pkg-config --libs zlib 2>/dev/null || echo -lz)

docobj/%.o: %.c
	@mkdir -p docobj
	$(CC) $(CFLAGS) $(ZLIB_CFLAGS) $(POMELO_CFLAGS) -c -o $@ $<
$(DOCOBJ): docfmt.h docfmt-util.h Makefile

all: pomelo-assistant pomelo-assistant.png

pomelo-assistant: $(DOCOBJ) quick-lex.c quick-lex-data.h kb-xlate.c doctools.c ctl.c quick-doc.c quick-compose.c quick-ctl.c pomelo-assistant.c pet.c quick.c kb.c online.c online-chat.c online-ui.c tools2.c hostdoc.c avscan.c robot.c robot.h sound.c sound.h listen.c listen.h zh.c zh.h zh-data.c english.c english.h english-data.c english-data.h mascot-data.c mascot-girl-data.c mascot-woman-data.c mascot-woman-sit-data.c mascot-woman-sleep-data.c mascot-girl-sleep-data.c mascot-walk-girl-data.c mascot-sitdown-girl-data.c mascot-sleepdown-girl-data.c
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -O2 -c -o robot.o robot.c   # 桌面上的小柚每秒畫 20 格：繪製器用 -O2（比 -Os 快約兩成）
	$(CC) $(CFLAGS) $(POMELO_CFLAGS) -o $@ pomelo-assistant.c robot.o mascot-data.c mascot-girl-data.c mascot-woman-data.c mascot-woman-sit-data.c mascot-woman-sleep-data.c mascot-girl-sleep-data.c mascot-walk-girl-data.c mascot-sitdown-girl-data.c mascot-sleepdown-girl-data.c sound.c listen.c zh.c zh-data.c english.c english-data.c $(DOCOBJ) $(POMELO_LIBS) $(ZLIB_LIBS) -lXext -lpthread -lm $(LDFLAGS)

pomelo-assistant.png: pomelo-assistant
	LD_LIBRARY_PATH="$(LD_LIBRARY_PATH)" ./pomelo-assistant --icon $@

install: all
	install -Dm755 pomelo-assistant $(DESTDIR)$(PREFIX)/bin/pomelo-assistant
	install -Dm644 pomelo-assistant.desktop $(DESTDIR)$(PREFIX)/share/applications/pomelo-assistant.desktop
	install -Dm644 pomelo-assistant.png $(DESTDIR)$(PREFIX)/share/icons/hicolor/256x256/apps/pomelo-assistant.png
	# 知識庫（小柚回答 Pomelo 本身的問題時查的說明文件，見 kb.c）：給使用者看的說明文件＋常見問題；開發文件不裝
	install -d $(DESTDIR)$(PREFIX)/share/pomelo/assistant-kb
	install -m644 kb/faq.md $(DESTDIR)$(PREFIX)/share/pomelo/assistant-kb/faq.md
	for f in $(KB_DOCS); do [ -f ../docs/$$f ] && install -m644 ../docs/$$f $(DESTDIR)$(PREFIX)/share/pomelo/assistant-kb/ || true; done
	for f in README.md CHANGELOG.txt; do [ -f ../$$f ] && install -m644 ../$$f $(DESTDIR)$(PREFIX)/share/pomelo/assistant-kb/ || true; done

clean:
	rm -rf docobj
	rm -f pomelo-assistant robot.o pomelo-assistant.png

.PHONY: all install clean

# 簡轉繁與讀音的資料表（OpenCC、Unihan 的資料放在某個資料夾，見 gen-zh.py）
# python3 gen-zh.py 資料夾 > zh-data.c

# 背單字的單字庫（從 ECDICT 篩選，固定版本＋SHA256，見 gen-words.py）
# python3 gen-words.py > english-data.c

# 快速通道的測試句：每句比對「預期走快速通道或交給模型」，不會真的執行
# 快速通道測試：逐句比對 quick-cases.tsv（只判斷意圖與指令字串，不執行任何動作）；要先設 LD_LIBRARY_PATH 指到 libpomelo
quick-test: pomelo-assistant
	@sh ./qtest.sh

.PHONY: quick-test

# 線上大腦的端對端測試：本機的假服務（fake-online.py），不連任何真正的服務、不需要真的金鑰
online-test: pomelo-assistant
	@sh ./otest.sh

.PHONY: online-test

# 主機醫生「處理」（hostdoc.c）的測試：假根目錄、假家目錄，不碰真正的系統（見 htest.sh）
doc-test: pomelo-assistant
	@sh ./dtest.sh

.PHONY: doc-test

host-test: pomelo-assistant
	@sh ./htest.sh

.PHONY: host-test

# 小柚病毒掃描、隔離、排程（avscan.c）的測試：假 clamscan、EICAR 測試字串、假 HOME、假的 systemd 單元資料夾（要先編好 pomelo-doctor，見 avtest.sh）
av-test: pomelo-assistant
	@sh ./avtest.sh

.PHONY: av-test

# 查詢與處理（ctl.c：防火牆、備份、VPN、容器、虛擬機器、外接裝置、系統更新、登入失敗統計）的測試：
# 假的 PATH（假的 pomelo-firewall 資料夾、假的 pkexec、udisksctl…）、假的家目錄，不改真正的系統（見 ctltest.sh）
ctl-test: pomelo-assistant
	@sh ./ctltest.sh

.PHONY: ctl-test

# 快速通道各語言的說法表（quick-lex/*.tsv → quick-lex-data.h，產生的檔案一起放進原始碼）
quick-lex-data.h: $(wildcard quick-lex/*.tsv) gen-lex.py
	@python3 gen-lex.py > $@.new && mv $@.new $@ || { rm -f $@.new; echo "沒有 python3：用現成的 quick-lex-data.h"; touch $@; }
