#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# ct-space.sh — 空間不足的測試（要有一個很小的 tmpfs：docker run --tmpfs /small:size=8m，不需要 --privileged）
# 用法：PBK=…/pbk SMALLFS=/small T=資料夾 bash ct-space.sh
PBK=${PBK:?}; SMALLFS=${SMALLFS:?}; T=${T:?}
rm -rf "$T"; mkdir -p "$T/home" "$T/src"; rm -rf "$SMALLFS"/*
export HOME="$T/home" XDG_CONFIG_HOME="$T/home/c" XDG_STATE_HOME="$T/home/s" XDG_CACHE_HOME="$T/home/k" POMELO_BACKUP_NO_SYSTEMD=1 TZ=UTC LC_ALL=C.UTF-8 POMELO_BACKUP_NOTIFY_LOG="$T/notify.log"
PASS=0; FAIL=0; ok() { PASS=$((PASS+1)); }; bad() { FAIL=$((FAIL+1)); echo "FAIL: $*"; }
t() { if eval "$1"; then ok; else bad "$2  [$1]"; fi; }
BASE=1790000000; D=86400
run() { POMELO_BACKUP_NOW=$((BASE + $1 * D)) "$PBK" --run "$2" >"$T/out.txt" 2>&1; echo $?; }
echo "tmpfs：$(df -h "$SMALLFS" | tail -1)"
dd if=/dev/urandom of="$T/src/a.bin" bs=1M count=2 2>/dev/null
"$PBK" --new sp --src "$T/src" --dest "$SMALLFS/b" --keep 0,5,0,0 >/dev/null
t '[ "$(run 0 sp)" = 0 ]' "小空間：第一次備份成功 ($(cat "$T/out.txt"))"
R="$SMALLFS/b/pomelo-backup/sp"; GOOD=$(ls "$R" | grep -E '^2026' | tail -1)
dd if=/dev/urandom of="$T/src/big.bin" bs=1M count=20 2>/dev/null
R2=$(run 1 sp)
t '[ "$R2" = 2 ] && grep -q "空間不夠" "$T/out.txt"' "空間不足：先警告並停止 (rc=$R2：$(cat "$T/out.txt"))"
t '[ -d "$R/$GOOD" ] && [ -f "$R/$GOOD/.pomelo-backup" ] && [ "$(ls "$R" | grep -c partial)" = 0 ] && [ "$(ls "$R" | grep -cE "^2026")" = 1 ]' "原有的快照完好、沒有留下 .partial"
t '[ "$(df --output=avail -k "$SMALLFS" | tail -1)" -gt 1000 ]' "目的地沒有被塞滿（剩 $(df --output=avail -k "$SMALLFS" | tail -1) KB）"
t '[ "$(wc -l < "$T/notify.log")" -ge 1 ]' "失敗時有通知"
echo "== 空間不足時自動刪最舊（預設關閉；開啟才會做）"
rm -rf "$SMALLFS/b" "$T/src"/*; mkdir -p "$T/src"; dd if=/dev/urandom of="$T/src/a.bin" bs=1M count=1 2>/dev/null
"$PBK" --new ap --src "$T/src" --dest "$SMALLFS/c" --keep 0,9,0,0 --autoprune >/dev/null
for i in 10 11 12; do dd if=/dev/urandom of="$T/src/n$i.bin" bs=1M count=1 2>/dev/null; echo "run $i rc=$(run $i ap)"; done
t '[ "$(ls "$SMALLFS/c/pomelo-backup/ap" | grep -cE "^2026")" -ge 1 ]' "autoprune 計畫有備份"
echo "結果：通過 $PASS、失敗 $FAIL"; [ "$FAIL" = 0 ]
