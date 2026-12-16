#!/bin/sh
# 停止並移除實驗室容器（只動名稱前綴 nslab- 的容器與自己的網路）
for c in $(docker ps -a --filter name=nslab- --format '{{.Names}}'); do docker rm -f $c >/dev/null 2>&1; done
[ "$1" = "--net" ] && docker network rm pomelo-netscan-labnet >/dev/null 2>&1
echo done
