#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 安全強化命令列測試：用編好的 pomelo-doctor（make 之後）＋假根目錄＋假指令（hardening/test/fakes-harden）。
# 只讀的 --hardening（文字與 JSON）、--harden／--unharden 的確認規則（非互動沒有 --yes 一律拒絕、什麼都不改）、
# 經過管理員那一份的流程（用假的 pkexec 記錄呼叫方式；用 POMELO_DOCTOR_HARDEN_ADMIN 接到測試用的管理員入口）、
# 參數白名單、歷史紀錄。絕不碰真的 /etc、sysctl、sshd、防火牆，也絕不呼叫真的 pkexec。
# 用法：sh hardening/test/harden-cli-test.sh [暫存資料夾]
HERE=$(cd "$(dirname "$0")/../.." && pwd); L=${LIBPOMELO:-$HERE/../libpomelo}
T=${1:-${TESTTMP:-${TMPDIR:-/tmp}}/hd-cli-test}
rm -rf "$T"; mkdir -p "$T"
R=$T/root; mkdir -p "$R/etc/sysctl.d" "$R/etc/ssh/sshd_config.d" "$R/usr/sbin" "$R/usr/bin" "$R/home/u/.ssh" "$R/proc/net" "$R/sys/class/net" "$R/state" "$T/hist" "$T/bin"
mkdir -p "$R/proc/sys/net/ipv4" "$R/proc/sys/kernel"; echo 0 > "$R/proc/sys/net/ipv4/tcp_syncookies"; echo 0 > "$R/proc/sys/kernel/kptr_restrict"
chmod 755 "$R/home/u"; chmod 755 "$R/home/u/.ssh"
printf 'root:x:0:0:root:/root:/bin/bash\nu:x:1000:1000:u:/home/u:/bin/bash\n' > "$R/etc/passwd"
printf 'Include /etc/ssh/sshd_config.d/*.conf\nPermitRootLogin yes\n' > "$R/etc/ssh/sshd_config"; touch "$R/usr/sbin/sshd" "$R/usr/bin/apt-get"
cp -r "$HERE/hardening/test/fakes-harden" "$T/fakes"; : > "$T/cmd.log"
# 假的 pkexec：只記錄參數（證明走了 pkexec 與正確的輔助程式路徑），然後說「沒有取得權限」（結束碼 126）
printf '#!/bin/sh\necho "pkexec $*" >> "%s/pkexec.log"\nexit 126\n' "$T" > "$T/bin/pkexec"; chmod +x "$T/bin/pkexec"
export POMELO_DOCTOR_ROOT=$R POMELO_DOCTOR_HARDEN_TEST=1 POMELO_DOCTOR_HARDEN_BIN=$T/fakes POMELO_DOCTOR_HARDEN_SHARE=$HERE/hardening \
  FAKE_ROOT=$R FAKE_LOG=$T/cmd.log FAKE_STATE=$T/state HOME=$R/home/u POMELO_DOCTOR_DIR=$T/hist POMELO_DOCTOR_NOSAMPLE=1 \
  LD_LIBRARY_PATH=$L POMELO_I18N_DIR=$L/i18n LANG=zh_TW.UTF-8 LC_ALL=zh_TW.UTF-8 PATH="$T/bin:$PATH"
