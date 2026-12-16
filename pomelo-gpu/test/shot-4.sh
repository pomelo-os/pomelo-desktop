#!/bin/sh
# AMD／Intel／虛擬顯卡版面、深色、各語言（德／俄／日／英）、驅動說明的發行版切換
. "$(dirname "$0")/gui-run.sh"
gui_xvfb
export SHOTS=$HERE/shots
I18N=${I18N_TREE:-/home/pake/wm/libpomelo/i18n}
sh $HERE/test/fake/make-fake.sh $T/ft amd intel vm >/dev/null
$HERE/test/fake/fake-services.py --ollama 21434 --llama 18080 --sock $T/ll.sock >/dev/null 2>&1 & SV=$!
sleep 1
# AMD＋Intel＋虛擬顯示卡（沒有 NVIDIA）
( export POMELO_GPU_NVML=/nonexistent POMELO_GPU_SMI=/nonexistent; gui_start; gui_shot 11-amd-intel-vm; gui_click 450 250 1 1; sleep 4; gui_shot 11-amd-detail; gui_stop )
sh $HERE/test/fake/make-fake.sh $T/ft intel >/dev/null
# 深色：總覽、詳情、模型
( export POMELO_FAKE=four DARK=1; sh $HERE/test/fake/make-fake.sh $T/ft intel >/dev/null; gui_start; gui_shot 12-dark-overview; gui_click 450 250 1 1; sleep 5; gui_shot 12-dark-detail; gui_click 90 168 1 3; gui_shot 12-dark-models; gui_stop )
# 各語言：總覽（有警示）、模型頁、驅動說明
for L in de:de_DE ru:ru_RU ja:ja_JP en:en_US th:th_TH; do
  code=${L%%:*}; loc=${L##*:}
  ( export POMELO_FAKE=hot POMELO_I18N_DIR=$I18N LANGUAGE=$code LANG=$loc.UTF-8; gui_start; gui_shot 13-lang-$code-overview; xdotool mousemove 700 500; for i in 1 2 3 4 5 6; do xdotool click 5; done; sleep 0.8; gui_shot 13-lang-$code-alerts; gui_click 90 168 1 3; gui_shot 13-lang-$code-models; gui_stop )
done
# 驅動說明：各發行版（假 NVIDIA 沒驅動、PATH 沒有 nvidia-smi）
( export POMELO_FAKE=nodriver POMELO_GPU_SMI=/nonexistent POMELO_I18N_DIR=$I18N; sh $HERE/test/fake/make-fake.sh $T/ft nvidia-nodrv >/dev/null; gui_start --page guide; gui_shot 14-guide-nodriver-nosmi; gui_click 1058 360 1 0.8; gui_shot 14-guide-fedora; gui_click 992 360 1 0.8; gui_shot 14-guide-debian; gui_stop )
kill $SV 2>/dev/null
gui_end
