#!/bin/sh
# 在開發樹裡編譯（用已經編好的 libpomelo，不重編它）：./build.sh [make 參數]
L=/home/pake/wm/libpomelo
export LD_LIBRARY_PATH=$L; cd "$(dirname "$0")" && make POMELO_CFLAGS="-I$L $(pkg-config --cflags x11 xext xrandr cairo)" POMELO_LIBS="-L$L -lpomelo -Wl,-rpath-link,$L $(pkg-config --libs x11 xext xrandr cairo)" "$@"
