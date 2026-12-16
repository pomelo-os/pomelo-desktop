#!/bin/sh
# 病毒掃描與套件頁的畫面測試（搬進主機醫生之後）：假的 clamscan／freshclam（test/fakes）、EICAR 測試字串、測試用病毒碼資料夾，
# 全部在 $T（預設 scratchpad）底下，不裝 ClamAV、不碰系統的 /var/lib/clamav、不會真的更新病毒碼。
# 需要 Xvfb（DISPLAY 預設 :220）與 xdotool；座標是預設視窗大小（1120x780）的版面。用法：sh test/virus-gui-test.sh [暫存資料夾]
T=${1:-${TMPDIR:-/tmp}/doctor-virus-test}; D=${DISPLAY:-:220}; export DISPLAY=$D
HERE=$(cd "$(dirname "$0")/.." && pwd); L=${LIBPOMELO:-$HERE/../libpomelo}
rm -rf "$T"; mkdir -p "$T/bin" "$T/db" "$T/home/.config/pomelo" "$T/home/Downloads" "$T/scan/dl" "$T/data"
cp "$HERE"/test/fakes/* "$T/bin/"; head -c 5000 /dev/zero | tr '\0' x > "$T/db/daily.cld"; touch -d '10 days ago' "$T/db/daily.cld"
for i in $(seq 1 40); do echo "doc $i" > "$T/scan/dl/doc$i.txt"; done
printf 'X5O!P%%@AP[4\\PZX54(P^)7CC)7}$%s-STANDARD-ANTIVIRUS-TEST-FILE!$H+H*' EICAR > "$T/scan/dl/eicar.com.txt"   # EICAR 測試字串（不是真的病毒）
echo 'POMELO-FAKE-VIRUS' > "$T/scan/dl/fake2.exe"
export HOME=$T/home XDG_CONFIG_HOME=$T/home/.config XDG_DATA_HOME=$T/data XDG_CACHE_HOME=$T/home/.cache PATH="$T/bin:$PATH" POMELO_CLAMAV_DB=$T/db \
  POMELO_DOCTOR_DIR=$T/doctor POMELO_DOCTOR_NOSAMPLE=1 LD_LIBRARY_PATH=$L POMELO_I18N_DIR=$L/i18n LANG=zh_TW.UTF-8 LC_ALL=zh_TW.UTF-8 POMELO_BACKEND=x11 FAKE_CLAM_DELAY=0.06
unset WAYLAND_DISPLAY
fail=0; chk() { if eval "$2"; then echo "通過：$1"; else echo "失敗：$1"; fail=1; fi; }
click() { xdotool mousemove $1 $2; sleep 0.25; xdotool mousemove $(($1+1)) $(($2+1)); sleep 0.25; xdotool mousedown 1; sleep 0.1; xdotool mouseup 1; sleep $3; }
"$HERE/pomelo-doctor" --page virus --path "$T/scan/dl" & PID=$!
sleep 3
OLD=$(stat -c %Y "$T/db/daily.cld")
click 974 205 5.5                                   # 更新病毒碼（假 freshclam：只 touch 測試用病毒碼）
chk "更新病毒碼（只動測試資料夾）" '[ $(stat -c %Y "$T/db/daily.cld") -gt $OLD ]'
click 982 378 9                                      # 開始掃描
chk "掃描完成後記下 virus.last_scan" 'grep -q "^virus.last_scan" "$T/home/.config/pomelo/settings.conf"'
chk "掃描找到 2 個（EICAR 與假病毒）：virus.last_found = 2" 'grep -q "^virus.last_found = 2" "$T/home/.config/pomelo/settings.conf"'
click 994 463 1                                      # 隔離第一個
chk "隔離：原檔不見、隔離區有檔案與 .info" '[ ! -e "$T/scan/dl/eicar.com.txt" ] && ls "$T/data/pomelo/quarantine" | grep -q "eicar.com.txt.info"'
kill $PID 2>/dev/null
[ $fail = 0 ] && echo "病毒掃描畫面測試全部通過" || echo "有失敗"
exit $fail
