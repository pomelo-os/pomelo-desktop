#!/bin/sh
# 詳情、處理程序、模型、說明、設定（單張 NVIDIA 卡＋Intel，假 Ollama 與 llama-server）
. "$(dirname "$0")/gui-run.sh"
gui_xvfb
export SHOTS=$HERE/shots POMELO_FAKE=one
sh $HERE/test/fake/make-fake.sh $T/ft intel >/dev/null
$HERE/test/fake/fake-services.py --ollama 21434 --llama 18080 --sock $T/ll.sock >/dev/null 2>&1 & SV=$!
sleep 1
export CFGLINES="gpu.ollama_manage = 1"
gui_start
gui_click 450 250 1 1.2
xdotool mousemove 1100 300; sleep 9
gui_shot 02-detail-hover
xdotool mousemove 700 500; for i in 1 2 3 4 5 6 7 8; do xdotool click 5; done; sleep 0.8
gui_shot 02-detail-fields
gui_click 90 130 1 1.5
gui_shot 03-processes
gui_click 600 145 1 0.8
gui_shot 03-processes-expanded
gui_click 600 260 3 0.8
gui_shot 03-processes-menu
xdotool key Escape; sleep 0.8; gui_click 1100 700 1 0.5
gui_click 90 168 1 4
gui_shot 04-models
gui_click 600 540 1 1.5
gui_shot 04-models-expanded
gui_click 90 206 1 1
gui_shot 05-guide-ok
gui_click 90 252 1 1
gui_shot 06-settings
xdotool mousemove 700 500; for i in 1 2 3 4 5 6 7 8 9 10 11 12; do xdotool click 5; done; sleep 0.8
gui_shot 06-settings-bottom
gui_stop
# 沒有權限看到全部處理程序
( export POMELO_FAKE=noperm; unset CFGLINES; gui_start; gui_click 90 130 1 1.5; gui_shot 03-processes-noperm; gui_stop )
kill $SV 2>/dev/null
gui_end
