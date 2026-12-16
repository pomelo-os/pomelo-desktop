#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# 相依模擬：pomelo-netscan 宣告的相依與建議（ieee-data／hwdata、polkit、libnotify、cairo、X11 函式庫）用 apt -s／dnf --assumeno 展開
# （含「建議的套件」），看會不會帶進 GNOME／GTK 相關套件。用法：deps-sim.sh 映像名稱；一次一個容器、--rm。
IMG=$1
case $IMG in
	*fedora*|*rocky*|*alma*) CMD='dnf -y -q makecache >/dev/null 2>&1; dnf --assumeno --setopt=install_weak_deps=True install hwdata libnotify polkit cairo libX11 libXext libXrandr 2>&1 | tee /tmp/o | tail -3; echo "--- 會安裝的套件（前 60）"; awk "/^(Installing|Installing dependencies|Installing weak dependencies)/{f=1;next} /^Transaction Summary/{f=0} f&&NF&&\$1!~/^(Package|Repo)/{print \$1}" /tmp/o | sort -u | head -60; echo "--- GNOME／GTK 相關："; grep -iE "gnome|gtk|gvfs|libadwaita|dconf" /tmp/o || echo "（沒有）"';;
	*) CMD='apt-get update -qq >/dev/null 2>&1; apt-get -s install --install-recommends ieee-data libnotify-bin pkexec libcairo2 libx11-6 libxext6 libxrandr2 2>&1 | tee /tmp/o | grep -c "^Inst" ; echo "--- 會安裝的套件"; grep "^Inst" /tmp/o | awk "{print \$2}" | sort -u | head -60; echo "--- GNOME／GTK 相關："; grep -iE "^Inst.*(gnome|gtk|gvfs|libadwaita|dconf)" /tmp/o || echo "（沒有）"';;
esac
exec docker run --rm $IMG sh -c "$CMD"
