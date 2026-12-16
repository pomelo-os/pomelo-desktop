#!/bin/sh
# 假的 tailscale：把收到的 argv 與標準輸入記下來（測試 auth key 只經標準輸入、不上命令列）
echo "$@" > "$FAKE_OUT/argv"
cat > "$FAKE_OUT/stdin"
echo "Success"
