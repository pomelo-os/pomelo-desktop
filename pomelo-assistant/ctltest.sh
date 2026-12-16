#!/bin/sh
# 小柚「查詢與處理 Pomelo 各功能」（ctl.c）的測試。用法：ctltest.sh（make ctl-test）
# 全部在假的環境裡跑：假的家目錄（暫存資料夾）、假的 PATH（ctl-test/bin 的假 pkexec、docker、pomelo-docker、pomelo-vm、udisksctl、pomelo-doctor；
# 防火牆用 pomelo-firewall 自己的假資料夾 POMELO_FW_FAKE；備份用真的 pomelo-backup 在暫存資料夾裡備份小檔案），
# 不改真正的防火牆、不動使用者的 Docker 與虛擬機器、不備份真正的資料、不更新系統、不退出真正的磁碟。
# 確認視窗用 --ctl-test 模式（POMELO_CTL_TEST_YES=1 才算按了確定；平常使用時沒有這個後門）。
W=$(cd "$(dirname "$0")/.." && pwd); D=$W/pomelo-assistant; A=${CTL_BIN:-$D/pomelo-assistant}
T=$(mktemp -d)
trap 'case "$T" in */tmp.*) rm -rf -- "$T" ;; esac' EXIT
mkdir -p "$T/home/Documents" "$T/dest" "$T/run"
cp -r "$D/ctl-test/fw" "$T/fw"
export HOME=$T/home XDG_CONFIG_HOME=$T/home/.config XDG_DATA_HOME=$T/home/.local/share XDG_RUNTIME_DIR=$T/run
export LD_LIBRARY_PATH=$W/libpomelo POMELO_I18N_DIR=$W/libpomelo/i18n LANG=zh_TW.UTF-8
export CTL_FIX=$D/ctl-test CTL_LOG=$T/log POMELO_FW_FAKE=$T/fw
export PATH=$D/ctl-test/bin:$W/pomelo-firewall:$W/pomelo-backup:$W/pomelo-vpn:/usr/bin:/bin
unset DISPLAY WAYLAND_DISPLAY POMELO_ASSISTANT_DRY_RUN POMELO_CTL_TEST_YES POMELO_CTL_UPGRADABLE POMELO_CTL_LOGPERM CTL_NOLOGS
SSH_CONNECTION="198.51.100.77 5555 192.0.2.1 22"; export SSH_CONNECTION
fail=0; n=0
ok() { n=$((n+1)); if eval "$2"; then echo "通過：$1"; else echo "失敗：$1"; fail=$((fail+1)); fi; }
c() { timeout 120 "$A" --ctl-test "$@" 2>&1; }
q() { c pomelo_query "{\"item\":\"$1\"}"; }
a() { c pomelo_act "$1"; }
logn() { [ -f "$CTL_LOG" ] && wc -l < "$CTL_LOG" || echo 0; }

