#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 用真正的 net-snmp snmpd（容器內 apt 安裝，只聽容器的 127.0.0.1:1161）交叉驗證 SNMPv3：
# noAuth、MD5、SHA-1+AES、SHA-256／512+AES-128、SHA-384+AES-256、SHA-512+AES-192、錯誤密碼。需要網路（apt）與 docker；--rm，不留容器。
HERE=$(cd "$(dirname "$0")/../.." && pwd)
IMG=${IMG:-pomelo-build:24.04}
exec timeout 400 docker run --rm -v "$HERE":/ns:ro -v "$HERE/test/lab/netsnmp":/nsnmp:ro "$IMG" sh /nsnmp/run.sh
