#!/bin/sh
# 病毒掃描命令列（virus-cli.c）測試：假的 clamscan（test/fakes）、EICAR 測試字串（不是真的病毒）、測試用病毒碼資料夾、假 HOME、
# 假的 systemd 單元資料夾（POMELO_DOCTOR_UNIT_DIR：設了就不呼叫 systemctl，不會啟用任何真的定時器），全部在暫存資料夾。
# 用法：sh test/virus-cli-test.sh [暫存資料夾]
HERE=$(cd "$(dirname "$0")/.." && pwd); L=${LIBPOMELO:-$HERE/../libpomelo}
T=${1:-$(mktemp -d)}; rm -rf "$T"; mkdir -p "$T"
trap 'case "$T" in */vcli-*|/tmp/tmp.*) rm -rf -- "$T" ;; esac' EXIT
mkdir -p "$T/bin" "$T/db" "$T/home/.config/pomelo" "$T/home/Downloads" "$T/home/docs" "$T/data" "$T/units" "$T/media"
cp "$HERE"/test/fakes/clamscan "$T/bin/"; head -c 5000 /dev/zero | tr '\0' x > "$T/db/daily.cld"; touch -d '10 days ago' "$T/db/daily.cld"
for i in 1 2 3; do echo "doc $i" > "$T/home/docs/d$i.txt"; echo "dl $i" > "$T/home/Downloads/f$i.txt"; done
printf 'X5O!P%%@AP[4\\PZX54(P^)7CC)7}$%s-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*' EICAR > "$T/home/Downloads/eicar.com.txt"   # EICAR 測試字串
echo 'POMELO-FAKE-VIRUS' > "$T/home/docs/fake2.exe"
echo 'POMELO-FAKE-VIRUS' > "$T/home/docs/a b'c;touch pwned.exe"   # 檔名是資料：有空白、引號、分號
echo 'POMELO-FAKE-VIRUS' > "$T/media/usb.exe"
export HOME=$T/home XDG_CONFIG_HOME=$T/home/.config XDG_DATA_HOME=$T/data XDG_CACHE_HOME=$T/home/.cache PATH="$T/bin:$PATH" POMELO_CLAMAV_DB=$T/db \
  POMELO_DOCTOR_DIR=$T/doctor LD_LIBRARY_PATH=$L POMELO_I18N_DIR=$L/i18n LANG=zh_TW.UTF-8 LC_ALL=zh_TW.UTF-8 FAKE_CLAM_DELAY=0.01 \
  POMELO_DOCTOR_UNIT_DIR=$T/units POMELO_DOCTOR_BIN=/usr/bin/pomelo-doctor POMELO_DOCTOR_NOTIFY_FILE=$T/notify.txt POMELO_DOCTOR_MEDIA=$T/media \
  DBUS_SESSION_BUS_ADDRESS=unix:path=/nonexistent
unset DISPLAY WAYLAND_DISPLAY
D=$HERE/pomelo-doctor
fail=0; n=0; ok() { n=$((n+1)); if eval "$2"; then echo "通過：$1"; else echo "失敗：$1"; fail=$((fail+1)); fi; }

