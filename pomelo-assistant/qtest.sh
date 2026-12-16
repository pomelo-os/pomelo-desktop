#!/bin/sh
# 快速通道測試：用假的家目錄逐句比對 quick-cases.tsv（只判斷，不執行任何動作）
# 用法：qtest.sh [-v]   （-v：印出每句怎麼處理）
# quick-cases.tsv 的欄位：預期（快速／模型）、句子、結果裡一定要有的字（apt）、dnf 時要有的字、介面語言（空白＝zh_TW；en、zh_CN、ja… 用 LANG 切換 pm_lang）
W=$(cd "$(dirname "$0")/.." && pwd); A=$W/pomelo-assistant
T=${QTEST_HOME:-$(mktemp -d)}
mkdir -p "$T/Documents" "$T/Desktop" "$T/Downloads" "$T/Pictures" "$T/Music" "$T/Videos"
for f in 報價單.pdf 會議紀錄.txt 待辦.txt a文件.txt a.txt 筆記.txt 報告.txt 月報.docx 成績單.xlsx 年度簡報.pptx report.pdf todo.txt; do [ -e "$T/Documents/$f" ] || echo x > "$T/Documents/$f"; done
[ -e "$T/Documents/crlf.txt" ] || printf 'a\r\nb\r\n' > "$T/Documents/crlf.txt"
[ -e "$T/Desktop/週報.txt" ] || echo x > "$T/Desktop/週報.txt"
run() { l=$1; shift; env -u DISPLAY -u WAYLAND_DISPLAY HOME="$T" XDG_CONFIG_HOME="$T/.config" LD_LIBRARY_PATH="$W/libpomelo" POMELO_I18N_DIR="$W/libpomelo/i18n" LANG=$l.UTF-8 "$@"; }
grep -v '^#' "$A/quick-cases.tsv" | grep . | awk -F'\t' -v OFS='\t' '{ print $1, $2, $3, $4, ($5 == "" ? "zh_TW" : $5) }' > "$T/.allcases"
check() {   # $1：要比對第幾欄（3 = apt、4 = dnf）；$2：說明
	paste "$T/.cases" "$T/.out" | awk -F'\t' -v col="$1" -v what="$2" '
	{ ex=$1; want=$col; got=$6; act=$8; if (col == 4 && want == "") next;
	  ok = (ex==got);
	  if (ok && want != "" && index(act, want) == 0) ok = 0;      # 結果裡一定要出現的字（工具名稱、參數、指令）
	  if (ok) n++; else { bad++; printf "不符：第 %d 句「%s」預期 %s %s，實際 %s %s\n", NR, $2, ex, want, got, act } }
	END { printf "%s：符合 %d 句，不符 %d 句\n", what, n, bad+0; exit bad>0 }'
}
rc=0
for lang in $(cut -f5 "$T/.allcases" | awk '!s[$0]++'); do
	awk -F'\t' -v l="$lang" '$5 == l' "$T/.allcases" > "$T/.cases"
	if [ "$lang" = zh_TW ]; then tag="全部測試句"; tag2="套件指令"; else tag="語言 $lang"; tag2=""; fi
	cut -f2 "$T/.cases" | run "$lang" env POMELO_PKG=apt "$A/pomelo-assistant" --quick-test > "$T/.out"
	[ "$1" = -v ] && cat "$T/.out"
	check 3 "$tag（apt）" || rc=1
	if [ -n "$tag2" ]; then
		cut -f2 "$T/.cases" | run "$lang" env POMELO_PKG=dnf "$A/pomelo-assistant" --quick-test > "$T/.out"
		check 4 "$tag2（dnf）" || rc=1
	fi
done
exit $rc
