#!/bin/sh
# 各情境截圖（假 NVML、假 nvidia-smi、假 sysfs、真實主機）
. "$(dirname "$0")/gui-run.sh"
gui_xvfb
export SHOTS=$HERE/shots
FAKEBIN=$HERE/test/fake
scen() { # 名稱 fake-tree參數（空白分隔） 
	sh $HERE/test/fake/make-fake.sh $T/ft $2 >/dev/null
}
# 1. 單張正常
( export POMELO_FAKE=one; scen x "intel"; gui_start; gui_shot 01-overview-ok; gui_stop )
# 2. 警示：過熱、顯示記憶體快滿、降頻
( export POMELO_FAKE=hot; scen x "intel"; gui_start; xdotool mousemove 700 500; xdotool click 5; xdotool click 5; xdotool click 5; xdotool click 5; sleep 0.8; gui_shot 01-overview-alert-bottom; xdotool click 4; xdotool click 4; xdotool click 4; xdotool click 4; xdotool click 4; xdotool click 4; sleep 0.8; gui_shot 01-overview-alert; gui_stop )
# 3. 八張卡
( export POMELO_FAKE=eight; scen x ""; gui_start; gui_shot 01-overview-eight; xdotool mousemove 700 500; for i in 1 2 3 4 5 6 7 8 9 10; do xdotool click 5; done; sleep 0.8; gui_shot 01-overview-eight-bottom; gui_stop )
# 4. 有驅動沒裝置：NVML 初始化成功但 0 張（用 nodriver 代替）＋ nvidia-smi 無法通訊＋PCI 有 NVIDIA 卡
( export POMELO_FAKE=nodriver POMELO_FAKE_SMI=nocomm PATH=$FAKEBIN:$PATH; scen x "nvidia-nodrv"; gui_start; gui_shot 07-nodriver-overview; gui_click 90 206 1 1; gui_shot 07-nodriver-guide; gui_stop )
# 5. nouveau
( export POMELO_FAKE=nodriver PATH=$FAKEBIN/nosmi:$PATH POMELO_GPU_SMI=/nonexistent; scen x "nouveau"; gui_start; gui_click 90 206 1 1; gui_shot 07-nouveau-guide; gui_stop )
# 6. 真實開發主機（唯讀）：真的 /sys、真的 nvidia-smi（無法通訊）
( unset POMELO_GPU_SYSFS POMELO_GPU_PROC POMELO_GPU_NVML POMELO_GPU_OLLAMA POMELO_GPU_SOCKS; export POMELO_GPU_NVML=; WAIT=7 gui_start; gui_shot 08-real-overview; gui_click 90 206 1 1; gui_shot 08-real-guide; gui_stop )
# 7. nvidia-smi 路徑（沒有 NVML）
( export POMELO_GPU_NVML=/nonexistent POMELO_FAKE_SMI=two POMELO_GPU_SMI=$FAKEBIN/nvidia-smi; scen x ""; gui_start; gui_shot 09-smi-overview; gui_stop )
gui_end
