#!/bin/sh
# 編 GUI（用目前 ~/wm 的 libpomelo；Makefile 是正式做法）
cd "$(dirname "$0")"; L=${L:-/home/pake/wm/libpomelo}
gcc -O1 -g -Wall -Wextra -Wno-format-truncation -Wno-format-nonliteral -Wno-unused-parameter -Wno-unused-function -I. -I$L $(pkg-config --cflags x11 xext xrandr cairo) -o pomelo-gpu main.c gui.c util.c nvml.c smi.c sysfs.c procs.c models.c alerts.c guide.c collect.c cli.c -L$L -lpomelo -Wl,-rpath-link,$L $(pkg-config --libs x11 xext xrandr cairo) -ldl -lpthread -lm
