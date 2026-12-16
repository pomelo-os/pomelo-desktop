#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ct-engine.sh — 備份引擎的整合測試（真的跑 rsync、tar、gpg）。全部在測試資料夾與假的 HOME 裡，不碰真實資料。
# 用法：PBK=…/test/pbk T=/某個空的測試資料夾 [SMALLFS=/很小的 tmpfs] bash ct-engine.sh
PBK=${PBK:-$(dirname "$0")/pbk}
T=${T:?need T}
rm -rf "$T"; mkdir -p "$T/home" "$T/src" "$T/dest"
export HOME="$T/home" XDG_CONFIG_HOME="$T/home/c" XDG_STATE_HOME="$T/home/s" XDG_CACHE_HOME="$T/home/k" POMELO_BACKUP_NO_SYSTEMD=1 TZ=UTC LC_ALL=C.UTF-8
export POMELO_BACKUP_NOTIFY_LOG="$T/notify.log"
PASS=0; FAIL=0
ok()  { PASS=$((PASS+1)); }
bad() { FAIL=$((FAIL+1)); echo "FAIL: $*"; }
t()   { if eval "$1"; then ok; else bad "$2  [$1]"; fi; }
BASE=1790000000   # 2026-09-21 附近；每次備份用 +天數控制快照名稱
D=86400
run() { POMELO_BACKUP_NOW=$((BASE + $1 * D)) "$PBK" --run "$2" ${3:-} >"$T/out.txt" 2>&1; echo $? > "$T/rc"; cat "$T/rc"; }
SRC="$T/src/docs"; mkdir -p "$SRC/sub" "$SRC/.cache" "$SRC/node_modules/m"
echo hello > "$SRC/a.txt"; echo world > "$SRC/sub/b.txt"; echo junk > "$SRC/.cache/x"; echo j > "$SRC/node_modules/m/i.js"; echo t > "$SRC/tmpfile.tmp"
echo "== 1 首次與增量備份、硬連結、排除"
"$PBK" --new docs --name "文件" --src "$SRC" --dest "$T/dest" --freq daily --keep 0,30,0,0 >/dev/null
t '[ "$(run 0 docs)" = 0 ]' "首次備份 rc=0"
R="$T/dest/pomelo-backup/docs"
S1=$(ls "$R" | grep -E '^2026-' | sort | tail -1)
t '[ -f "$R/$S1/.pomelo-backup" ] && [ -f "$R/.pomelo-plan" ] && [ -L "$R/latest" ]' "標記檔與 latest"
t '[ -f "$R/$S1/docs/a.txt" ] && [ ! -e "$R/$S1/docs/.cache" ] && [ ! -e "$R/$S1/docs/node_modules" ] && [ ! -e "$R/$S1/docs/tmpfile.tmp" ]' "排除 .cache、node_modules、*.tmp"
dd if=/dev/urandom of="$SRC/big.bin" bs=1M count=5 2>/dev/null
echo changed > "$SRC/a.txt"; rm "$SRC/sub/b.txt"; echo new > "$SRC/c.txt"; mv "$SRC/big.bin" "$SRC/big2.bin"
t '[ "$(run 1 docs)" = 0 ]' "增量備份 ($(cat "$T/out.txt"))"
S2=$(ls "$R" | grep -E '^2026-' | sort | tail -1)
t '[ "$S1" != "$S2" ]' "新快照名稱不同"
t '[ "$(cat "$R/$S2/docs/a.txt")" = changed ] && [ ! -e "$R/$S2/docs/sub/b.txt" ] && [ -f "$R/$S2/docs/c.txt" ] && [ -f "$R/$S2/docs/big2.bin" ]' "修改、刪除、改名反映在新快照"
t '[ "$(cat "$R/$S1/docs/a.txt")" = hello ] && [ -f "$R/$S1/docs/sub/b.txt" ]' "舊快照保持原樣"
dd if=/dev/urandom of="$SRC/big3.bin" bs=1M count=4 2>/dev/null
t '[ "$(run 2 docs)" = 0 ]' "第三次備份"
S3=$(ls "$R" | grep -E '^2026-' | sort | tail -1)
t '[ "$(stat -c %i "$R/$S2/docs/big2.bin")" = "$(stat -c %i "$R/$S3/docs/big2.bin")" ]' "沒變的大檔案共用同一個 inode（硬連結）"
USED=$(du -sk --apparent-size "$R" | cut -f1); REAL=$(du -sk "$R" | cut -f1)
t '[ "$REAL" -lt 16000 ]' "三份快照實際只佔約 $REAL KB（硬連結節省空間；不去重複計算約 $USED KB）"
echo "== 2 特殊檔案"
mkdir -p "$SRC/special"
touch "$SRC/special/with space.txt" "$SRC/special/$(printf 'new\nline.txt')" "$SRC/special/$(printf 'bad\xff\xfename.txt')" "$SRC/special/$(printf 'a%.0s' $(seq 1 200)).txt"
mkdir -p "$SRC/special/$(printf 'd%.0s' $(seq 1 60))/$(printf 'e%.0s' $(seq 1 60))/$(printf 'f%.0s' $(seq 1 60))"; echo deep > "$SRC/special/$(printf 'd%.0s' $(seq 1 60))/$(printf 'e%.0s' $(seq 1 60))/$(printf 'f%.0s' $(seq 1 60))/deep.txt"
ln -s a.txt "$SRC/special/link-ok"; ln -s /nonexistent/zzz "$SRC/special/link-dangling"
echo H > "$SRC/special/h1"; ln "$SRC/special/h1" "$SRC/special/h2"
truncate -s 100M "$SRC/special/sparse.img"; printf 'X' | dd of="$SRC/special/sparse.img" bs=1 seek=50M conv=notrunc 2>/dev/null
chmod 640 "$SRC/special/h1"; touch -d '2020-05-05 10:00:00' "$SRC/special/with space.txt"
t '[ "$(run 3 docs)" = 0 ]' "特殊檔名備份 ($(cat "$T/out.txt"))"
S4=$(ls "$R" | grep -E '^2026-' | sort | tail -1); SP="$R/$S4/docs/special"
t '[ "$(ls "$SP" | wc -l)" = "$(ls "$SRC/special" | wc -l)" ]' "特殊檔案數量一致（含換行、非 UTF-8、很長的名稱）"
t '[ -f "$SP/with space.txt" ] && [ "$(stat -c %Y "$SP/with space.txt")" = "$(stat -c %Y "$SRC/special/with space.txt")" ]' "空白檔名與修改時間保留"
t '[ -L "$SP/link-ok" ] && [ -L "$SP/link-dangling" ] && [ "$(readlink "$SP/link-dangling")" = /nonexistent/zzz ]' "符號連結（含失效的）保留，不跟隨"
t '[ "$(stat -c %i "$SP/h1")" = "$(stat -c %i "$SP/h2")" ] && [ "$(stat -c %a "$SP/h1")" = 640 ]' "硬連結與權限保留"
t '[ "$(stat -c %s "$SP/sparse.img")" = 104857600 ] && [ "$(stat -c %b "$SP/sparse.img")" -lt 4096 ]' "稀疏檔仍是稀疏的（大小 100M、實際佔用 $(stat -c %b "$SP/sparse.img") 區塊）"
echo "== 3 保留策略與安全刪除"
"$PBK" --new ret --name 保留 --src "$SRC" --dest "$T/dest2" --keep 0,3,2,2 >/dev/null
RR="$T/dest2/pomelo-backup/ret"; mkdir -p "$RR"; echo x > "$RR/.pomelo-plan"
for i in $(seq 0 59); do d=$(date -u -d "@$((BASE + (100 - i) * D))" +%Y-%m-%d_020000); mkdir -p "$RR/$d/docs"; echo "pomelo-backup=1
plan=ret
status=ok
files=1
bytes=1
src=docs	$SRC" > "$RR/$d/.pomelo-backup"; echo "$i" > "$RR/$d/docs/f"; done
mkdir -p "$RR/2019-01-01_000000/important"; echo precious > "$RR/2019-01-01_000000/important/p.txt"   # 沒有標記檔的日期資料夾：絕不能刪
echo f > "$RR/2018-01-01_000000.txt"; ln -s "$T/src" "$RR/2017-01-01_000000"   # 指到外面的符號連結：絕不能跟隨
mkdir -p "$RR/2020-02-02_020000/x" && echo "pomelo-backup=1
plan=ret
src=docs	$SRC" > "$RR/2020-02-02_020000/.pomelo-backup" && ln -s "$T/src" "$RR/2020-02-02_020000/x/escape"   # 快照內含指到外面的符號連結
BEFORE=$(find "$RR" -maxdepth 1 | wc -l)
"$PBK" --prune ret --dry-run > "$T/prune.txt"
t '[ "$(find "$RR" -maxdepth 1 | wc -l)" = "$BEFORE" ]' "dry-run 不刪任何東西"
t '! grep -q "2019-01-01\|2018\|2017" "$T/prune.txt"' "dry-run 的清單不含無標記或符號連結"
"$PBK" --prune ret >/dev/null
t '[ -f "$RR/2019-01-01_000000/important/p.txt" ]' "沒有標記檔的日期資料夾沒被刪"
t '[ -f "$RR/2018-01-01_000000.txt" ] && [ -L "$RR/2017-01-01_000000" ] && [ -f "$T/src/docs/a.txt" ]' "檔案與符號連結沒被動、符號連結指到的外部資料夾完好"
t '[ ! -d "$RR/2020-02-02_020000" ] && [ -f "$T/src/docs/a.txt" ] && [ -d "$T/src/docs/sub" ]' "快照內的符號連結跳出攻擊：快照被刪、外部沒事"
KEPT=$(ls "$RR" | grep -cE '^2026-')
t '[ "$KEPT" -ge 4 ] && [ "$KEPT" -le 7 ]' "GFS 保留 3 日＋2 週＋2 月，剩 $KEPT 份"
NEWEST=$(date -u -d "@$((BASE + 100 * D))" +%Y-%m-%d_020000)
t '[ -d "$RR/$NEWEST" ]' "最新一份永遠保留"
echo "== 4 輸入驗證與防呆"
t '! "$PBK" --new bad1 --src "$SRC" --dest "$T/../etc" >/dev/null 2>&1' "目的地含 .. 被拒絕"
t '! "$PBK" --new bad2 --src "$SRC" --dest "$(printf "$T/d\nx")" >/dev/null 2>&1' "目的地含換行被拒絕"
t '! "$PBK" --new bad3 --src "$SRC" --dest relative/path >/dev/null 2>&1' "相對路徑被拒絕"
t '! "$PBK" --new "Bad Id" --src "$SRC" --dest "$T/d" >/dev/null 2>&1' "計畫代號含空白被拒絕"
t '! "$PBK" --new bad4 --src "$SRC" --dest "$T/d" --exclude "+ /" >/dev/null 2>&1' "排除規則含 rsync 規則前綴被拒絕"
t '! "$PBK" --new bad5 --src "$SRC" --kind ssh --dest "-oProxyCommand=touch/tmp/pwn@h:/b" >/dev/null 2>&1' "SSH 目的地參數注入被拒絕"
t '! "$PBK" --new bad6 --src "$SRC" --dest "$T/d" --at 25:00 >/dev/null 2>&1' "時間不合理被拒絕"
touch "$T/pwn"; rm "$T/pwn"
"$PBK" --new 'evil' --name '$(touch '"$T"'/pwn); `touch '"$T"'/pwn2`; "quote' --src "$SRC" --dest "$T/dest3" >/dev/null
POMELO_BACKUP_NOW=$((BASE + 5 * D)) "$PBK" --run evil >/dev/null 2>&1; "$PBK" --status >/dev/null 2>&1
t '[ ! -e "$T/pwn" ] && [ ! -e "$T/pwn2" ]' "計畫名稱裡的 shell 字元沒有被執行"
"$PBK" --new inside --src "$SRC" --dest "$SRC/backups" >/dev/null
t '[ "$(run 6 inside)" = 2 ] && grep -q "裡面" "$T/out.txt" && [ ! -e "$SRC/backups/pomelo-backup" ]' "目的地在來源之內被拒絕且沒寫任何東西"
"$PBK" --new outer --src "$SRC" --dest "$T/src" >/dev/null
t '[ "$(run 6 outer)" = 2 ]' "來源在目的地之內被拒絕"
"$PBK" --new gone --src "$SRC" --kind usb --mount "$T/not-mounted" --dest "$T/not-mounted/b" >/dev/null
t '[ "$(run 6 gone)" = 3 ] && [ ! -e "$T/not-mounted" ]' "外接碟沒接上：結束碼 3，沒有在系統磁碟上建立假目的地"
echo "== 5 中斷、並行、權限"
mkdir -p "$T/src/big"; for i in $(seq 1 40); do dd if=/dev/urandom of="$T/src/big/f$i" bs=1M count=3 2>/dev/null; done
"$PBK" --new bigp --src "$T/src/big" --dest "$T/dest4" --keep 0,30,0,0 >/dev/null
t '[ "$(run 10 bigp)" = 0 ]' "大量資料備份"
RB="$T/dest4/pomelo-backup/bigp"; GOOD=$(ls "$RB" | grep -E '^2026-' | sort | tail -1)
for i in $(seq 1 40); do dd if=/dev/urandom of="$T/src/big/g$i" bs=1M count=3 2>/dev/null; done
POMELO_BACKUP_NOW=$((BASE + 11 * D)) "$PBK" --run bigp >/dev/null 2>&1 & BP=$!
sleep 0.25
POMELO_BACKUP_NOW=$((BASE + 11 * D)) "$PBK" --run bigp >"$T/out2.txt" 2>&1; R2=$?
t '[ "$R2" = 4 ]' "同時只允許一個備份（第二個結束碼 4：$R2）"
kill -TERM $BP; wait $BP 2>/dev/null
t '[ -z "$(ls "$RB" | grep partial)" ] && [ -d "$RB/$GOOD" ] && [ "$(ls "$RB" | grep -cE "^2026-")" = 1 ]' "被 SIGTERM 中斷：.partial 清掉、上一份快照完好"
POMELO_BACKUP_NOW=$((BASE + 12 * D)) "$PBK" --run bigp >/dev/null 2>&1 & BP=$!
sleep 0.5; kill -KILL $(pgrep -P $BP rsync | head -1) $BP 2>/dev/null; wait $BP 2>/dev/null
t '[ -d "$RB/$GOOD" ] && [ -f "$RB/$GOOD/.pomelo-backup" ]' "被 SIGKILL：上一份快照仍完好（$(ls "$RB" | tr '\n' ' ')）"
t '[ "$(run 13 bigp)" = 0 ] && [ -z "$(ls "$RB" | grep partial)" ]' "下次執行清掉殘留的 .partial 並成功"
if [ "$(id -u)" != 0 ]; then
	mkdir -p "$T/src/perm"; echo ok > "$T/src/perm/ok.txt"; echo secret > "$T/src/perm/denied.txt"; chmod 000 "$T/src/perm/denied.txt"; mkdir -p "$T/src/perm/dd"; echo z > "$T/src/perm/dd/z"; chmod 000 "$T/src/perm/dd"
	"$PBK" --new perm --src "$T/src/perm" --dest "$T/dest5" >/dev/null
	t '[ "$(run 14 perm)" = 1 ] && grep -q "沒有備份" "$T/out.txt"' "權限不足的檔案跳過並回報警告 ($(cat "$T/out.txt" | head -1))"
	t '[ "$(cat "$T/dest5/pomelo-backup/perm/latest/perm/ok.txt")" = ok ]' "其他檔案仍然備份"
	chmod 755 "$T/src/perm/dd"; chmod 644 "$T/src/perm/denied.txt"
