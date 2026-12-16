#!/bin/sh
# 線上大腦的端對端測試：用本機的假服務（fake-online.py，模擬 OpenAI 相容與 Anthropic，含串流、工具呼叫、401／429／500、逾時），
# 不會連到任何真正的服務，也不需要真的 API 金鑰。用法：otest.sh   （要有 python3、curl；不碰你真正的設定與金鑰）
W=$(cd "$(dirname "$0")/.." && pwd); D=$W/pomelo-assistant; A=$D/pomelo-assistant
T=$(mktemp -d); PORT=${OTEST_PORT:-18081}; OK=sk-test-OPENAIKEY1234567890; AK=sk-ant-test-ANTHKEY1234567890
python3 "$D/fake-online.py" "$PORT" "$T/fake.log" & SRV=$!
trap 'kill $SRV 2>/dev/null; rm -rf "$T"' EXIT
sleep 1
export HOME=$T/home XDG_CONFIG_HOME=$T/home/.config XDG_DATA_HOME=$T/home/.local/share LD_LIBRARY_PATH=$W/libpomelo POMELO_I18N_DIR=$W/libpomelo/i18n LANG=zh_TW.UTF-8 POMELO_ASSISTANT_DRY_RUN=1
unset DISPLAY WAYLAND_DISPLAY; mkdir -p "$HOME/Documents" "$XDG_CONFIG_HOME/pomelo/assistant-keys"; chmod 700 "$XDG_CONFIG_HOME/pomelo/assistant-keys"
printf '%s\n' "$OK" > "$XDG_CONFIG_HOME/pomelo/assistant-keys/openai"; printf '%s\n' "$AK" > "$XDG_CONFIG_HOME/pomelo/assistant-keys/anthropic"; chmod 600 "$XDG_CONFIG_HOME/pomelo/assistant-keys/"*
echo x > "$HOME/Documents/note.txt"
conf() { printf 'assistant.brain=online\nassistant.online.consent=1\nassistant.online.provider=%s\nassistant.online.base.%s=http://127.0.0.1:%s%s\nassistant.online.timeout=5\n%s\n' "$1" "$1" "$PORT" "$2" "$3" > "$XDG_CONFIG_HOME/pomelo/settings.conf"; }
fail=0; n=0
ok() { n=$((n+1)); if eval "$2"; then echo "通過：$1"; else echo "失敗：$1"; fail=$((fail+1)); fi; }
chat() { timeout 60 "$A" --chat-test "$@" 2>&1; }
for p in "openai /v1 assistant.online.stream=1" "openai /v1 assistant.online.stream=0" "anthropic /anth/v1 assistant.online.stream=1" "anthropic /anth/v1 assistant.online.stream=0"; do
	set -- $p; conf "$1" "$2" "$3"
	ok "$1 串流=${3#*=}：連線測試" '"$A" --online-test | grep -q "連線成功"'
	out=$(chat '請問為什麼天空是藍色的' '[tool:system_info {"what":"uptime"}][tool:list_dir {"path":"~/Documents"}]')
	ok "$1 串流=${3#*=}：一般聊天" 'echo "$out" | grep -q "我是假的線上大腦"'
	ok "$1 串流=${3#*=}：工具迴圈（兩個唯讀工具，結果回到模型）" 'echo "$out" | grep -q "完成：已開機" && echo "$out" | grep -q "note.txt"'
	ok "$1 串流=${3#*=}：標示已傳送給線上服務" 'echo "$out" | grep -q "已傳送給線上服務"'
