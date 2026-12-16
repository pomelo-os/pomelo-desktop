#!/bin/sh
# 在 pomelo-build:24.04 容器裡編 fake-rdp-server（主機沒有 FreeRDP 開發檔），執行檔放到 $POMELO_TEST_DIR/bin（主機有 libfreerdp-server3 就能跑）
: "${POMELO_TEST_DIR:=/tmp/pomelo-wl-tests}"
D=$(cd "$(dirname "$0")" && pwd); mkdir -p $POMELO_TEST_DIR/bin $POMELO_TEST_DIR/build
docker run --rm -u $(id -u):$(id -g) -v $D:/s:ro -v $POMELO_TEST_DIR/bin:/o -w /tmp pomelo-build:24.04 sh -c \
  'gcc -O1 -Wall -w -o /o/fake-rdp-server /s/fake-rdp-server.c $(pkg-config --cflags --libs freerdp-server3 freerdp3 winpr3 cairo)' 2>&1 | grep -v "deprecated" | head -40
ls -la $POMELO_TEST_DIR/bin/fake-rdp-server
