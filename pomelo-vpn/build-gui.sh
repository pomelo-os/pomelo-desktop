#!/bin/sh
# 在開發機編譯（用現有已編好的 libpomelo，不重編）
L=${POMELO_LIB:-/home/pake/wm/libpomelo}
cd "$(dirname "$0")" && make pomelo-vpn pomelo-vpn-admin test/pvpn POMELO_CFLAGS="-I$L $(pkg-config --cflags x11 xext xrandr cairo)" POMELO_LIBS="-L$L -lpomelo -Wl,-rpath-link,$L $(pkg-config --libs x11 xext xrandr cairo)" CFLAGS="-O1 -g -Wall -Wextra -Wno-unused-parameter -Wno-format-truncation -Wno-misleading-indentation -Wno-unused-function -Wno-unused-variable" 2>&1 | grep -E "error|warning"