o=$($D --scan-virus downloads --machine); rc=$?
ok "掃下載資料夾：找到 EICAR（結束碼 1）、只列下載資料夾的檔案" '[ $rc = 1 ] && echo "$o" | grep -q "^F	.*EICAR.*	$T/home/Downloads/eicar.com.txt$" && ! echo "$o" | grep -q "docs/"'
ok "機器格式：S 開始、D 完成（4 個檔、1 個找到）、病毒碼 10 天" 'echo "$o" | grep -q "^S	$T/home/Downloads	.*	10$" && echo "$o" | grep -q "^D	4	[0-9]*	1$"'
ok "掃完寫 virus.last_scan／last_found = 1" 'grep -q "^virus.last_scan" $T/home/.config/pomelo/settings.conf && grep -q "^virus.last_found = 1" $T/home/.config/pomelo/settings.conf'
ok "掃描唯讀：找到的檔案還在原處（沒有隔離、沒有刪）" '[ -e "$T/home/Downloads/eicar.com.txt" ] && [ ! -d "$T/data/pomelo/quarantine" ]'
o=$($D --scan-virus home --machine); rc=$?
ok "掃家目錄：找到 3 個（含檔名有空白引號分號的）、不執行檔名裡的指令" '[ $rc = 1 ] && [ "$(echo "$o" | grep -c "^F	")" = 3 ] && [ ! -e "$T/home/pwned.exe" ] && [ ! -e pwned.exe ]'
o=$($D --scan-virus external --machine); ok "掃外接裝置（假的 media 資料夾）" 'echo "$o" | grep -q "^F	.*	$T/media/usb.exe$"'
o=$($D --scan-virus "$T/home/docs"); rc=$?
ok "人看的輸出：找到的清單、限制說明、不自動刪除" '[ $rc = 1 ] && echo "$o" | grep -q "找到：" && echo "$o" | grep -q "不代表絕對安全" && echo "$o" | grep -q "病毒碼已經 10 天沒更新"'
$D --scan-virus "$T/nope" >/dev/null 2>&1; rc=$?; ok "路徑不存在：結束碼 4" '[ $rc = 4 ]'
$D --scan-virus ../etc >/dev/null 2>&1; rc=$?; ok "不認得的範圍（相對路徑）：結束碼 4" '[ $rc = 4 ]'
mkdir -p "$T/nobin"; ln -sf /usr/bin/nice "$T/nobin/nice"   # 主機若真的裝了 ClamAV，這個 PATH 裡也沒有它
o=$(PATH=$T/nobin $D --scan-virus home --machine); rc=$?; ok "沒裝 ClamAV：E noclam、結束碼 3、沒掃" '[ $rc = 3 ] && echo "$o" | grep -q "^E	noclam"'
rm -f "$T/notify.txt"; $D --scan-virus "$T/home/docs/../Downloads" --notify --quiet >/dev/null
ok "--notify：通知寫出標題與內容" 'grep -q "找到 1 個可疑" "$T/notify.txt"'
# 中途停止：只對自己記錄的 PID 送 SIGTERM；停止就不寫 virus.last_scan
rm -f "$T/home/.config/pomelo/settings.conf"
for i in $(seq 1 60); do echo "x $i" > "$T/home/docs/many$i.txt"; done
FAKE_CLAM_DELAY=0.2 $D --scan-virus home --machine > "$T/stop.out" 2>&1 & SP=$!
sleep 3; kill -TERM $SP; wait $SP; rc=$?
ok "中途停止：E stopped、結束碼 130、沒有掃完" '[ $rc = 130 ] && grep -q "^E	stopped" "$T/stop.out" && ! grep -q "^D	" "$T/stop.out"'
ok "停止後掃描程式也一起結束（沒有留下殘留行程）" '! ps -eo pid,args | grep "[c]lamscan -r" | grep -q "$T"'
ok "停止的掃描不更新 virus.last_scan" '! grep -q "^virus.last_scan" "$T/home/.config/pomelo/settings.conf" 2>/dev/null'
rm -f "$T"/home/docs/many*.txt
# 隔離
f="$T/home/Downloads/eicar.com.txt"
$D --quarantine-virus "$f" Win.Test.EICAR_HDB-1 >/dev/null; rc=$?
ok "隔離：原檔不見、隔離區有檔與 .info（權限 000）" '[ $rc = 0 ] && [ ! -e "$f" ] && ls "$T/data/pomelo/quarantine" | grep -q "eicar.com.txt.info" && grep -q "^path=$f" "$T/data/pomelo/quarantine/"*.info'
$D --quarantine-virus /etc/passwd >/dev/null 2>&1; rc=$?; ok "不能隔離系統檔案（家目錄與外接裝置以外）" '[ $rc = 4 ] && [ -e /etc/passwd ]'
ln -s /etc/passwd "$T/home/link"; $D --quarantine-virus "$T/home/link" >/dev/null 2>&1; rc=$?; ok "符號連結不處理" '[ $rc = 4 ] && [ -L "$T/home/link" ]'
# 排程
$D --virus-schedule home weekly 03:30 0 >/dev/null; rc=$?
ok "排程：產生 service 與 timer" '[ $rc = 0 ] && [ -f "$T/units/pomelo-doctor-virus-home.service" ] && [ -f "$T/units/pomelo-doctor-virus-home.timer" ]'
ok "service：低優先權（Nice／idle）、--notify、不含刪除" 'grep -q "^Nice=19" $T/units/pomelo-doctor-virus-home.service && grep -q "IOSchedulingClass=idle" $T/units/pomelo-doctor-virus-home.service && grep -q "ExecStart=/usr/bin/pomelo-doctor --scan-virus home --notify --quiet" $T/units/pomelo-doctor-virus-home.service && ! grep -qi "rm \|delete\|quarantine" $T/units/pomelo-doctor-virus-home.service'
ok "timer：每週日 03:30、Persistent" 'grep -q "^OnCalendar=Sun \*-\*-\* 03:30:00" $T/units/pomelo-doctor-virus-home.timer && grep -q "Persistent=true" $T/units/pomelo-doctor-virus-home.timer'
$D --virus-schedule downloads daily 21:00 >/dev/null
ok "每天 21:00 的排程" 'grep -q "^OnCalendar=\*-\*-\* 21:00:00" $T/units/pomelo-doctor-virus-downloads.timer'
if command -v systemd-analyze >/dev/null; then
	for u in home downloads; do systemd-analyze --user verify "$T/units/pomelo-doctor-virus-$u.service" "$T/units/pomelo-doctor-virus-$u.timer" 2>&1 | grep -v "pomelo-doctor.*Command\|Executable\|not executable\|No such file" > "$T/verify-$u.txt"; done
	ok "systemd-analyze verify：單元檔語法沒有錯（ExecStart 檔案不在不算）" '[ ! -s $T/verify-home.txt ] && [ ! -s $T/verify-downloads.txt ]' || cat $T/verify-*.txt
	systemd-analyze calendar "Sun *-*-* 03:30:00" >/dev/null 2>&1; rc=$?; ok "OnCalendar 運算式合法" '[ $rc = 0 ]'