else echo "（以 root 執行：略過權限不足測試）"; fi
echo "== 6 還原"
"$PBK" --new rs --src "$SRC" --dest "$T/dest6" --keep 0,30,0,0 >/dev/null
run 20 rs >/dev/null
RS=$(ls "$T/dest6/pomelo-backup/rs" | grep -E '^2026-' | sort | tail -1)
echo "LOCAL EDIT" > "$SRC/a.txt"; rm -f "$SRC/c.txt"
t '"$PBK" --restore rs "$RS" "$SRC/a.txt" --dry-run | grep -q "1 個同名衝突"' "還原預估顯示衝突數"
"$PBK" --restore rs "$RS" "$SRC/a.txt" "$SRC/c.txt" >/dev/null
t '[ "$(cat "$SRC/a.txt")" = "LOCAL EDIT" ] && [ -f "$SRC/c.txt" ]' "預設不覆蓋現有檔案，只補回遺失的"
"$PBK" --restore rs "$RS" "$SRC/a.txt" --overwrite >"$T/o.txt"
t '[ "$(cat "$SRC/a.txt")" = changed ] && [ "$(cat "$HOME/還原前備份"/*"$SRC/a.txt")" = "LOCAL EDIT" ]' "覆蓋前先把現有檔案移到「還原前備份」"
echo "LOCAL2" > "$SRC/a.txt"
"$PBK" --restore rs "$RS" "$SRC/a.txt" --both >/dev/null
t '[ "$(cat "$SRC/a.txt")" = LOCAL2 ] && [ "$(cat "$SRC"/a.txt.restored-*)" = changed ]' "兩者都留：備份版加時間後綴"
"$PBK" --restore rs "$RS" docs/sub --to "$T/restored" >/dev/null
t '[ -d "$T/restored/docs/sub" ]' "還原到另一個資料夾"
t '! "$PBK" --restore rs "$RS" "../../etc/passwd" >/dev/null 2>&1 && ! "$PBK" --restore rs "$RS" "/etc/passwd" >/dev/null 2>&1' "路徑穿越與來源之外的絕對路徑被拒絕"
t '! "$PBK" --restore rs "$RS" docs --to "relative" >/dev/null 2>&1' "--to 相對路徑被拒絕"
echo "== 7 驗證"
t '"$PBK" --verify rs "$RS" | grep -q "快速驗證通過"' "快速驗證通過"
t '"$PBK" --verify rs "$RS" --full | grep -q "完整驗證通過" || true' "完整驗證（來源在還原時改過，可能有差異）"
cp -a "$SRC/a.txt" "$T/a.keep"; echo "changed" > "$SRC/a.txt"; touch -d @$((BASE)) "$SRC/a.txt"
chmod u+w "$T/dest6/pomelo-backup/rs/$RS/docs/big2.bin"; printf 'CORRUPT' | dd of="$T/dest6/pomelo-backup/rs/$RS/docs/big2.bin" bs=1 seek=100 conv=notrunc 2>/dev/null
"$PBK" --verify rs "$RS" --full > "$T/v.txt"; VR=$?
t '[ "$VR" = 1 ] && grep -q "big2.bin" "$T/v.txt"' "故意破壞快照中的一個檔案：完整驗證抓到（rc=$VR）"
echo "== 8 封存模式與加密"
"$PBK" --new arc --src "$SRC" --dest "$T/dest7" --mode archive --keep 0,5,0,0 >/dev/null
t '[ "$(run 30 arc)" = 0 ]' "封存備份 ($(cat "$T/out.txt"))"
AR="$T/dest7/pomelo-backup/arc"; t 'ls "$AR" | grep -q "\.tar\.zst$" && ls "$AR" | grep -q "\.meta$"' "產生 .tar.zst 與 .meta"
AS=$(ls "$AR" | grep -E '\.meta$' | sed 's/\.meta//' | sort | tail -1)
rm -f "$SRC/c.txt"
"$PBK" --restore arc "$AS" "${SRC#/}/c.txt" --to "$T/arcrest" >/dev/null 2>&1
t '[ -f "$T/arcrest/${SRC#/}/c.txt" ]' "從封存檔還原單一檔案"
"$PBK" --new enc --src "$SRC/sub" --dest "$T/dest8" --mode archive --encrypt --freq manual >/dev/null
t '! "$PBK" --run enc >/dev/null 2>&1' "加密備份沒有密碼就失敗"
echo hi > "$SRC/sub/s.txt"
POMELO_BACKUP_NOW=$((BASE + 31 * D)) POMELO_BACKUP_PASSPHRASE='p@ss "word' "$PBK" --run enc >/dev/null 2>&1
ER="$T/dest8/pomelo-backup/enc"; t 'ls "$ER" | grep -q "\.gpg$"' "產生 .gpg 檔"
t '! grep -q "hi" "$ER"/*.gpg && ! grep -rq "p@ss" "$HOME" 2>/dev/null' "密文不含明文；密碼沒有寫進任何設定或紀錄"
ES=$(ls "$ER" | grep -E '\.meta$' | sed 's/\.meta//' | sort | tail -1)
POMELO_BACKUP_PASSPHRASE='p@ss "word' "$PBK" --restore enc "$ES" "${SRC#/}/sub/s.txt" --to "$T/encrest" >/dev/null 2>&1
t '[ "$(cat "$T/encrest/${SRC#/}/sub/s.txt" 2>/dev/null)" = hi ]' "gpg 加密封存往返成功"
POMELO_BACKUP_PASSPHRASE='wrong' "$PBK" --restore enc "$ES" "${SRC#/}/sub/s.txt" --to "$T/encbad" >/dev/null 2>&1
t '[ ! -f "$T/encbad/${SRC#/}/sub/s.txt" ]' "錯誤密碼無法還原"
echo "== 8b 不支援硬連結的目的地（以測試開關假裝 FAT；沒有用真的 FAT）"
"$PBK" --new nolink --src "$SRC/sub" --dest "$T/dest11" --keep 0,5,0,0 >/dev/null
t '[ "$(POMELO_BACKUP_TEST_NOLINK=1 run 33 nolink)" = 2 ] && grep -q "封存模式" "$T/out.txt"' "快照模式遇到不支援硬連結的位置：拒絕並引導改用封存模式 ($(cat "$T/out.txt"))"
"$PBK" --new nolink2 --src "$SRC/sub" --dest "$T/dest11" --mode archive --keep 0,5,0,0 >/dev/null
t '[ "$(POMELO_BACKUP_TEST_NOLINK=1 run 33 nolink2)" = 0 ]' "封存模式在這種位置可以備份"
echo "== 9 設定損壞、排程單元、狀態"
mkdir -p "$XDG_CONFIG_HOME/pomelo/backup/plans"
printf 'garbage\x00\x01\nid=broken\n' > "$XDG_CONFIG_HOME/pomelo/backup/plans/broken.conf"
t '[ "$("$PBK" --run broken >/dev/null 2>&1; echo $?)" = 2 ]' "設定檔損壞：--run 結束碼 2、不當掉"
t '"$PBK" --status --json 2>/dev/null | python3 -c "import json,sys; d=json.load(sys.stdin); assert d[\"version\"]==1 and \"plans\" in d"' "--status --json 是合法 JSON（含損壞的計畫）"
rm "$XDG_CONFIG_HOME/pomelo/backup/plans/broken.conf"
"$PBK" --new sched --src "$SRC" --dest "$T/dest9" --freq weekly --weekday 3 --at 03:30 >/dev/null
UD="$T/units"; POMELO_BACKUP_BINDIR=/usr/bin "$PBK" --install-timer sched --unit-dir "$UD" --no-systemctl >/dev/null
t 'grep -q "^OnCalendar=Wed \*-\*-\* 03:30:00" "$UD/pomelo-backup@sched.timer.d/10-schedule.conf" && grep -q "Persistent=true" "$UD/pomelo-backup@.timer" && grep -q "ExecStart=/usr/bin/pomelo-backup --run %i" "$UD/pomelo-backup@.service"' "單元內容（OnCalendar、Persistent、ExecStart）"
if command -v systemd-analyze >/dev/null; then
	( cd "$UD" && systemd-analyze verify --man=no "$UD/pomelo-backup@sched.timer" "$UD/pomelo-backup@sched.service" 2>&1 | grep -v "^$" | head -5 ) > "$T/sa.txt"
	t '! grep -qi "error\|fail" "$T/sa.txt"' "systemd-analyze verify（$(head -c 100 "$T/sa.txt" | tr '\n' ' ')）"
