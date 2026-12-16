#!/bin/sh
# 編命令列版（不需要 libpomelo）：給單元測試與無圖形環境用
cd "$(dirname "$0")/.." && gcc -O1 -g -Wall -Wextra -Wno-format-truncation -Wno-format-nonliteral -Wno-unused-parameter -I. -o test/gp-cli test/cli-main.c util.c nvml.c smi.c sysfs.c procs.c models.c alerts.c guide.c collect.c cli.c -ldl -lpthread -lm
