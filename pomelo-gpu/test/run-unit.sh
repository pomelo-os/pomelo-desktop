#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 單元測試：用 make-fake.sh 產生假的 sysfs／proc 樹，跑完就清掉
HERE=$(cd "$(dirname "$0")/.." && pwd)
TREE=$(mktemp -d)
sh "$HERE/test/fake/make-fake.sh" "$TREE" amd intel vm nvidia-nodrv >/dev/null
HOME="$TREE/home" "$HERE/test/test-gpu" "$HERE/test/fake" "$TREE"
r=$?
rm -r "$TREE"
exit $r
