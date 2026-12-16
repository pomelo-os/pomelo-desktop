#!/bin/bash
# SPDX-License-Identifier: GPL-3.0-or-later
# 實查某個發行版（容器）：openvpn／easy-rsa／qrencode／tailscale 的套件名稱、版本、授權、來源，systemd 單元與設定位置，降權帳號，
# 安裝（不裝建議套件）模擬有沒有帶進 GNOME 套件；Tailscale 軟體庫：用 pomelo-vpn-admin 的 ts-repo-add 實際新增並更新套件清單（需連到 pkgs.tailscale.com），
# 指紋不符時要拒絕，再移除軟體庫。用法：distro-survey.sh 映像 [編好的 pomelo-vpn-admin-test 路徑]
IMG=$1
HERE=$(cd "$(dirname "$0")/.." && pwd)
ADM=${2:-$HERE/test/pvpn-admin-test}
docker run --rm -v "$HERE":/src:ro -v "$ADM":/adm-test:ro "$IMG" sh -c '
. /etc/os-release; echo "=== $PRETTY_NAME ($ID $VERSION_ID ${VERSION_CODENAME:-})"
if command -v apt-get >/dev/null; then
  export DEBIAN_FRONTEND=noninteractive
  apt-get update -qq >/dev/null 2>&1; apt-get install -y -qq curl ca-certificates gnupg >/dev/null 2>&1
  for p in openvpn easy-rsa qrencode; do echo "-- $p"; apt-cache policy $p | sed -n "1,3p"; apt-cache show $p 2>/dev/null | grep -m1 "^Section"; done
  echo "-- 模擬安裝（--no-install-recommends）"; apt-get -s install --no-install-recommends openvpn easy-rsa qrencode | grep "^Inst" | awk "{print \$2}" | tr "\n" " "; echo
  echo "-- 模擬安裝是否帶進 GNOME／GTK 套件：$(apt-get -s install --no-install-recommends openvpn easy-rsa qrencode | grep "^Inst" | grep -ciE "gnome|gtk|libadwaita")"
  echo "-- Recommends 鏈"; apt-cache depends --recurse --no-suggests --no-conflicts --no-breaks --no-replaces --no-enhances openvpn easy-rsa qrencode 2>/dev/null | grep -ciE "gnome|gtk" | sed "s/^/含 gnome|gtk 的行數：/"
  apt-get install -y -qq --no-install-recommends openvpn easy-rsa qrencode >/dev/null 2>&1
  for p in openvpn easy-rsa qrencode; do echo "$p 已安裝版本：$(dpkg-query -W -f="\${Version}" $p)"; head -12 /usr/share/doc/$p/copyright 2>/dev/null | grep -iE "^License|Licen" | head -2; done
else
  [ "$ID" = rocky ] && { dnf -y -q install epel-release >/dev/null 2>&1; dnf -y -q install dnf-plugins-core >/dev/null 2>&1; /usr/bin/crb enable >/dev/null 2>&1; }
  dnf -y -q install curl gnupg2 >/dev/null 2>&1
  for p in openvpn easy-rsa qrencode; do echo "-- $p"; dnf -q info $p 2>/dev/null | grep -E "^(Name|Version|Release|Repository|From repo|License)" | head -6; done
  echo "-- 模擬安裝（不裝弱相依）"; dnf -y --setopt=install_weak_deps=False install --assumeno openvpn easy-rsa qrencode 2>&1 | grep -E "^ [a-z]" | awk "{print \$1}" | tr "\n" " "; echo
  echo "-- 模擬安裝是否帶進 GNOME／GTK：$(dnf -y --setopt=install_weak_deps=False install --assumeno openvpn easy-rsa qrencode 2>&1 | grep -ciE "gnome|gtk|libadwaita")"
  dnf -y -q --setopt=install_weak_deps=False install openvpn easy-rsa qrencode >/dev/null 2>&1
  for p in openvpn easy-rsa qrencode; do rpm -q --qf "$p 已安裝：%{VERSION}-%{RELEASE} 授權：%{LICENSE}\n" $p; done
