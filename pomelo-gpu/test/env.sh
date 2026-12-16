# 測試環境：全部指到暫存區，不碰真實設定（source 這個檔）
T=${PG_TEST_TMP:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad}
HERE=${HERE:-/home/pake/wm/pomelo-gpu}
export HOME=$T/ft/home XDG_CONFIG_HOME=$T/cfg XDG_DATA_HOME=$T/ft/home/.local/share XDG_RUNTIME_DIR=$T/run
export POMELO_GPU_SYSFS=$T/ft/sys POMELO_GPU_PROC=$T/ft/proc
export POMELO_GPU_NVML=$HERE/test/fake/libnvidia-ml.so.1
export POMELO_GPU_OLLAMA=21434 POMELO_GPU_SOCKS=$T/ll.sock
export LD_LIBRARY_PATH=/home/pake/wm/libpomelo POMELO_I18N_DIR=${POMELO_I18N_DIR:-/home/pake/wm/libpomelo/i18n}
mkdir -p $XDG_CONFIG_HOME/pomelo $XDG_DATA_HOME $XDG_RUNTIME_DIR
