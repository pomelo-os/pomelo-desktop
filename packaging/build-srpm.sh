#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生原始碼 RPM（SRPM）與 pomelo.spec：使用者在自己的 Fedora／Rocky 上 rpmbuild --rebuild 就能從原始碼重建出全部套件
#
#   docker run --rm -v "$PWD":/src -w /src -u $(id -u):$(id -g) -e HOME=/tmp pomelo-build-rpm:fedora44 ./packaging/build-srpm.sh
#
# 輸入：pomelo-<版本>-source.tar.gz（build-all.sh 第 4 段產生，SRPM 的 Source0；wlroots、xcb-imdkit 等第三方原始碼與補丁都在裡面）
# 輸出：dist/srpm/pomelo-<版本>-1.src.rpm 與 dist/srpm/pomelo.spec
# SRPM 檔名不含發行版代號（dist 在這裡設成空的）；spec 裡的 Release 是「1%{?dist}」，使用者重建時會展開成自己的發行版（例如 1.fc44、1.el9）。
# 環境變數：VERSION、SRC_TARBALL（原始碼包位置，預設在專案根目錄）、OUT（輸出資料夾，預設 dist/srpm）
set -e
ROOT=$(cd "$(dirname "$0")/.." && pwd)
VERSION=${VERSION:-$(sed -n 's/^VERSION ?= //p' "$ROOT/Makefile")}
SRC=${SRC_TARBALL:-$ROOT/pomelo-$VERSION-source.tar.gz}
OUT=${OUT:-$ROOT/dist/srpm}
[ -f "$SRC" ] || { echo "找不到原始碼包 $SRC（先執行 packaging/build-all.sh 產生，或指定 SRC_TARBALL）" >&2; exit 1; }
mkdir -p "$OUT"
W=$(mktemp -d)
trap 'rm -rf "$W"' EXIT
mkdir -p "$W/SOURCES" "$W/SPECS"
cp "$SRC" "$W/SOURCES/pomelo-$VERSION-source.tar.gz"
python3 "$ROOT/packaging/gen-spec.py" "$VERSION" > "$W/SPECS/pomelo.spec"
rpmbuild -bs --quiet --define "_topdir $W" --define "_srcrpmdir $OUT" --define 'dist %{nil}' "$W/SPECS/pomelo.spec"
cp "$W/SPECS/pomelo.spec" "$OUT/pomelo.spec"
echo "  $OUT/pomelo-$VERSION-1.src.rpm（$(du -h "$OUT/pomelo-$VERSION-1.src.rpm" | cut -f1)）與 $OUT/pomelo.spec"
