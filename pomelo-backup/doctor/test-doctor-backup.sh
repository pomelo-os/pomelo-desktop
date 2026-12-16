#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# test-doctor-backup.sh — 主機醫生的備份檢查（綠橘紅灰四種情境＋「標為正常」與到期）。全在假的家目錄與假的根目錄裡。
# 用法：PBK=…/pbk DOCTOR=…/pomelo-doctor T=資料夾 bash test-doctor-backup.sh
PBK=${PBK:?}; DOCTOR=${DOCTOR:?}; T=${T:?}
HERE=$(cd "$(dirname "$0")/.." && pwd)
PASS=0; FAIL=0
ok() { PASS=$((PASS+1)); }; bad() { FAIL=$((FAIL+1)); echo "FAIL: $*"; }
t() { if eval "$1"; then ok; else bad "$2  [$1]"; fi; }
rm -rf "$T"; mkdir -p "$T/bin"; ln -s "$PBK" "$T/bin/pomelo-backup"
scen() {   # scen 名稱 情境 [NOW 偏移]
	FX=$T/fx-$1 PBK=$PBK SCENARIO=$2 bash $HERE/test/make-fixture.sh >/dev/null 2>&1
	export HOME=$T/fx-$1/home XDG_CONFIG_HOME=$T/fx-$1/home/.config XDG_STATE_HOME=$T/fx-$1/home/.local/state XDG_CACHE_HOME=$T/fx-$1/home/.cache XDG_DATA_HOME=$T/fx-$1/home/.local/share
	export POMELO_BACKUP_NO_SYSTEMD=1 POMELO_BACKUP_ROOT=$T/fx-$1/fakeroot PATH=$T/fx-$1/bin:$T/bin:/usr/bin:/bin POMELO_BACKUP_NOW=$((1795000000 + ${3:-0})) TZ=Asia/Taipei POMELO_BACKUP_TEST_SEPARATE=$T/fx-$1/fakeroot/media:$T/fx-$1/ext
}
chk() { "$DOCTOR" --check stability --json 2>/dev/null; }
echo "== 紅：沒有偵測到任何備份"
scen red red
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"bad\" and \"沒有偵測到任何備份\" in b[\"title\"] and \"3-2-1\" in b[\"advice\"]"' "紅色：沒有備份，建議含 3-2-1，按鈕是設定備份 ($J)"
echo "== 綠：最近有備份"
scen green green
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"ok\" and \"最後一次是\" in b[\"title\"]"' "綠色：有備份"
echo "== 橘：已超過 9 天"
scen orange green $((9*86400))
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"warn\" and \"天沒有備份\" in b[\"title\"]"' "橘色：N 天沒有備份"
echo "== 灰：偵測到 Bacula 設定但無法判斷"
scen gray red
mkdir -p "$POMELO_BACKUP_ROOT/etc/bacula"; echo x > "$POMELO_BACKUP_ROOT/etc/bacula/bacula-fd.conf"
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"info\" and \"無法判斷\" in b[\"title\"]"' "灰（資訊）：偵測到但無法判斷"
echo "== 標為正常（我用其他方式備份）與到期"
scen ack red
"$PBK" --ack 90 >/dev/null
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"ok\" and \"已標為正常\" in b[\"title\"]"' "標為正常後轉綠"
export POMELO_BACKUP_NOW=$((1795000000 + 91 * 86400))
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"bad\""' "90 天後到期，又變回紅色"
echo "== 沒安裝 pomelo-backup：無法判斷、不當掉"
export PATH=/usr/bin:/bin
J=$(chk); t 'echo "$J" | python3 -c "import json,sys; d=json.load(sys.stdin); b=[c for c in d[\"items\"] if c[\"id\"]==\"stability.backup\"][0]; assert b[\"level\"]==\"info\" and \"無法判斷\" in b[\"title\"]"' "沒裝備份程式 → 資訊（無法判斷）"
echo "結果：通過 $PASS、失敗 $FAIL"; [ "$FAIL" = 0 ]