unset DISPLAY WAYLAND_DISPLAY POMELO_DOCTOR_HARDEN_ADMIN
D=$HERE/pomelo-doctor
npass=0; nfail=0
chk() { if eval "$2"; then npass=$((npass+1)); else nfail=$((nfail+1)); echo "  失敗：$1"; fi; }
echo "== 唯讀：--hardening"
"$D" --hardening > "$T/out.txt" 2>&1; rc=$?
chk "--hardening 結束碼 0" '[ $rc = 0 ]'
chk "文字輸出有標題與各項目" 'grep -q "安全強化：" "$T/out.txt" && grep -q "核心網路與檔案保護" "$T/out.txt" && grep -q "SSH 不允許 root" "$T/out.txt"'
chk "文字輸出寫了狀態、副作用，並提到嚴格等級之後提供與第三層" 'grep -q "\[未套用\]" "$T/out.txt" && grep -q "可能的副作用" "$T/out.txt" && grep -q "之後的版本提供" "$T/out.txt" && grep -q "SSH 密碼登入" "$T/out.txt"'
chk "唯讀：沒有任何指令被呼叫、沒有寫檔" '[ ! -s "$T/cmd.log" ] && [ ! -e "$R/etc/sysctl.d/90-pomelo-hardening.conf" ]'
"$D" --hardening --json > "$T/out.json" 2>&1
chk "JSON 合法、9 個項目、有 strict 說明" 'python3 -c "import json,sys; d=json.load(open(sys.argv[1])); assert len(d[\"items\"])==9; assert d[\"strict\"]==\"later\"; assert all(k in d[\"items\"][0] for k in (\"id\",\"level\",\"status\",\"can_apply\",\"what\",\"why\",\"side_effects\",\"note\"))" "$T/out.json"'
chk "JSON 的 net-sysctl 是 off 且 can_apply" 'python3 -c "import json,sys; d={i[\"id\"]:i for i in json.load(open(sys.argv[1]))[\"items\"]}; assert d[\"net-sysctl\"][\"status\"]==\"off\" and d[\"net-sysctl\"][\"can_apply\"] is True and d[\"firewall-inbound\"][\"level\"]==\"recommended\"" "$T/out.json"'
echo "== 確認規則"
"$D" --harden basic < /dev/null > "$T/out.txt" 2>&1; rc=$?
chk "非互動、沒有 --yes：拒絕（結束碼 3）" '[ $rc = 3 ]'
chk "拒絕時說明要加 --yes、什麼都沒改" 'grep -q -- "--yes" "$T/out.txt" && [ ! -e "$R/etc/sysctl.d/90-pomelo-hardening.conf" ] && [ ! -s "$T/cmd.log" ]'
chk "拒絕前有先列出要做的事（檔案、為什麼、副作用）" 'grep -q "要套用" "$T/out.txt" && grep -q "為什麼" "$T/out.txt" && grep -q "可能的副作用" "$T/out.txt"'
"$D" --harden strict --yes > "$T/out.txt" 2>&1; rc=$?
chk "不認得的等級（嚴格之後的版本才有）：結束碼 2" '[ $rc = 2 ]'
"$D" --harden basic --only bogus --yes > "$T/out.txt" 2>&1; rc=$?
chk "不認得的項目代號：結束碼 2、沒有動作" '[ $rc = 2 ] && [ ! -s "$T/cmd.log" ]'
"$D" --unharden ../x --yes > /dev/null 2>&1; chk "--unharden 路徑樣的參數被拒絕" '[ $? = 2 ]'
echo "== 管理員流程（假 pkexec）"
"$D" --harden basic --yes > "$T/out.txt" 2>&1; rc=$?
chk "有 --yes 但沒有取得管理員權限（假 pkexec 結束碼 126）：結束碼 1、說明沒有做任何事" '[ $rc = 1 ] && grep -q "沒有取得管理員權限" "$T/out.txt"'
chk "呼叫的是 pkexec 加固定路徑的輔助程式，參數只有操作與項目代號" 'grep -q "^pkexec /usr/libexec/pomelo/pomelo-doctor-harden-admin apply net-sysctl,auto-updates,ssh-root,perm-ssh" "$T/pkexec.log"'
chk "pkexec 路徑沒有寫任何檔案" '[ ! -e "$R/etc/sysctl.d/90-pomelo-hardening.conf" ]'
echo "== 套用（測試用的管理員入口，取代 pkexec）"
export POMELO_DOCTOR_HARDEN_ADMIN="$D --harden-admin \"\$@\""
"$D" --harden basic --yes > "$T/out.txt" 2>&1; rc=$?
chk "--harden basic --yes 成功（結束碼 0）" '[ $rc = 0 ]'
chk "輸出每項的成功／略過" 'grep -q "net-sysctl：成功" "$T/out.txt" && grep -q "ssh-root：成功" "$T/out.txt" && grep -q "perm-ssh：成功" "$T/out.txt"'
chk "檔案寫在假根目錄、有標記" 'grep -q "^# pomelo-hardening: net-sysctl sha=" "$R/etc/sysctl.d/90-pomelo-hardening.conf" && grep -q "PermitRootLogin no" "$R/etc/ssh/sshd_config.d/00-pomelo-hardening.conf"'
chk "原本的 sshd_config 沒被改" 'grep -q "PermitRootLogin yes" "$R/etc/ssh/sshd_config" && ! grep -q "pomelo" "$R/etc/ssh/sshd_config"'
chk "有呼叫 sysctl -p 與 sshd -t（假的，只記錄）" 'grep -q "^sysctl -p " "$T/cmd.log" && grep -q "^sshd -t" "$T/cmd.log"'
chk "~/.ssh 變 700" '[ "$(stat -c %a "$R/home/u/.ssh")" = 700 ]'
chk "歷史紀錄寫了一行 H（套用、gui／cli 來源 cli）" 'grep -q " H [0-9]* act=apply by=cli ok=" "$T/hist/history.log"'
"$D" --harden basic --yes > "$T/out.txt" 2>&1; cp "$T/out.txt" "$T/out-last-apply.txt"
chk "重複套用：沒有需要套用的項目（冪等）、不再呼叫指令" 'grep -q "沒有需要套用的項目" "$T/out.txt" && [ "$(grep -c "^sysctl -p" "$T/cmd.log")" = 1 ]'
"$D" --hardening > "$T/out.txt" 2>&1
chk "套用後 --hardening 顯示已套用" 'grep -q "\[已套用\] 核心網路與檔案保護" "$T/out.txt"'
"$D" --unharden --yes > "$T/out.txt" 2>&1; rc=$?
chk "--unharden --yes 還原（結束碼 0）" '[ $rc = 0 ] && [ ! -e "$R/etc/sysctl.d/90-pomelo-hardening.conf" ] && [ ! -e "$R/etc/ssh/sshd_config.d/00-pomelo-hardening.conf" ] && [ "$(stat -c %a "$R/home/u/.ssh")" = 755 ]'
chk "還原後歷史有 restore 行" 'grep -q "act=restore by=cli" "$T/hist/history.log"'
"$D" --unharden --yes > "$T/out.txt" 2>&1
chk "沒有東西可以還原時說明" 'grep -q "沒有可以還原" "$T/out.txt"'
echo "== 管理員入口的白名單與權限"
unset POMELO_DOCTOR_HARDEN_ADMIN
"$D" --harden-admin apply '../../etc/passwd' > /dev/null 2>&1; chk "路徑參數被拒絕（2）" '[ $? = 2 ]'
"$D" --harden-admin apply 'net-sysctl;id' > /dev/null 2>&1; chk "含分號的參數被拒絕（2）" '[ $? = 2 ]'
"$D" --harden-admin rm -rf / > /dev/null 2>&1; chk "不認得的操作被拒絕（2）" '[ $? = 2 ]'
"$D" --harden-admin apply basic extra > /dev/null 2>&1; chk "多餘的參數被拒絕（2）" '[ $? = 2 ]'
env -u POMELO_DOCTOR_HARDEN_TEST "$D" --harden-admin apply basic > "$T/out.txt" 2>&1; rc=$?
if [ "$(id -u)" != 0 ]; then chk "不是 root、沒有測試旗標：拒絕（need-root）" '[ $rc = 2 ] && grep -q need-root "$T/out.txt"'; fi
echo "通過 $npass 項，失敗 $nfail 項（命令列）"
[ $nfail = 0 ]
