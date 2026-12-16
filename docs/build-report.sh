#!/bin/sh
# 用法：sh docs/build-report.sh docs/小柚瀏覽器效能比較.md → 同名的 .html（單一檔案）與 .pdf
# 樣式：packaging/manual.css（跟使用手冊一樣）＋docs/report.css；PDF 另外加 docs/report-pdf.css（weasyprint）
set -e
D=$(cd "$(dirname "$0")" && pwd); R=$(cd "$D/.." && pwd)
md=$1; base=${md%.md}
pandoc "$md" -f markdown+east_asian_line_breaks -t html5 --standalone --embed-resources --shift-heading-level-by=-1 \
	--css "$R/packaging/manual.css" --css "$D/report.css" --metadata lang=zh-Hant -o "$base.html"
pandoc "$md" -f markdown+east_asian_line_breaks -t html5 --standalone --embed-resources --shift-heading-level-by=-1 \
	--css "$R/packaging/manual.css" --css "$D/report.css" --css "$D/report-pdf.css" --metadata lang=zh-Hant -o "$base.pdf.html"
python3 -c "import sys, weasyprint; weasyprint.HTML(sys.argv[1]).write_pdf(sys.argv[2])" "$base.pdf.html" "$base.pdf" 2>/dev/null
rm -f "$base.pdf.html"
echo "$base.html"; echo "$base.pdf"