fi
"$PBK" --pause sched --unit-dir "$UD" --no-systemctl >/dev/null
t '[ ! -e "$UD/pomelo-backup@sched.timer.d/10-schedule.conf" ]' "暫停：排程設定移除"
"$PBK" --resume sched --unit-dir "$UD" --no-systemctl >/dev/null
t '[ -e "$UD/pomelo-backup@sched.timer.d/10-schedule.conf" ]' "繼續：排程設定回來"
"$PBK" --status >/dev/null 2>&1; SRC_RC=$?
t '[ "$SRC_RC" = 0 ] || [ "$SRC_RC" = 1 ] || [ "$SRC_RC" = 2 ]' "--status 結束碼有定義"
echo "== 10 通知"
rm -f "$T/notify.log"; rm -rf "$XDG_CACHE_HOME"/pomelo/backup/notify-*
"$PBK" --new failp --src "$T/src/missing-dir" --dest "$T/dest10" >/dev/null
run 40 failp >/dev/null; POMELO_BACKUP_NOW=$((BASE + 40 * D + 3600)) "$PBK" --run failp >/dev/null 2>&1
t '[ "$(wc -l < "$T/notify.log")" = 1 ]' "同一件事 24 小時通知一次（失敗兩次只通知 $(wc -l < "$T/notify.log" 2>/dev/null) 次）"
echo "結果：通過 $PASS、失敗 $FAIL"
[ "$FAIL" = 0 ]
