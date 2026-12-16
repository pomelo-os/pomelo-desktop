#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 在 Xvfb 啟動 pomelo-packets（用合成資料）並截圖。用法：shot.sh 名稱 [參數…]
# 環境：DISPLAY_NUM（預設 270）DARK=1 LANG_EN=1（或 LANGUAGE=de 等）NOTICE=1（保留使用須知，不預先同意）ACTIONS=（PK_TEST_ACTIONS）WAIT（秒）
NAME=$1; shift
D=${DISPLAY_NUM:-270}
export DISPLAY=:$D
HERE=$(cd "$(dirname "$0")/.." && pwd)
DATA=${DATA:-/home/pake/.tmp/claude-1000/-home-pake-wm/21840f37-362f-43ef-8f1b-4aa1c1be81df/scratchpad/pkhome}
SIZE=${SIZE:-1280x830}
Xvfb :$D -screen 0 ${SIZE}x24 >/dev/null 2>&1 &
XP=$!
sleep 1.2
export XDG_DATA_HOME=$DATA/data XDG_CONFIG_HOME=$DATA/conf HOME=$DATA POMELO_BACKEND=x11 POMELO_PACKETS_HELPER=${POMELO_PACKETS_HELPER:-$HERE/pomelo-packets-helper}
[ -n "$LANG_EN" ] && export POMELO_I18N_DIR=$HERE/i18n LANGUAGE=en LANG=en_US.UTF-8
[ -n "$LANGUAGE_OVERRIDE" ] && export POMELO_I18N_DIR=$HERE/i18n LANGUAGE=$LANGUAGE_OVERRIDE LANG=$LANGUAGE_OVERRIDE.UTF-8
mkdir -p $DATA/conf/pomelo $DATA/data/pomelo
[ "$DARK" = 1 ] && echo "appearance.dark=1" > $DATA/conf/pomelo/settings.conf || echo "appearance.dark=0" > $DATA/conf/pomelo/settings.conf
[ -z "$NOTICE" ] && echo "notice=0.41" > $DATA/conf/pomelo/packets.conf || rm -f $DATA/conf/pomelo/packets.conf
PK_NO_SAVE_PROMPT=1 PK_TEST_ACTIONS="$ACTIONS" LD_LIBRARY_PATH=/home/pake/wm/libpomelo "$HERE/pomelo-packets" "$@" >/dev/null 2>${ERRLOG:-/dev/null} &
AP=$!
sleep ${WAIT:-3.5}
import -window root "$HERE/shots/$NAME.png"
kill $AP 2>/dev/null; sleep 0.3; kill $XP 2>/dev/null
echo "$HERE/shots/$NAME.png"