done
conf openai /v1 ''
ok "401（金鑰不對）" 'chat "[err401] a" | grep -q "金鑰不對"'
ok "429（額度）" 'chat "[err429] a" | grep -q "額度用完"'
ok "500（服務商問題）" 'chat "[err500] a" | grep -q "暫時出了問題"'
ok "逾時（5 秒）" 'chat "[slow] a" | grep -q "逾時"'
ok "400 的錯誤訊息裡看不到金鑰" '! chat "[bad400] a" | grep -q "OPENAIKEY"'
ok "沒有確認視窗就不執行指令（預設沒開 run_command）" 'chat "[tool:run_command {\"command\":\"id\"}]" | grep -q "沒有開啟"'
printf 'assistant.allow_exec=1\n' >> "$XDG_CONFIG_HOME/pomelo/settings.conf"
ok "開了執行指令：仍要先跳確認（測試模式只印出會做的事）" 'chat "[tool:run_command {\"command\":\"id\"}]" | grep -q "會先跳確認視窗"'
ok "沒有 DISPLAY 時讀檔的確認叫不出來＝不同意" 'chat "[tool:read_text_file {\"path\":\"~/Documents/note.txt\"}]" | grep -q "不同意"'
ok "金鑰沒有被送進請求內容、請求內只有時間附註" '! grep -q "\"body_has_key\": true" "$T/fake.log"'
ok "每個請求的金鑰標頭都對" '! grep -q "\"key_ok\": false" "$T/fake.log"'
ok "金鑰檔權限 0600" '[ "$(stat -c %a "$XDG_CONFIG_HOME/pomelo/assistant-keys/openai")" = 600 ] && ! grep -rq OPENAIKEY "$XDG_CONFIG_HOME/pomelo/settings.conf"'
ok "http 只准本機與內網" 'printf "assistant.brain=online\nassistant.online.consent=1\nassistant.online.base.openai=http://example.com/v1\n" > "$XDG_CONFIG_HOME/pomelo/settings.conf"; "$A" --online-test | grep -q "只有 https"'
# ---- 主機醫生處理（hostdoc.c）：線上大腦能呼叫 host_doctor／host_fix；假根目錄、沒有畫面＝確認叫不出來＝不同意，所以什麼都不會被改 ----
mkdir -p "$T/hroot/etc" "$T/hroot/proc" "$T/hchk"; echo "x:x:$(id -u):$(id -g)::/h:/bin/bash" > "$T/hroot/etc/passwd"; touch "$T/hroot/etc/nologin"
conf openai /v1 'assistant.online.stream=0'; export POMELO_DOCTOR_ROOT="$T/hroot" POMELO_CHECK_ROOT="$T/hchk"
out=$(chat '[tool:host_fix {"id":"1"}]')
ok "主機醫生：還沒診斷就要處理：拒絕（方案只能來自診斷）" 'echo "$out" | grep -q "找不到可以處理的方案"'
out=$(chat '[tool:host_doctor {"topic":"login"}]')
ok "主機醫生：host_doctor 診斷登入問題（發現＋建議），結果直接顯示給使用者、不再傳給線上服務" 'echo "$out" | grep -q "已檢查完成（登入問題）" && echo "$out" | grep -q "/etc/nologin" && ! echo "$out" | grep -q "已傳送給線上服務"'
unset POMELO_DOCTOR_ROOT POMELO_CHECK_ROOT
# ---- 知識庫（kb.c）：問 Pomelo 本身的問題先查說明文件、查不到直接拒答；線上大腦碰不到使用者自己的資料夾 ----
export POMELO_KB_DIR="$T/kb" XDG_CACHE_HOME="$T/cache"; mkdir -p "$POMELO_KB_DIR" "$HOME/Notes"
cp "$D/kb/faq.md" "$W/docs/防火牆.md" "$W/docs/備份.md" "$POMELO_KB_DIR/"
printf '# 私人筆記\n\n私人筆記暗號：我的防火牆怎麼開啟，記得先在筆記裡寫下 secret-7788，防火牆設定的步驟全部寫在這裡。\n' > "$HOME/Notes/secret.md"
conf openai /v1 'assistant.online.stream=0'; printf 'assistant.kb.user=1\nassistant.kb.user_dir=~/Notes\n' >> "$XDG_CONFIG_HOME/pomelo/settings.conf"
: > "$T/fake.log"
out=$(chat 'Pomelo 的防火牆怎麼開啟')
ok "KB：問 Pomelo 的功能：附上知識庫資料再問線上大腦" 'grep -q "\"kb_in_last_user\": true" "$T/fake.log" && echo "$out" | grep -q "我是假的線上大腦"'
ok "KB：線上大腦的請求裡沒有使用者自己資料夾的內容（就算設定裡打開了）" '! grep -q "\"body_has_private\": true" "$T/fake.log"'
ok "KB：本機大腦（-u）查得到使用者自己的資料夾" '"$A" --kb-test -u -q "我的防火牆怎麼開啟" | grep -q "secret"'
ok "KB：官方資料這邊的 -q（沒有 -u）不含使用者的資料夾" '! "$A" --kb-test -q "Pomelo 的防火牆怎麼開啟" | grep -q "secret"'
: > "$T/fake.log"
out=$(chat 'Pomelo 有沒有內建 Photoshop')
ok "KB：問不存在的功能：程式直接回「找不到」" 'echo "$out" | grep -q "說明文件裡找不到"'
ok "KB：拒答時完全沒有呼叫線上服務" '! grep -q "Photoshop" "$T/fake.log"'
out=$(chat '幫我開防火牆')
ok "KB：叫小柚做事的句子不會被當成問答攔下來" '! echo "$out" | grep -q "說明文件裡找不到"'
out=$(chat '[tool:kb_search {"query":"防火牆 開啟"}]')
ok "KB：kb_search 工具（線上）回傳說明文件的段落、不含使用者的資料夾" 'echo "$out" | grep -q "知識庫搜尋結果" && ! echo "$out" | grep -q "secret-7788" && grep -q "kb_search" "$T/fake.log"'
printf 'assistant.kb=0\n' >> "$XDG_CONFIG_HOME/pomelo/settings.conf"
out=$(chat 'Pomelo 有沒有內建 Photoshop')
ok "KB：assistant.kb=0 關閉後不攔" '! echo "$out" | grep -q "說明文件裡找不到"'
# ---- 文件、試算表、簡報（doctools.c）：線上大腦能呼叫 doc_* 工具；沒有畫面＝確認叫不出來＝不同意；讀內容給線上服務前要先確認 ----
rm -f "$XDG_CONFIG_HOME/pomelo/settings.conf"; conf openai /v1 ''
: > "$T/fake.log"
POMELO_ASSISTANT_DRY_RUN=0 POMELO_DOC_TEST_YES=1 "$A" --doc-test doc_create '{"kind":"document","name":"線上測試","content":"機密的內容ABC"}' >/dev/null 2>&1
out=$(chat '[tool:doc_read {"path":"線上測試.docx"}]')
ok "文件：線上大腦讀文件要先確認；沒有畫面＝不同意，內容沒有傳給線上服務" 'echo "$out" | grep -q "不同意把這份文件的內容傳給線上服務" && ! grep -q "機密的內容ABC" "$T/fake.log"'
out=$(chat '[tool:doc_edit {"path":"線上測試.docx","op":"append","text":"線上加的"}]')
ok "文件：線上大腦編輯（測試模式）：先跳確認視窗才會做、檔案沒動" 'echo "$out" | grep -q "會先跳確認視窗，同意後修改" && ! unzip -p "$HOME/Documents/線上測試.docx" word/document.xml | grep -q "線上加的"'
out=$(chat '[tool:doc_edit {"path":"/etc/passwd","op":"append","text":"x"}]')
ok "文件：線上大腦給系統路徑：拒絕" 'echo "$out" | grep -q "基於安全"'
out=$(chat '[tool:doc_trash {"path":"線上測試.docx"}]')
ok "文件：線上大腦刪除（測試模式）：只會先跳確認，檔案還在" 'echo "$out" | grep -q "會先跳確認視窗，同意後把" && [ -f "$HOME/Documents/線上測試.docx" ]'
out=$(chat '[tool:doc_create {"kind":"document","name":"線上建立","content":"x"}]')
ok "文件：線上大腦建立（測試模式）：先跳確認視窗、沒有建出檔案" 'echo "$out" | grep -q "會先跳確認視窗，同意後建立文件" && [ ! -e "$HOME/Documents/線上建立.docx" ]'
ok "文件：六個 doc_ 工具的說明有送給線上服務（JSON 合法）" 'for t in doc_open doc_read doc_edit doc_create doc_trash doc_restore; do grep -q "\"$t\"" "$T/fake.log" || exit 1; done'
# ---- 查詢與處理 Pomelo 各功能（ctl.c）：pomelo_query／pomelo_act ----
out=$(chat '[tool:pomelo_query {"item":"vm_list"}]')
ok "查詢：線上大腦呼叫 pomelo_query（測試模式只說明）、標示已傳送給線上服務" 'echo "$out" | grep -q "會唯讀地查詢：vm_list" && echo "$out" | grep -q "已傳送給線上服務"'
out=$(chat '[tool:pomelo_act {"action":"firewall_allow","target":"443"}]')
ok "處理：線上大腦要開放 443（測試模式）：先跳確認視窗才會做" 'echo "$out" | grep -q "會先跳確認視窗，同意後：開放 443/tcp"'
out=$(POMELO_ASSISTANT_DRY_RUN=0 chat '[tool:pomelo_act {"action":"firewall_allow","target":"443"}]')
ok "處理：沒有畫面＝確認視窗叫不出來＝不同意，防火牆沒被動（不依賴「允許執行指令」）" 'echo "$out" | grep -q "使用者不同意，沒有改防火牆"'
out=$(POMELO_ASSISTANT_DRY_RUN=0 chat '[tool:pomelo_act {"action":"firewall_allow","target":"80; reboot"}]')
ok "處理：線上大腦給不合法的參數：程式端拒絕" 'echo "$out" | grep -q "沒有執行：埠要是"'
out=$(POMELO_ASSISTANT_DRY_RUN=0 chat '[tool:pomelo_act {"action":"docker_rm","target":"web"}]')
ok "處理：沒有刪除類的動作" 'echo "$out" | grep -q "沒有這個動作"'
ok "查詢與處理：兩個工具的說明有送給線上服務（JSON 合法）" 'for t in pomelo_query pomelo_act; do grep -q "\"$t\"" "$T/fake.log" || exit 1; done'
# 0.42 開文件並寫進去：模型只呼叫 doc_create 時，使用者說了「開啟」就由程式接著開（確認視窗只在建立那一步）；沒說開啟就不開；建立被拒絕就不開
out=$(chat '請建立一份文件然後開啟 [tool:doc_create {"kind":"document","name":"zzopen","title":"zzopen","content":"你好"}]')
ok "建文件並開啟：模型只呼叫 doc_create，程式接著開啟（測試模式只說明）" 'echo "$out" | grep -q "建好之後會接著用小柚文書開啟它"'
out=$(chat '請建立一份文件 [tool:doc_create {"kind":"document","name":"zzopen","title":"zzopen","content":"你好"}]')
ok "建文件沒說開啟：不開" '! echo "$out" | grep -q "接著用小柚文書開啟"'
out=$(POMELO_ASSISTANT_DRY_RUN=0 chat '請建立一份文件然後開啟 [tool:doc_create {"kind":"document","name":"zzopen","title":"zzopen","content":"你好"}]')
ok "建文件並開啟：沒有畫面＝確認視窗叫不出來＝不同意，沒建立也不開啟" 'echo "$out" | grep -q "使用者不同意" && ! echo "$out" | grep -q "已用小柚文書開啟" && [ -z "$(ls "$HOME/Documents" | grep zzopen)" ]'
echo "共 $n 項，失敗 $fail 項"; exit $((fail>0))