fi
echo "-- easyrsa 路徑：$(ls /usr/share/easy-rsa/easyrsa /usr/share/easy-rsa/3/easyrsa /usr/bin/easyrsa 2>/dev/null | tr "\n" " ")"
echo "-- 單元檔："; ls /usr/lib/systemd/system/openvpn-server@.service /lib/systemd/system/openvpn-server@.service 2>/dev/null | head -1
U=$(ls /usr/lib/systemd/system/openvpn-server@.service /lib/systemd/system/openvpn-server@.service 2>/dev/null | head -1); grep -E "^(ExecStart|WorkingDirectory|RuntimeDirectory|User|CapabilityBoundingSet|ProtectSystem|LimitNPROC)" $U
echo "-- /etc/openvpn/server：$(stat -c "%a %U:%G" /etc/openvpn/server 2>&1)"
echo "-- 帳號：$(getent passwd openvpn nobody | cut -d: -f1,3 | tr "\n" " ")  群組：$(getent group nogroup nobody openvpn | cut -d: -f1,3 | tr "\n" " ")"
echo "-- openvpn：$(openvpn --version | head -1 | cut -c1-40)"
echo "== Tailscale"
if command -v apt-get >/dev/null; then apt-cache policy tailscale | sed -n "1,3p"; else dnf -q info tailscale 2>&1 | grep -E "^(Name|Version|Repository|From repo|Error)" | head -3; fi
cp /adm-test /usr/local/bin/pvpn-admin-test 2>/dev/null; chmod +x /usr/local/bin/pvpn-admin-test
if ! /usr/local/bin/pvpn-admin-test check >/dev/null 2>&1; then
  echo "（預先編好的輔助程式在這個發行版跑不起來，改在容器內編譯）"
  if command -v apt-get >/dev/null; then apt-get install -y -qq gcc make >/dev/null 2>&1; else dnf -y -q install gcc make >/dev/null 2>&1; fi
  mkdir /b && cp -r /src/. /b && cd /b && gcc -O1 -DVPN_TEST_HOOKS -DLIBEXEC=\"/usr/libexec/pomelo\" -o /usr/local/bin/pvpn-admin-test admin.c admin-main.c util.c gen.c parse.c state.c cli.c 2>&1 | head -3
fi
case $ID-$VERSION_ID in ubuntu-24.04) RID=ubuntu-noble;; ubuntu-26.04) RID=ubuntu-resolute;; debian-13) RID=debian-trixie;; fedora-*) RID=fedora;; rocky-9*) RID=el9;; esac
echo "-- 指紋不符（--fpr 0000…）要拒絕且不新增任何檔案："
/usr/local/bin/pvpn-admin-test ts-repo-add --id $RID --fpr 0000000000000000000000000000000000000000 | tail -2
ls /etc/apt/sources.list.d/tailscale.list /etc/yum.repos.d/tailscale.repo /usr/share/keyrings/tailscale-archive-keyring.gpg /etc/pki/rpm-gpg/RPM-GPG-KEY-tailscale 2>&1 | grep -v "No such" | sed "s/^/殘留：/"
echo "-- 正確指紋：新增軟體庫並更新套件清單（連到 pkgs.tailscale.com）："
/usr/local/bin/pvpn-admin-test ts-repo-add --id $RID | tail -4
for f in /etc/apt/sources.list.d/tailscale.list /etc/yum.repos.d/tailscale.repo; do [ -f $f ] && { echo "== $f"; cat $f; }; done
if command -v apt-get >/dev/null; then apt-cache policy tailscale | sed -n "1,4p"; else dnf -q info tailscale 2>&1 | grep -E "^(Name|Version|Repository|From repo)" | head -4; fi
echo "-- 移除軟體庫："; /usr/local/bin/pvpn-admin-test ts-repo-remove | tail -1
ls /etc/apt/sources.list.d/tailscale.list /etc/yum.repos.d/tailscale.repo /usr/share/keyrings/tailscale-archive-keyring.gpg /etc/pki/rpm-gpg/RPM-GPG-KEY-tailscale 2>&1 | grep -v "No such" | sed "s/^/殘留：/"
echo "-- 端點檢查（pm_pkg 沿用的指令）已在單元測試確認"
' 2>&1
