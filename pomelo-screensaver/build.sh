#!/bin/sh
# 開發用：用 ~/wm/libpomelo 裡已經編好的 libpomelo 編譯（不用安裝 pomelo-dev）
L=${L:-$(cd "$(dirname "$0")/../libpomelo" && pwd)}
export LD_LIBRARY_PATH=$L
exec make -C "$(dirname "$0")" POMELO_CFLAGS="-I$L $(pkg-config --cflags x11 xext xrandr cairo)" \
  POMELO_LIBS="-L$L -lpomelo -Wl,-rpath-link,$L $(pkg-config --libs x11 xext xrandr cairo)" "$@"
