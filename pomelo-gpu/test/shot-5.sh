. "$(dirname "$0")/gui-run.sh"
gui_xvfb
export SHOTS=$HERE/shots
( unset POMELO_GPU_SYSFS POMELO_GPU_PROC POMELO_GPU_NVML POMELO_GPU_OLLAMA POMELO_GPU_SOCKS; export POMELO_GPU_NVML=; WAIT=8 gui_start; gui_shot 08-real-overview; gui_click 90 206 1 1; gui_shot 08-real-guide; gui_stop )
TREE_I18N=${I18N_TREE:-/home/pake/wm/libpomelo/i18n}
( export POMELO_FAKE=nodriver POMELO_GPU_SMI=/nonexistent POMELO_I18N_DIR=$TREE_I18N; sh $HERE/test/fake/make-fake.sh $T/ft nvidia-nodrv >/dev/null 2>&1; gui_start --page guide; gui_click 1058 360 1 0.8; gui_shot 14-guide-fedora; gui_click 992 360 1 0.8; gui_shot 14-guide-debian; gui_click 1130 360 1 0.8; gui_shot 14-guide-rocky; gui_stop )
gui_end