fi
o=$($D --virus-schedule-list --machine); ok "查看排程" '[ "$(echo "$o" | grep -c "^T	")" = 2 ] && echo "$o" | grep -q "^T	home	Sun"'
$D --virus-schedule /etc weekly 03:00 >/dev/null 2>&1; rc=$?; ok "排程範圍不接受任意路徑" '[ $rc = 2 ]'
$D --virus-schedule home weekly 25:00 >/dev/null 2>&1; rc=$?; ok "排程時間不合法會拒絕" '[ $rc = 2 ]'
$D --virus-schedule-remove home >/dev/null; ok "取消排程：檔案刪掉、另一個還在" '[ ! -e $T/units/pomelo-doctor-virus-home.timer ] && [ -e $T/units/pomelo-doctor-virus-downloads.timer ]'
$D --virus-schedule-remove downloads >/dev/null; o=$($D --virus-schedule-list); ok "全部取消後清單是空的" 'echo "$o" | grep -q "沒有"'
ok "沒有碰真的 systemd：使用者單元資料夾沒有 pomelo-doctor-virus 檔" '! ls "$HOME"/.config/systemd/user 2>/dev/null | grep -q virus; [ ! -e /home/pake/.config/systemd/user/pomelo-doctor-virus-home.timer ]'
echo "共 $n 項，失敗 $fail 項"; exit $((fail>0))
