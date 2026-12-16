#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# --tls-deep 對照真的只開特定 TLS 版本的伺服器（openssl s_server，只綁本機 127.0.0.1:9443）：
#  只開 TLS 1.0 → 報 TLS 1.0；只開 TLS 1.1 → 報 TLS 1.1；只開 TLS 1.2 → 不報。需要 openssl 命令列；暫存在 SCRATCH。
HERE=$(cd "$(dirname "$0")" && pwd); CLI=${CLI:-$HERE/ns-cli}
T=${SCRATCH:-${TMPDIR:-/tmp}}/ns-tls.$$; mkdir -p "$T/home/conf" "$T/home/data"
openssl req -x509 -newkey rsa:2048 -nodes -keyout "$T/k.pem" -out "$T/c.pem" -days 2 -subj /CN=lab 2>/dev/null
pass=0; fail=0
try() {   # 模式 期望字串（空＝不應出現 legacy）
	openssl s_server -accept 9443 -cert "$T/c.pem" -key "$T/k.pem" -$1 -cipher 'ALL:@SECLEVEL=0' -www -quiet >"$T/s.log" 2>&1 & P=$!
	sleep 1
	out=$(HOME=$T/home XDG_DATA_HOME=$T/home/data XDG_CONFIG_HOME=$T/home/conf "$CLI" --range 127.0.0.1/32 --accept-notice --no-helper --tls-deep --ports 9443 --json 2>&1)
	kill $P 2>/dev/null; wait $P 2>/dev/null
	if [ -n "$2" ]; then case "$out" in *"$2"*) pass=$((pass+1));; *) fail=$((fail+1)); echo "  失敗：只開 $1 沒偵測到 $2";; esac
	else case "$out" in *"TLS 1.0"*|*"TLS 1.1"*) fail=$((fail+1)); echo "  失敗：只開 $1 卻報了舊版 TLS";; *) pass=$((pass+1));; esac; fi
}
try tls1 "TLS 1.0"; try tls1_1 "TLS 1.1"; try tls1_2 ""
rm -rf "$T"
echo "--tls-deep：通過 $pass、失敗 $fail"; [ $fail -eq 0 ]