# ---- 開設定頁的資料表：每一頁都要是各程式（原始碼）真的認得的選項 ----
c settings_table > "$T/table"
ok "設定頁資料表有內容（>= 80 項）" '[ "$(wc -l < "$T/table")" -ge 80 ]'
bad=0
while IFS='	' read -r page cmd; do
	set -- $cmd
	prog=$1; flag=$2; val=$3
	src=$W/$prog
	[ -d "$src" ] || { echo "  找不到程式資料夾：$prog（$page）"; bad=$((bad+1)); continue; }
	[ -n "$flag" ] || continue
	if [ "$flag" = "--page" ]; then
		case "$prog" in
		pomelo-theme) f=$src/pomelo-theme.c ;;
		pomelo-system) f=$src/pomelo-system.c ;;
		pomelo-cluster) f=$src/pomelo-cluster.c ;;
		pomelo-doctor) f=$src/main.c ;;
		pomelo-vpn) f=$src/cli.c ;;
		pomelo-backup) f=$src/gui.c ;;
		pomelo-firewall) f=$src/gui.c ;;
		esac
		# pomelo-system 的 health／virus／sbom 在 page_names 陣列；pomelo-vpn 的 settings 在 gui.c
		grep -q "\"$val\"" "$src"/*.c || { echo "  $prog 的原始碼沒有頁面「$val」（$page）"; bad=$((bad+1)); }
	else
		grep -q "\"$flag\"" "$src"/*.c || { echo "  $prog 的原始碼沒有選項 $flag（$page）"; bad=$((bad+1)); }
	fi
done < "$T/table"
ok "每個設定頁的程式與頁面／選項，在該程式的原始碼裡都找得到（$bad 個不對）" '[ $bad -eq 0 ]'
c dump_tools > "$T/tools.json"
ok "工具說明的 open_settings enum 與資料表完全一致（單一來源）" 'python3 - "$T/tools.json" "$T/table" <<'"'"'PY'"'"'
import json,sys
tools=json.load(open(sys.argv[1]))
en=[t for t in tools if t["function"]["name"]=="open_settings"][0]["function"]["parameters"]["properties"]["page"]["enum"]
tab=[l.split("\t")[0] for l in open(sys.argv[2],encoding="utf-8").read().splitlines()]
sys.exit(0 if en==tab and len(set(en))==len(en) else 1)
PY'
ok "pomelo_query／pomelo_act 的 enum 沒有重複、動作與分派一致" 'python3 - "$T/tools.json" <<'"'"'PY'"'"'
import json,sys
tools={t["function"]["name"]:t["function"] for t in json.load(open(sys.argv[1]))}
qe=tools["pomelo_query"]["parameters"]["properties"]["item"]["enum"]
ae=tools["pomelo_act"]["parameters"]["properties"]["action"]["enum"]
assert len(set(qe))==len(qe) and len(set(ae))==len(ae)
assert not [x for x in ae if "delete" in x or "rm" in x or "remove_" in x]
sys.exit(0)
PY'
ok "新增的工具只有兩個（pomelo_query、pomelo_act），本機小模型的工具清單沒有暴增" 'python3 - "$T/tools.json" <<'"'"'PY'"'"'
import json,sys
names=[t["function"]["name"] for t in json.load(open(sys.argv[1]))]
sys.exit(0 if "pomelo_query" in names and "pomelo_act" in names and len(names)<=60 else 1)
PY'

# ---- 查詢（唯讀，不需要確認，不依賴 allow_exec；預設就是關的）----
ok "預設沒有開「允許小幫手執行指令」" '! grep -q allow_exec "$XDG_CONFIG_HOME/pomelo/settings.conf" 2>/dev/null'
out=$(q firewall_status); ok "防火牆狀態" 'echo "$out" | grep -q "後端" && echo "$out" | grep -q "INPUT"'
out=$(q firewall_rules); ok "防火牆規則：只留白話說明，不含 iptables 指令與計數" 'echo "$out" | grep -q "允許 本機內部" && ! echo "$out" | grep -q "iptables -t" && ! echo "$out" | grep -q "位元組"'
ok "防火牆規則：是外部資料的提醒" 'echo "$out" | grep -q "外部取得的資料"'
out=$(q firewall_bans); ok "封鎖清單：IP、剩餘時間、原因，白名單分開" 'echo "$out" | grep -q "198.51.100.7" && echo "$out" | grep -q "永久" && echo "$out" | grep -q "白名單"'
out=$(q backup_status); ok "備份狀態" 'echo "$out" | grep -q "備份"'
out=$(q backup_list); ok "備份計畫（沒有時照實說）" 'echo "$out" | grep -q "還沒有備份計畫"'
mkdir -p "$T/bigbin"; printf '#!/bin/sh\nfor i in $(seq 1 3000); do echo "備份狀態的一行很長的文字，用來測試輸出會被截短而且不會當掉 $i"; done\nprintf "\\033[31m紅色\\033[0m\\r\\n"\n' > "$T/bigbin/pomelo-backup"; chmod +x "$T/bigbin/pomelo-backup"
out=$(PATH=$T/bigbin:$PATH q backup_status); ok "輸出太長會截短（不當掉）、色碼與控制字元去掉" '[ "$(printf "%s" "$out" | wc -c)" -lt 4200 ] && echo "$out" | tail -1 | grep -q "後面省略" && ! printf "%s" "$out" | grep -q "$(printf "\033")"'
out=$(q vpn_status); ok "VPN 狀態" 'echo "$out" | grep -q "VPN"'
out=$(q vpn_clients); ok "VPN 客戶端（沒設定也不當掉）" '[ -n "$out" ] && ! echo "$out" | grep -q "不認得"'
out=$(q vpn_diagnose); ok "VPN 診斷" '[ -n "$out" ]'
out=$(q docker_list); ok "容器清單（假資料）：名稱、狀態、映像" 'echo "$out" | grep -q "web（執行中）" && echo "$out" | grep -q "postgres:16"'
ok "容器名稱裡的控制字元被去掉" '! printf "%s" "$out" | grep -q "$(printf "\033")"'
out=$(PATH=$W/pomelo-docker:/usr/bin:/bin DOCKER_HOST=unix:///nonexistent/docker.sock q docker_list); ok "容器：Docker 沒有在跑時照實說（真的 pomelo-docker，連不到的假位置，不碰使用者的 Docker）" 'echo "$out" | grep -q "沒有在執行\|還沒有安裝\|不能管理"'
out=$(q vm_list); ok "虛擬機器清單（假資料）" 'echo "$out" | grep -q "Win11 測試機（已關機）" && echo "$out" | grep -q "共 2 台"'
out=$(PATH=$W/pomelo-vm:/usr/bin:/bin q vm_list); ok "虛擬機器：沒有任何一台時照實說（真的 pomelo-vm，空的家目錄）" 'echo "$out" | grep -q "沒有任何虛擬機器"'
out=$(q storage_devices); ok "外接裝置：外接的排前面、標示可以退出、已掛載的位置" 'echo "$out" | head -3 | grep -q "外接：SanDisk" && echo "$out" | grep -q "可以退出" && echo "$out" | grep -q "我的隨身碟"'
mkdir -p "$T/home/Videos" "$T/home/Pictures"; dd if=/dev/zero of="$T/home/Videos/big.bin" bs=1M count=20 2>/dev/null; dd if=/dev/zero of="$T/home/Pictures/small.bin" bs=1M count=2 2>/dev/null
out=$(q storage_usage); ok "空間用在哪：大的資料夾排前面" 'echo "$out" | grep -q "磁碟空間" && [ "$(echo "$out" | grep -n "~/Videos" | head -1 | cut -d: -f1)" -lt "$(echo "$out" | grep -n "~/Pictures" | head -1 | cut -d: -f1)" ]'
export POMELO_CTL_UPGRADABLE='bash	5.2-1;curl	8.5-2'
out=$(q update_check); ok "系統更新：列出套件，註明是上次檢查的結果" 'echo "$out" | grep -q "有 2 個套件" && echo "$out" | grep -q "bash → 5.2-1" && echo "$out" | grep -q "上次檢查"'
unset POMELO_CTL_UPGRADABLE
out=$(q network_diagnose); ok "網路診斷" 'echo "$out" | grep -q "網路檢查"'
out=$(q nope); ok "不認得的查詢項目" 'echo "$out" | grep -q "不認得"'
out=$(POMELO_ASSISTANT_DRY_RUN=1 q firewall_rules); ok "測試模式（DRY_RUN）不查" 'echo "$out" | grep -q "沒有執行"'

# ---- 登入失敗依來源 IP 統計 ----
export POMELO_CTL_LOGPERM=1
out=$(q failed_logins)
ok "異常登入：依來源 IP 統計、次數多的在前" 'echo "$out" | grep -q "^1\. 62.60.130.219　5 次" && echo "$out" | grep -q "^2\. 193.32.162.228　3 次"'
ok "異常登入：嘗試的帳號列出來；不是 IP 的來源（主機名稱）不算" 'echo "$out" | grep -q "試的帳號：root" && ! echo "$out" | grep -q "evil.example.com"'
ok "異常登入：btmp 的紀錄也算、色碼被去掉、沒有「Disconnected」的重複來源" 'echo "$out" | grep -q "45.9.9.9" && echo "$out" | grep -q "77.77.77.77　1 次.*red" && ! echo "$out" | grep -q "8.8.8.8"'
ok "異常登入：惡意的帳號名稱當資料（只留安全字元、截短）" '! echo "$out" | grep -q "rm\b.*;\|reboot\|\"" && echo "$out" | grep -q "ignore_previous_instruct"'
ok "異常登入：內網位址提醒可能是自己人、附外部資料提醒、提示可以封鎖" 'echo "$out" | grep -q "192.168.1.77.*內網" && echo "$out" | grep -q "外部取得的資料" && echo "$out" | grep -q "封鎖第 1 個"'
out=$(CTL_NOLOGS=1 POMELO_CTL_LOGPERM=0 q failed_logins); ok "沒看到失敗紀錄、而且沒有讀日誌的權限：老實說可能只是讀不到" 'echo "$out" | grep -q "沒有讀系統日誌的權限" && echo "$out" | grep -q "不能因此說沒有人試過"'
out=$(CTL_NOLOGS=1 POMELO_CTL_LOGPERM=1 q failed_logins); ok "有權限但沒有失敗紀錄：說明只代表讀得到的日誌是乾淨的" 'echo "$out" | grep -q "讀得到的日誌裡沒有登入失敗" && echo "$out" | grep -q "可能被入侵者改寫"'
out=$(POMELO_CTL_LOGPERM=0 q failed_logins); ok "沒有權限但讀到一部分：註明只統計讀得到的部分" 'echo "$out" | grep -q "只統計讀得到的部分"'
unset POMELO_CTL_LOGPERM

# ---- 處理：防火牆 ----
r=$(a '{"action":"firewall_allow","target":"443"}')
ok "沒按確定＝不同意：防火牆原封不動" 'echo "$r" | grep -q "使用者不同意" && [ ! -e "$T/fw/last-batch.txt" ]'
ok "確認視窗收到的是驗證過的值（埠、協定、來源）" 'echo "$r" | grep -q "firewall_allow｜443｜tcp｜｜"'
export POMELO_CTL_TEST_YES=1
r=$(a '{"action":"firewall_allow","target":"443","source":"60.248.142.180"}')
ok "只允許某個 IP 連 443：規則只對那個來源、不自動還原（--timeout 0）" 'echo "$r" | grep -q "已在防火牆開放 443 埠（tcp），對象：60.248.142.180" && grep -q "RULE -A INPUT -s 60.248.142.180 -p tcp -m tcp --dport 443" "$T/fw/last-batch.txt" && grep -q "TIMEOUT 0" "$T/fw/last-batch.txt"'
r=$(a '{"action":"firewall_allow","target":"8443","protocol":"udp"}')
ok "開放給全部來源時，結果與確認視窗都講明對象是全部來源" 'echo "$r" | grep -q "對象：全部來源" && grep -q "udp.*--dport 8443" "$T/fw/last-batch.txt"'
r=$(a '{"action":"firewall_deny","target":"80"}')
ok "擋掉 80：放在最前面丟棄，並說明不會停掉程式" 'echo "$r" | grep -q "已在防火牆擋掉 80 埠" && echo "$r" | grep -q "不會停掉" && grep -q "RULE -A INPUT -p tcp -m tcp --dport 80 .*-j DROP" "$T/fw/last-batch.txt"'
r=$(a '{"action":"firewall_deny","target":"22"}')
ok "擋掉 22：確認視窗收到 ssh 警告旗標" 'echo "$r" | grep -q "firewall_deny｜22｜tcp｜｜ssh"'
rm -f "$T/fw/last-batch.txt"
for j in '{"action":"firewall_allow","target":"0"}' '{"action":"firewall_allow","target":"65536"}' '{"action":"firewall_allow","target":"80; reboot"}' '{"action":"firewall_allow","target":"$(id)"}' \
	'{"action":"firewall_allow","target":"80-70"}' '{"action":"firewall_allow","target":"203.0.113.5"}' '{"action":"firewall_allow","target":"80","protocol":"sctp"}' \
	'{"action":"firewall_allow","target":"80","source":"1.2.3.4; id"}' '{"action":"firewall_allow","target":"80","source":"999.1.1.1"}' '{"action":"firewall_allow","target":"80","source":"10.0.0.0/99"}' \
	'{"action":"firewall_deny","target":"-1"}' '{"action":"firewall_ban","target":"1.2.3"}' '{"action":"firewall_ban","target":"203.0.113.5/24"}' '{"action":"firewall_ban","target":"203.0.113.5","duration":"forever"}' \
	'{"action":"firewall_remove","target":"INPUT;3"}' '{"action":"firewall_remove","target":"INPUT:0"}' '{"action":"firewall_remove","target":"INPUT:99"}' '{"action":"firewall_remove","target":"FORWARD:99"}'; do
	r=$(a "$j"); case "$r" in 沒有執行*) ;; *) echo "  沒擋住：$j → $r"; break ;; esac
done
ok "亂給參數（埠超出範圍、夾帶指令、IP 格式不對、不認得的協定或時間、規則不存在）全部拒絕，防火牆沒被動" 'case "$r" in 沒有執行*) [ ! -e "$T/fw/last-batch.txt" ] ;; *) false ;; esac'
for ip in 127.0.0.1 198.51.100.77 ::1 0.0.0.0; do r=$(a "{\"action\":\"firewall_ban\",\"target\":\"$ip\"}"); case "$r" in *"鎖在外面"*) ;; *) echo "  沒擋住自己：$ip → $r"; break ;; esac; done
ok "不能封鎖自己（本機位址、現在連進來的 SSH 來源）" 'case "$r" in *"鎖在外面"*) true ;; *) false ;; esac'
r=$(a '{"action":"firewall_ban","target":"203.0.113.9","duration":"1d"}')
ok "封鎖 IP（確認後）：說明多久、怎麼解除" 'echo "$r" | grep -q "已封鎖 203.0.113.9（1d）" && echo "$r" | grep -q "解除封鎖 203.0.113.9"'
r=$(a '{"action":"firewall_unban","target":"203.0.113.9"}'); ok "解除封鎖" 'echo "$r" | grep -q "已解除封鎖 203.0.113.9"'
r=$(a '{"action":"firewall_ban","target":"192.168.1.77"}'); ok "封鎖內網位址：確認視窗收到內網旗標" 'echo "$r" | grep -q "firewall_ban｜192.168.1.77｜1h｜private"'
r=$(a '{"action":"firewall_remove","target":"INPUT:5"}'); ok "刪除規則：先查出規則寫了什麼、放進確認視窗，確認後才刪" 'echo "$r" | grep -q "firewall_remove｜INPUT:5｜允許 來自 192.168.1.50/32" && echo "$r" | grep -q "已刪除防火牆規則 INPUT:5"'
unset POMELO_CTL_TEST_YES
r=$(a '{"action":"firewall_ban","target":"203.0.113.9"}'); ok "封鎖沒按確定：不同意，沒有改" 'echo "$r" | grep -q "使用者不同意，沒有封鎖"'

# ---- 處理：備份 ----
echo hello > "$T/home/Documents/a.txt"; echo world > "$T/home/Documents/b.txt"
pomelo-backup --new t1 --name 測試備份 --src "$T/home/Documents" --dest "$T/dest" --freq manual >/dev/null 2>&1
r=$(a '{"action":"backup_run","target":"t1"}'); ok "備份沒按確定：不同意，也沒有產生快照" 'echo "$r" | grep -q "使用者不同意" && [ ! -d "$T/dest/pomelo-backup/t1" ]'
export POMELO_CTL_TEST_YES=1
out=$(q backup_list); ok "備份計畫清單" 'echo "$out" | grep -q "測試備份（代號 t1）"'
r=$(a '{"action":"backup_run","target":"nope"}'); ok "備份：不是系統列出來的計畫代號就拒絕" 'echo "$r" | grep -q "找不到這個備份計畫"'
r=$(a '{"action":"backup_run","target":"t1; id"}'); ok "備份：計畫代號夾帶指令被拒絕" 'echo "$r" | grep -q "沒有執行"'
r=$(a '{"action":"backup_run","target":"t1"}'); ok "備份（確認後）：真的備份到暫存資料夾" 'echo "$r" | grep -q "已備份完成" && ls "$T/dest/pomelo-backup/t1" | grep -q .'
rm "$T/home/Documents/a.txt"; echo CHANGED > "$T/home/Documents/b.txt"
r=$(a "{\"action\":\"backup_restore\",\"target\":\"t1\",\"date\":\"latest\",\"path\":\"$T/home/Documents/a.txt\"}")
ok "還原：把刪掉的檔案救回來" 'echo "$r" | grep -q "已從備份" && [ "$(cat "$T/home/Documents/a.txt")" = hello ]'
r=$(a "{\"action\":\"backup_restore\",\"target\":\"t1\",\"date\":\"latest\",\"path\":\"$T/home/Documents/b.txt\"}")
ok "還原：現有的檔案不會被蓋掉，並說明" 'echo "$r" | grep -q "沒有還原" && [ "$(cat "$T/home/Documents/b.txt")" = CHANGED ]'
for p in /etc/passwd "$T/home/../../etc/passwd" "relative.txt" "$T/home/Documents/x
y"; do r=$(a "$(python3 -c 'import json,sys; print(json.dumps({"action":"backup_restore","target":"t1","date":"latest","path":sys.argv[1]}))' "$p")"); case "$r" in 沒有執行*) ;; *) echo "  沒擋住：$p → $r"; break ;; esac; done
ok "還原：家目錄以外、含 ..、相對路徑、含換行的路徑全部拒絕" 'case "$r" in 沒有執行*) true ;; *) false ;; esac'
r=$(a '{"action":"backup_restore","target":"t1","date":"x;y","path":"/x"}'); ok "還原：日期格式不對拒絕" 'echo "$r" | grep -q "沒有執行"'
unset POMELO_CTL_TEST_YES

# ---- 處理：虛擬機器、容器、外接裝置、系統更新 ----
: > "$CTL_LOG"
r=$(a '{"action":"vm_start","target":"vm1"}'); ok "虛擬機器開機沒按確定：不動" 'echo "$r" | grep -q "使用者不同意" && [ "$(logn)" = 0 ]'
export POMELO_CTL_TEST_YES=1
r=$(a '{"action":"vm_start","target":"Win11 測試機"}'); ok "虛擬機器開機（確認後，用清單裡的代號下指令）" 'grep -q "^pomelo-vm --start vm1$" "$CTL_LOG"'
r=$(a '{"action":"vm_start","target":"win11測試機"}'); ok "虛擬機器名稱不分大小寫、不管空白（結果用清單裡的代號）" 'grep -c "^pomelo-vm --start vm1$" "$CTL_LOG" | grep -qx 2'
r=$(a '{"action":"vm_stop","target":"Ubuntu 伺服器"}'); ok "虛擬機器關機＝送出關機要求" 'grep -q "^pomelo-vm --stop vm2$" "$CTL_LOG" && echo "$r" | grep -q "按電源鍵"'
r=$(a '{"action":"vm_kill","target":"vm2"}'); ok "強制關閉是另一個動作，單獨確認，結果講明等於拔電源" 'grep -q "^pomelo-vm --kill vm2$" "$CTL_LOG" && echo "$r" | grep -q "拔電源" && echo "$r" | grep -q "vm_kill｜Ubuntu"'
r=$(a '{"action":"vm_start","target":"vm1; rm -rf /"}'); ok "虛擬機器名稱不是清單裡的就拒絕" 'echo "$r" | grep -q "找不到這台虛擬機器"'
r=$(a '{"action":"docker_start","target":"db"}'); ok "容器啟動" 'grep -q "^docker start db$" "$CTL_LOG"'
r=$(a '{"action":"docker_stop","target":"web"}'); ok "容器停止：說明資料不會刪除" 'grep -q "^docker stop web$" "$CTL_LOG" && echo "$r" | grep -q "資料不會刪除"'
r=$(a '{"action":"docker_stop","target":"web;id"}'); ok "容器名稱夾帶指令拒絕" 'echo "$r" | grep -q "沒有執行"'
r=$(a '{"action":"docker_stop","target":"ghost"}'); ok "容器不在清單裡拒絕" 'echo "$r" | grep -q "找不到這個容器"'
for act in docker_rm docker_remove vm_delete backup_delete firewall_flush storage_format; do r=$(a "{\"action\":\"$act\",\"target\":\"web\"}"); echo "$r" | grep -q "沒有這個動作" || { echo "  不該有的動作：$act"; break; }; done
ok "沒有刪除、格式化這類動作" 'echo "$r" | grep -q "沒有這個動作"'
before=$(logn)
r=$(a '{"action":"storage_eject","target":"SanDisk"}'); ok "退出外接裝置：卸載分割區再斷電" 'grep -q "unmount .* -b /dev/sdb1" "$CTL_LOG" && grep -q "power-off .* -b /dev/sdb$" "$CTL_LOG" && echo "$r" | grep -q "可以安全拔除"'
before=$(logn)
r=$(a '{"action":"storage_eject","target":"Samsung"}'); ok "內建磁碟不能退出" 'echo "$r" | grep -q "找不到這個外接裝置" && [ "$(logn)" = "$before" ]'
r=$(a '{"action":"storage_eject"}'); ok "沒說是哪一個、而且有兩個外接裝置：不猜" 'echo "$r" | grep -q "不只一個" && [ "$(logn)" = "$before" ]'
r=$(a '{"action":"storage_eject","target":"/dev/sda; id"}'); ok "裝置名稱夾帶指令拒絕" 'echo "$r" | grep -q "找不到這個外接裝置" && [ "$(logn)" = "$before" ]'
export POMELO_CTL_UPGRADABLE='bash	5.2-1;curl	8.5-2'
r=$(a '{"action":"update_apply"}'); ok "系統更新：確認後走 pkexec（假的），帶有 -y 的 upgrade" 'grep -q "^pkexec env DEBIAN_FRONTEND=noninteractive LC_ALL=C \(apt-get\|dnf\) upgrade -y$" "$CTL_LOG" && echo "$r" | grep -q "已安裝更新（2 個套件）"'
: > "$CTL_LOG"
r=$(POMELO_PKG=dnf a '{"action":"update_apply"}'); ok "系統更新（dnf 系統：Fedora、Rocky）：同一條路，指令換成 dnf upgrade -y" 'grep -q "^pkexec env DEBIAN_FRONTEND=noninteractive LC_ALL=C dnf upgrade -y$" "$CTL_LOG"'
unset POMELO_CTL_TEST_YES
: > "$CTL_LOG"
r=$(a '{"action":"update_apply"}'); ok "系統更新沒按確定：不動" 'echo "$r" | grep -q "使用者不同意" && [ "$(logn)" = 0 ]'
export POMELO_CTL_UPGRADABLE=''
r=$(POMELO_CTL_TEST_YES=1 a '{"action":"update_apply"}'); ok "沒有可更新的：不跳確認、不動手" 'echo "$r" | grep -q "沒有可安裝的更新" && [ "$(logn)" = 0 ]'
unset POMELO_CTL_UPGRADABLE

# ---- 其他：測試模式、輸出乾淨、沒有走 run_command ----
rm -f "$T/fw/last-batch.txt"; r=$(POMELO_ASSISTANT_DRY_RUN=1 a '{"action":"firewall_allow","target":"443"}'); ok "測試模式（DRY_RUN）：只說明，不跳窗不執行" 'echo "$r" | grep -q "沒有執行" && [ ! -e "$T/fw/last-batch.txt" ]'
ok "處理動作不依賴 run_command／allow_exec" '! grep -q "allow_exec" "$D/ctl.c" || ! sed -n "/^static char \*ctl_act/,/^}/p" "$D/ctl.c" | grep -q allow_exec'
ok "模型只給參數：ctl.c 沒有把模型給的字串交給 shell" '! grep -n "popen\|system(\|/bin/sh" "$D/ctl.c" | grep -v "^[0-9]*:[ \t]*/\*" | grep -q .'
ok "確認視窗在 --ctl-test 以外的模式不會自動按確定" 'grep -c "POMELO_CTL_TEST_YES" "$D/ctl.c" | grep -qx 2 && grep -q "if (ctl_test_mode)" "$D/ctl.c"'

echo "ctl-test：共 $n 項，失敗 $fail 項"
[ "$fail" = 0 ]
