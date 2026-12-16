#!/bin/sh
# pomelo-vm「關機」測試（--stop／--stop --wait）：假的 QEMU（只有 QMP），不碰使用者的虛擬機器。
# 用法：POMELO_VM_BIN=pomelo-vm 的路徑 [LD_LIBRARY_PATH=…] sh shutdown-test.sh；測試資料夾放在短路徑（socket 路徑不能太長）
BIN=${POMELO_VM_BIN:-$(dirname "$0")/../pomelo-vm}
HERE=$(cd "$(dirname "$0")" && pwd)
T=${POMELO_TEST_DIR:-/home/pake/.p4/sd}
rm -rf "$T"; mkdir -p "$T/data/pomelo/vm/t1" "$T/run/pomelo-vm/t1"; chmod 700 "$T/run"
export XDG_DATA_HOME=$T/data XDG_RUNTIME_DIR=$T/run
printf 'name = 測試機\narch = x86_64\nos = linux\nmemory = 1024\ncpus = 2\ndisk = disk.qcow2\ncreated = 1\nshutdown_wait = 10\n' > "$T/data/pomelo/vm/t1/vm.conf"
RD=$T/run/pomelo-vm/t1
fail=0
check() { if [ "$2" = "$3" ]; then echo "ok   $1"; else echo "FAIL $1：預期 $3，得到 $2"; fail=1; fi; }
start() { rm -f $RD/*; python3 -I "$HERE/fake-guest-qmp.py" $RD/ctl.sock $RD/qemu.pid "$1" "$2" $T/ev.log & FP=$!
  for i in $(seq 50); do [ -S $RD/ctl.sock ] && [ -s $RD/qemu.pid ] && break; sleep 0.1; done; }
: > $T/ev.log
# 1. 客體會處理電源鍵（2 秒後關機）：--stop --wait 回傳 0，而且 QEMU 真的結束了
start obey 2; s=$(date +%s); "$BIN" --stop t1 --wait > $T/o1.txt 2>&1; rc=$?; e=$(( $(date +%s) - s ))
check "客體會關機：回傳 0" $rc 0
check "客體會關機：約 2～4 秒" $([ $e -ge 2 ] && [ $e -le 4 ] && echo y) y
check "客體會關機：行程結束" $(kill -0 $FP 2>/dev/null && echo alive || echo gone) gone
# 2. 客體不理電源鍵：--wait 3 逾時，回傳 2（提示再試或強制關機），QEMU 還活著
start ignore 0; "$BIN" --stop t1 --wait 3 > $T/o2.txt 2>&1; rc=$?
check "客體不理電源鍵：逾時回傳 2" $rc 2
check "客體不理電源鍵：訊息提到強制關機" $(grep -c -- "--kill" $T/o2.txt) 1
check "客體不理電源鍵：QEMU 還活著" $(kill -0 $FP 2>/dev/null && echo alive || echo gone) alive
# 3. 逾時之後 --kill（強制關機）收尾
"$BIN" --kill t1; sleep 0.5
check "--kill：行程結束" $(kill -0 $FP 2>/dev/null && echo alive || echo gone) gone
# 4. 暫停中的客體：--stop 會先讓它繼續跑，才收得到電源鍵
start obey 1; python3 - <<PY
import socket,json
s=socket.socket(socket.AF_UNIX); s.connect("$RD/ctl.sock"); f=s.makefile("rw"); f.readline()
for c in ("qmp_capabilities","stop"):
    f.write(json.dumps({"execute":c})+"\n"); f.flush(); f.readline()
PY
"$BIN" --stop t1 --wait 6 > $T/o4.txt 2>&1; rc=$?
check "暫停中：先 cont 再關機，回傳 0" $rc 0
check "暫停中：事件記錄有 cont" $(grep -c "cmd cont" $T/ev.log) 1
echo "--- 事件記錄 ---"; cat $T/ev.log
exit $fail
