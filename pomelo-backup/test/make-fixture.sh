#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# make-fixture.sh — 為截圖與測試做假的家目錄、來源資料與備份（全部在 $FX 底下，不碰真實資料）
# 用法：FX=資料夾 PBK=…/pbk SCENARIO=red|green|orange|multi bash make-fixture.sh
set -e
FX=${FX:?}; PBK=${PBK:?}; SC=${SCENARIO:-green}
rm -rf "$FX"; mkdir -p "$FX/home/Documents/工作" "$FX/home/Pictures/旅行" "$FX/home/Music" "$FX/home/.config/pomelo" "$FX/home/.local/share/pomelo" "$FX/fakeroot" "$FX/bin" "$FX/ext/MyPassport" "$FX/home/Videos"
export HOME="$FX/home" XDG_CONFIG_HOME="$FX/home/.config" XDG_STATE_HOME="$FX/home/.local/state" XDG_CACHE_HOME="$FX/home/.cache" POMELO_BACKUP_NO_SYSTEMD=1 TZ=Asia/Taipei LC_ALL=C.UTF-8
printf '#!/bin/sh\nexit 1\n' > "$FX/bin/crontab"; chmod +x "$FX/bin/crontab"
for i in 1 2 3 4 5 6; do head -c $((i * 90000)) /dev/urandom > "$FX/home/Documents/工作/報告-$i.docx"; done
echo "預算表" > "$FX/home/Documents/預算.ods"; echo "履歷" > "$FX/home/Documents/履歷.odt"
for i in $(seq 1 12); do head -c $((300000 + i * 40000)) /dev/urandom > "$FX/home/Pictures/旅行/IMG_$i.jpg"; done
head -c 3000000 /dev/urandom > "$FX/home/Music/song.flac"; echo "dark=1" > "$FX/home/.config/pomelo/theme.conf"; echo "行事曆" > "$FX/home/.local/share/pomelo/calendar.ics"
head -c 40000000 /dev/urandom > "$FX/home/Videos/clip.mp4"
printf '25 3 * * 7 root rsync\n' >/dev/null
# 假的 mountinfo：一顆外接硬碟 MyPassport（/media/u/MyPassport → 實際在 $FX/ext/MyPassport）
mkdir -p "$FX/fakeroot/proc/self" "$FX/fakeroot/media/u/MyPassport"
printf "36 25 8:17 / /media/u/MyPassport rw - ext4 /dev/sdb1 rw\n37 25 8:33 / %s rw - ext4 /dev/sdc1 rw\n" "$FX/ext/MyPassport" > "$FX/fakeroot/proc/self/mountinfo"; mkdir -p "$FX/fakeroot/dev/disk/by-label"
export POMELO_BACKUP_ROOT="$FX/fakeroot" POMELO_BACKUP_TEST_SEPARATE="$FX/fakeroot/media:$FX/ext" PATH="$FX/bin:$PATH"
D=86400; NOW=1795000000
mk() { "$PBK" --new "$@" >/dev/null; }
run() { POMELO_BACKUP_NOW=$1 "$PBK" --run "$2" >/dev/null 2>&1 || true; }
case $SC in
red) ;;
run) mk aaa-video --name "影片 → 外接硬碟" --src "$FX/home/Videos" --src "$FX/home/Music" --src "$FX/home/Documents" --kind usb --mount "$FX/ext/MyPassport" --label "MyPassport" --dest "$FX/ext/MyPassport" --freq daily --at 02:00 ;;
green|orange|multi)
	mk docs --name "文件與圖片 → 外接硬碟" --src "$FX/home/Documents" --src "$FX/home/Pictures" --kind usb --mount "$FX/ext/MyPassport" --label "MyPassport" --dest "$FX/ext/MyPassport" --freq daily --at 02:00 --keep 0,7,4,6
	for d in 6 5 4 3 2 1; do echo "v$d" >> "$FX/home/Documents/預算.ods"; run $((NOW - d * D)) docs; done
	run $((NOW - 7200)) docs
	[ "$SC" = orange ] && { rm -f "$FX/home/.cache/pomelo/backup/notify-"*; }
	;;
esac
if [ "$SC" = multi ]; then
	mk pomelo --name "Pomelo 設定 → 本機" --src "$FX/home/.config/pomelo" --src "$FX/home/.local/share/pomelo" --dest "$FX/home/Backups" --freq weekly --weekday 7 --at 03:30
	run $((NOW - 3 * D)) pomelo
	mk music --name "音樂與影片 → 外接硬碟（每月）" --src "$FX/home/Music" --src "$FX/home/Videos" --kind usb --mount "$FX/ext/MyPassport" --label "MyPassport" --dest "$FX/ext/MyPassport" --freq monthly --monthday 1 --at 04:00 --mode archive
	run $((NOW - 20 * D)) music
	mk nas --name "整個家目錄 → NAS" --src "$FX/home/Music" --dest "$FX/ext/nas-missing" --kind net --mount "$FX/ext/nas-missing" --freq weekly --at 01:00 >/dev/null 2>&1 || true
fi
echo "$FX" 
