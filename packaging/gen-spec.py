#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
# 產生 pomelo.spec：一份 spec 含全部子套件，從原始碼包（Source0）直接建置。
#   python3 packaging/gen-spec.py [版本] > pomelo.spec
#
# 資料來源跟 build-rpm.sh 相同：packages.txt（名稱、類型、相依、說明）、rpm-names.txt（Debian 名 → Fedora／RHEL 9 名）、
# suggests.txt、scripts-rpm/（各套件的 pre／post／preun／postun）。Fedora 與 RHEL 9 系的差異用 %if 0%{?rhel} 區分。
# 這支程式只在「產生 spec」時用；使用者拿到 SRPM 後只需要 spec 本身，不需要它。
import os, re, sys

HERE = os.path.dirname(os.path.abspath(__file__))
VERSION = sys.argv[1] if len(sys.argv) > 1 else '0.43'


def read_lines(name):
    with open(os.path.join(HERE, name), encoding='utf-8') as f:
        return [l.rstrip('\n') for l in f if l.strip() and not l.startswith('#')]


# ---- 名稱對照 ----
NAMES = {}
for l in read_lines('rpm-names.txt'):
    a, fed, el = l.split(';')
    NAMES[a] = (fed, el)

SUGG = {}
for l in read_lines('suggests.txt'):
    n, s = l.split(';', 1)
    SUGG[n] = s


def rpmname(n, el):
    if n in NAMES:
        return NAMES[n][1 if el else 0]
    return n


def rpmdeps(s, el):
    """「a (>= 1), b | c」→「a >= 1, b」（替代選項取第一個這邊有的），規則同 build-rpm.sh"""
    out = []
    for item in s.split(','):
        pick = ''
        for alt in item.split('|'):
            alt = alt.strip()
            if not alt:
                continue
            name = alt.split(' ')[0]
            ver = ''
            m = re.search(r'\(([<>=]*) *(.*?)\)', alt)
            if m:
                op, v = m.group(1), m.group(2)
                v = '%{version}-%{release}' if op == '=' else '%{version}'
                ver = ' %s %s' % (m.group(1), v)
            name = rpmname(name, el)
            if name == '-':
                continue
            pick = name + ver
            break
        if pick:
            out.append(pick)
    return ', '.join(out)


# ---- 讀 packages.txt ----
PKGS = []
for l in read_lines('packages.txt'):
    f = l.split(';')
    name, kind, src, depends, rec, prov, desc = f[0], f[1], f[2], f[3], f[4], f[5], ';'.join(f[6:])
    depends = depends.replace('@PKGVER@', '@VERSION@').replace('@VERSION@', VERSION)
    PKGS.append(dict(name=name, kind=kind, src=src, depends=depends, rec=rec, desc=desc))

# 授權（同 build-rpm.sh）
def license_of(p, el):
    n = p['name']
    lic = 'GPL-3.0-or-later'
    if n == 'pomelo-pdf':
        lic = 'GPL-3.0-or-later AND BSD-3-Clause'
    if n in ('libpomelo0', 'pomelo-viewer', 'pomelo-paint'):
        lic = 'GPL-3.0-or-later AND Zlib'
    if n == 'pomelo-input':
        lic = 'GPL-3.0-or-later AND BSD-3-Clause' + (' AND LGPL-2.1-only' if el else '')
    if n == 'pomelo-assistant':
        lic = 'GPL-3.0-or-later AND Apache-2.0 AND Unicode-3.0'
    if n == 'pomelo-compositor':
        lic = 'GPL-3.0-or-later AND MIT'
    return lic


def cond(el_val, fed_val):
    """兩邊相同就一份；不同就用 %if 0%{?rhel} 分開。回傳 [行]"""
    if el_val == fed_val:
        return [fed_val] if fed_val else []
    return ['%if 0%{?rhel}', el_val, '%else', fed_val, '%endif']


def dep_lines(tag, fed, el):
    if fed == el:
        return ['%s: %s' % (tag, fed)] if fed else []
    out = ['%if 0%{?rhel}']
    if el:
        out.append('%s: %s' % (tag, el))
    out.append('%else')
    if fed:
        out.append('%s: %s' % (tag, fed))
    out.append('%endif')
    return out


def rname(p, el=False):
    return rpmname(p['name'], el)


# ---- spec ----
O = []
w = O.append

w('# SPDX-License-Identifier: GPL-3.0-or-later')
w('# Pomelo %s：從原始碼建置全部套件（Fedora 44／45、Rocky／RHEL 9 系）。' % VERSION)
w('# 這份 spec 由 packaging/gen-spec.py 依 packages.txt 等檔案產生；同一份 spec 在 Fedora 與 RHEL 9 系上自己判斷（%if 0%{?rhel}）。')
w('#')
w('#   rpmbuild --rebuild pomelo-%s-1.src.rpm        # 或：mock -r fedora-44-x86_64 pomelo-%s-1.src.rpm' % (VERSION, VERSION))
w('#')
w('# 所有原始碼都在 Source0 裡，不需要網路：')
w('#   packaging/third-party/wlroots-0.17.1.tar.gz   pomelo-compositor 私有附帶的 libwlroots（MIT），套 packaging/docker/ 裡的補丁')
w('#   packaging/third-party/xcb-imdkit-1.0.9.tar.gz RHEL 9 系沒有這個套件，pomelo-input 私有附帶（LGPL-2.1-only）')
w('#   packaging/third-party/wayland-*、pixman-*、meson-*、wraps/   RHEL 9 系：系統的 wayland／pixman 太舊，wlroots 要的版本一起編進私有目錄；')
w('#                                                 meson 只在建置時用（系統版本 0.63 太舊，pixman 要 >= 1.3）')
w('# 詳見 packaging/third-party/README.txt 與 docs/用SRPM重建.md。')
w('')
w('%global debug_package %{nil}')
w('%global __os_install_post %{nil}')
w('%global _build_id_links none')
w('# 私有附帶的函式庫（wlroots；RHEL 9 系另有 xcb-imdkit、wayland、pixman）：不要對外宣稱提供，也不要求系統有')
w('%global __provides_exclude_from ^%{_libdir}/pomelo-(input|compositor)/.*$')
w('%if 0%{?rhel}')
w('%global __requires_exclude ^(libwlroots|libxcb-imdkit)\\.so.*$')
w('%else')
w('%global __requires_exclude ^(libwlroots)\\.so.*$')
w('%endif')
w('')
w('Name:           pomelo')
w('Version:        %s' % VERSION)
w('Release:        1%{?dist}')
w('Summary:        Pomelo 輕量桌面環境（原始碼，會建出全部 Pomelo 套件）')
w('# 各套件的授權不同，見各子套件的 License')
w('License:        GPL-3.0-or-later AND MIT AND BSD-3-Clause AND Zlib AND Apache-2.0 AND Unicode-3.0%{?rhel: AND LGPL-2.1-only}')
w('URL:            https://fedora.tw')
w('Packager:       pake <pake@fedora.tw>')
w('Vendor:         fedora.tw')
w('Source0:        pomelo-%{version}-source.tar.gz')
w('')
w('# --- 編譯 Pomelo 本體 ---')
for b in ('gcc', 'make', 'pkgconf-pkg-config', 'file', 'findutils', 'tar', 'gzip', 'xz', 'patch', 'which', 'binutils', 'python3',
          'libX11-devel', 'libXext-devel', 'libXrandr-devel', 'libXcomposite-devel', 'libXft-devel', 'fontconfig-devel', 'harfbuzz-devel', 'fribidi-devel',
          'cairo-devel', 'libjpeg-turbo-devel', 'pam-devel', 'dbus-devel', 'polkit-devel', 'glib2-devel', 'openssl-devel',
          'libxcb-devel', 'xcb-util-keysyms-devel', 'libchewing-devel', 'giflib-devel', 'libwebp-devel', 'libarchive-devel',
          'mpg123-devel', 'libsndfile-devel', 'pulseaudio-libs-devel', 'libXcursor-devel', 'libXfixes-devel', 'freerdp-devel',
          'zlib-devel'):
    w('BuildRequires:  ' + b)
w('# --- pomelo-compositor 私有附帶的 wlroots 的編譯相依 ---')
for b in ('ninja-build', 'wayland-devel', 'wayland-protocols-devel', 'libxkbcommon-devel', 'pixman-devel', 'libdrm-devel',
          'libinput-devel', 'mesa-libgbm-devel', 'mesa-libEGL-devel', 'mesa-libGLES-devel', 'libcap-devel', 'systemd-devel',
          'xcb-util-wm-devel', 'xcb-util-image-devel', 'xcb-util-renderutil-devel', 'xorg-x11-server-Xwayland',
          'xorg-x11-server-Xwayland-devel', 'hwdata', 'hwdata-devel', 'libseat-devel', 'libdisplay-info-devel'):
    w('BuildRequires:  ' + b)
w('%if 0%{?rhel}')
w('# RHEL 9 系：沒有 xcb-imdkit（自己編）、meson 太舊（用 Source0 裡的新版）、wayland／pixman 太舊（subproject 一起編）')
for b in ('cmake', 'extra-cmake-modules', 'xcb-util-devel', 'uthash-devel', 'expat-devel', 'libffi-devel', 'libxml2-devel',
          'libpciaccess-devel'):
    w('BuildRequires:  ' + b)
w('%else')
w('# Fedora：meson 用系統的；xcb-imdkit 用系統的；小柚瀏覽器要 WebKitGTK 6.0')
for b in ('meson', 'xcb-imdkit-devel', 'webkitgtk6.0-devel', 'gtk4-devel'):
    w('BuildRequires:  ' + b)
w('%endif')
w('')
w('%description')
w('Pomelo 是輕量、省資源的桌面環境（自己的 Wayland compositor、面板、檔案管理員、終端機、設定程式與一組自己寫的應用程式）。')
w('這個 SRPM 從原始碼建出全部 Pomelo 套件；安裝時可以只裝需要的，或安裝 pomelo-desktop 取得完整桌面。')
w('')
w('%prep')
w('%setup -q -n pomelo-%{version}-source')
w('# 私有附帶的第三方原始碼：全部在 Source0 的 packaging/third-party/ 裡')
w('mkdir -p tp')
w('tar -C tp -xzf packaging/third-party/wlroots-0.17.1.tar.gz')
w('patch -d tp/wlroots-0.17.1 -p1 < packaging/docker/wlroots-0.17.1-client-list-no-override-redirect.patch')
w('%if 0%{?rhel}')
w('tar -C tp -xzf packaging/third-party/xcb-imdkit-1.0.9.tar.gz')
w('tar -C tp -xzf packaging/third-party/meson-1.11.2.tar.gz')
w('mkdir -p tp/wlroots-0.17.1/subprojects')
w('tar -C tp/wlroots-0.17.1/subprojects -xJf packaging/third-party/wayland-1.26.0.tar.xz')
w('tar -C tp/wlroots-0.17.1/subprojects -xzf packaging/third-party/pixman-0.46.4.tar.gz')
w('cp packaging/third-party/wraps/*.wrap tp/wlroots-0.17.1/subprojects/')
w('%endif')
w('')
w('%build')
w('# rpm 預設塞進環境的編譯旗標（-flto、annobin、-Werror=format-security 等）會讓各 Makefile 的 CFLAGS 設定失效甚至編不過；')
w('# 發行的 .rpm 一直是用 Makefile 自己的旗標（-O2／-Os 加堆疊保護、PIE、FORTIFY、完整 RELRO）編的，這裡照舊')
w('unset CFLAGS CXXFLAGS FFLAGS FCFLAGS LDFLAGS RUSTFLAGS LT_SYS_LIBRARY_PATH')
w('T=$PWD/tp')
w('PRIV=$T/wlroots-inst   # 私有 wlroots（RHEL 9 系連同 wayland、pixman）編好先裝在這裡，打包時只拿 .so')
w('XCBI=$T/xcb-imdkit-inst')
w('%if 0%{?rhel}')
w('# xcb-imdkit：RHEL 9 系沒有，編一份跟著 pomelo-input 一起裝')
w('cmake -S $T/xcb-imdkit-1.0.9 -B $T/xb -DCMAKE_INSTALL_PREFIX=$XCBI -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_LIBDIR=lib64')
w('cmake --build $T/xb')
w('cmake --install $T/xb')
w('MESON="python3 $T/meson-1.11.2/meson.py"')
w('export PKG_CONFIG_PATH=$XCBI/lib64/pkgconfig')
w('%else')
w('MESON=meson')
w('%endif')
w('# wlroots 不是系統套件（故意的，五個發行版釘死同一版本，見 packaging/third-party/wlroots/NOTICE.txt）。')
w('# 新版 GCC 對 wlroots 原始碼裡的 calloc 參數順序、switch 列舉處理會發出 -Werror：逐一探測編譯器支援哪些再放寬')
w("echo 'int main(void){return 0;}' > $T/t.c")
w('EXTRA_CARGS=""')
w('for x in calloc-transposed-args switch; do')
w('	if cc -Wno-error=$x -c $T/t.c -o $T/t.o >/dev/null 2>&1; then EXTRA_CARGS="$EXTRA_CARGS -Wno-error=$x"; fi')
w('done')
w('# LDFLAGS 的 $ORIGIN rpath：RHEL 9 系一起編的 wayland／pixman 跟 libwlroots.so 裝在同一個目錄，彼此靠它找得到')
w("(cd $T/wlroots-0.17.1 && LDFLAGS='-Wl,-rpath,$ORIGIN,--enable-new-dtags' $MESON setup build \\")
w('	--prefix=$PRIV --libdir=lib64 --buildtype=release --wrap-mode=nodownload \\')
w('	-Dxwayland=enabled -Dexamples=false -Drenderers=gles2 -Dbackends=auto \\')
w('	-Dallocators=gbm -Dsession=auto -Dxcb-errors=disabled \\')
w('	-Dc_args="$EXTRA_CARGS" \\')
w('	&& ninja -C build install)')
w('export PKG_CONFIG_PATH=$PRIV/lib64/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}')
w('')
w('# 以 /usr 為安裝位置編譯（libpomelo 先建）')
w('LIB=$PWD/libpomelo')
w('make -C libpomelo PREFIX=/usr LIBDIR=%{_libdir} VERSION=%{version}')
w('make all PREFIX=/usr VERSION=%{version}')
w('%if 0%{?rhel}')
w('rm -f pomelo-input/pomelo-input')
w('make -C pomelo-input POMELO_CFLAGS="-I$LIB $(pkg-config --cflags x11 xext xrandr cairo)" \\')
w('	POMELO_LIBS="-L$LIB -lpomelo $(pkg-config --libs x11 xext xrandr cairo)" \\')
w('	LDFLAGS="-Wl,-rpath,%{_libdir}/pomelo-input"')
w('%endif')
w('# pomelo-compositor 連結私有的 libwlroots：rpath 指到安裝位置')
w('rm -f pomelo-compositor/pomelo-compositor')
w('make -C pomelo-compositor LDFLAGS="-Wl,-rpath,%{_libdir}/pomelo-compositor"')
w('')
w('%install')
w('unset CFLAGS CXXFLAGS FFLAGS FCFLAGS LDFLAGS RUSTFLAGS LT_SYS_LIBRARY_PATH')
w('T=$PWD/tp')
w('PRIV=$T/wlroots-inst')
w('XCBI=$T/xcb-imdkit-inst')
w('LIB=$PWD/libpomelo')
w('S=$PWD/stage          # 每個套件先各自安裝在這裡，再合併進 buildroot')
w('L=%{_builddir}/pomelo-lists   # 每個套件的檔案清單（檔案清單，各子套件的 files 區段讀它）')
w('rm -rf $S $L; mkdir -p $S $L')
w('')
w('# 一般套件：make install 到 $S/<套件>')
w('export PKG_CONFIG_PATH=$PRIV/lib64/pkgconfig')
w('%if 0%{?rhel}')
w('export PKG_CONFIG_PATH=$XCBI/lib64/pkgconfig:$PKG_CONFIG_PATH')
w('%endif')
w('UI="$(pkg-config --cflags x11 xext xrandr cairo)"')
w('UIL="$(pkg-config --libs x11 xext xrandr cairo)"')
w('inst() {   # $1 = 資料夾（也是套件名）')
w('	make -C $1 install DESTDIR=$S/$1 PREFIX=/usr PAMSTYLE=redhat PAMDIR=%{_libdir}/security \\')
w('		POMELO_CFLAGS="-I$LIB $UI" POMELO_LIBS="-L$LIB -lpomelo $UIL" LD_LIBRARY_PATH="$LIB"')
w('}')
w('')
w('# libpomelo 拆成 libpomelo（函式庫）與 libpomelo-devel（開發檔）')
w('make -C libpomelo install DESTDIR=$S/_lib PREFIX=/usr LIBDIR=%{_libdir}')
w('mkdir -p $S/libpomelo%{_libdir} $S/libpomelo-devel%{_libdir} $S/libpomelo/usr/share $S/libpomelo/usr/bin')
w('cp -a $S/_lib%{_libdir}/libpomelo.so.0 $S/libpomelo%{_libdir}/')
w('cp -a $S/_lib/usr/share/pomelo $S/libpomelo/usr/share/   # 介面翻譯')
w('cp -a $S/_lib/usr/bin/pomelo-open $S/libpomelo/usr/bin/   # 用預設程式開啟（取代 xdg-open）')
w('cp -a $S/_lib/usr/include $S/libpomelo-devel/usr/')
w('cp -a $S/_lib%{_libdir}/libpomelo.so $S/_lib%{_libdir}/pkgconfig $S/libpomelo-devel%{_libdir}/')
w('rm -rf $S/_lib')
w('')
appdirs = [p['src'] for p in PKGS if p['kind'] == 'bin' and p['src'] != 'libpomelo' and p['name'] != 'pomelo-browser']
w('for d in %s; do' % ' '.join(appdirs))
w('	inst $d')
w('done')
w('%if !0%{?rhel}')
w('# 小柚瀏覽器：要 WebKitGTK 6.0（RHEL 9 系沒有，不編也不打包）')
w('inst pomelo-browser')
w('%endif')
w('# pomelo-dm 的 SELinux 規則（%post 用 semodule 載入）')
w('install -Dm644 pomelo-dm/pomelo-dm.cil $S/pomelo-dm/usr/share/selinux/packages/pomelo-dm.cil')
w('')
w('# 私有附帶的函式庫與授權')
w('%if 0%{?rhel}')
w('mkdir -p $S/pomelo-input%{_libdir}/pomelo-input $S/pomelo-input/usr/share/licenses/pomelo-input/xcb-imdkit')
w('cp -a $XCBI/lib64/libxcb-imdkit.so.1* $S/pomelo-input%{_libdir}/pomelo-input/')
w('cp packaging/third-party/xcb-imdkit/LGPL-2.1-only.txt packaging/third-party/xcb-imdkit/NOTICE.txt \\')
w('	$S/pomelo-input/usr/share/licenses/pomelo-input/xcb-imdkit/')
w('%endif')
w('mkdir -p $S/pomelo-compositor%{_libdir}/pomelo-compositor $S/pomelo-compositor/usr/share/licenses/pomelo-compositor/wlroots')
w('cp -a $PRIV/lib64/*.so* $S/pomelo-compositor%{_libdir}/pomelo-compositor/')
w('cp packaging/third-party/wlroots/MIT-LICENSE.txt packaging/third-party/wlroots/NOTICE.txt \\')
w('	$S/pomelo-compositor/usr/share/licenses/pomelo-compositor/wlroots/')
w('')
w('# 各套件的授權檔與最後整理：加 README、strip、搬進 buildroot、寫出檔案清單')
w('# /etc 底下的是設定檔（使用者改過的不會被升級蓋掉）；名稱有 pomelo 的資料夾歸這個套件')
w('finish() {   # $1 = 套件名  $2 = bin（有執行檔）或 meta')
w('	local d=$S/$1')
w('	mkdir -p $d/usr/share/doc/$1 $d/usr/share/licenses/$1')
w('	echo "Pomelo %{version}" > $d/usr/share/doc/$1/README')
w('	cp LICENSE $d/usr/share/licenses/$1/LICENSE')
w('	if [ "$2" = bin ]; then')
w('		find $d/usr -type f \\( -perm -u+x -o -name "*.so.*" -o -name "*.so" \\) -exec sh -c \\')
w("			'file -b \"$1\" | grep -q ELF && strip --strip-unneeded \"$1\"' _ {} \\; 2>/dev/null || true")
w('		# Fedora／RHEL 的慣例：共用函式庫是 755；RHEL 9 的 rpm 只替有執行權限的 .so 產生「提供」宣告')
w('		find $d/usr -type f \\( -name "*.so.*" -o -name "*.so" \\) -exec chmod 755 {} +')
w('	fi')
w('	cp -a $d/. %{buildroot}/')
w('	(cd $d && find . -mindepth 1 \\( -type f -o -type l \\) | sed "s|^\\.||" | sort) | while read -r f; do')
w('		case "$f" in')
w('			/etc/*) echo "%%config(noreplace) \\"$f\\"" ;;')
w('			/usr/share/licenses/*) echo "%%license \\"$f\\"" ;;')
w('			*) echo "\\"$f\\"" ;;')
w('		esac')
w('	done > $L/$1.lst')
w('	(cd $d && find . -mindepth 1 -type d | sed "s|^\\.||" | sort) | grep -i pomelo | sed \'s|.*|%%dir "&"|\' >> $L/$1.lst')
w('}')
w('')
# 各套件額外的授權檔
extra = {
    'pomelo-pdf': ['pomelo-pdf/AGL-LICENSE.txt'],
    'libpomelo0': ['libpomelo/third-party/nanosvg-LICENSE.txt'],
    'pomelo-viewer': ['libpomelo/third-party/nanosvg-LICENSE.txt'],
    'pomelo-paint': ['libpomelo/third-party/nanosvg-LICENSE.txt'],
    'pomelo-input': ['pomelo-input/third-party/librime-LICENSE.txt'],
    'pomelo-assistant': ['pomelo-assistant/third-party/OpenCC-LICENSE.txt', 'pomelo-assistant/third-party/Unicode-LICENSE.txt'],
}
for p in PKGS:
    rn = rname(p)
    if p['name'] == 'pomelo-browser':
        w('%if !0%{?rhel}')
    for e in extra.get(p['name'], []):
        w('mkdir -p $S/%s/usr/share/licenses/%s; cp %s $S/%s/usr/share/licenses/%s/' % (rn, rn, e, rn, rn))
    w('finish %s %s' % (rn, 'bin' if p['kind'] == 'bin' else 'meta'))
    if p['name'] == 'pomelo-browser':
        w('%endif')
w('')

# ---- 子套件 ----
for p in PKGS:
    fed_n, el_n = rname(p, False), rname(p, True)
    rn = fed_n
    desc = p['desc'].replace('%', '%%')
    browser = p['name'] == 'pomelo-browser'
    if browser:
        w('%if !0%{?rhel}')
    w('%%package -n %s' % rn)
    w('Summary:        %s' % desc)
    lf, le = license_of(p, False), license_of(p, True)
    if lf == le:
        w('License:        %s' % lf)
    else:
        w('License:        %s%s' % (lf, '%{?rhel: AND LGPL-2.1-only}'))
    if p['kind'] == 'meta':
        w('BuildArch:      noarch')
    req_f, req_e = rpmdeps(p['depends'], False), rpmdeps(p['depends'], True)
    rec_f, rec_e = rpmdeps(p['rec'], False), rpmdeps(p['rec'], True)
    sg = SUGG.get(p['name'], '')
    sug_f, sug_e = rpmdeps(sg, False), rpmdeps(sg, True)
    for l in dep_lines('Requires', req_f, req_e) + dep_lines('Recommends', rec_f, rec_e) + dep_lines('Suggests', sug_f, sug_e):
        w(l)
    if p['name'] == 'pomelo-dm':
        w('Requires(pre):  shadow-utils')
    if p['name'] == 'pomelo-compositor':
        w('# Fedora／Rocky 的 libseat 沒有內建 seatd，要 seatd 服務（%post 會啟用）')
        w('Requires:       seatd')
    if p['name'] == 'libpomelo0':
        w('Provides:       libpomelo0 = %{version}-%{release}')
        w('# 0.40 起 libpomelo-devel 不在「dnf install ./*.rpm」的範圍（放在「開發用」資料夾）：舊版裝過的話它嚴格相依舊的')
        w('# libpomelo0，dnf 會直接報衝突；升級時讓 libpomelo0 把舊的開發套件換掉')
        w('Obsoletes:      libpomelo-devel < 0.40')
    w('')
    w('%%description -n %s' % rn)
    w(desc)
    w('Pomelo 是輕量、省資源的 X11 桌面。這個套件是其中的一個元件，可以單獨安裝，或安裝 pomelo-desktop 取得完整桌面。')
    w('')
    for m in ('pre', 'post', 'preun', 'postun'):
        fp = os.path.join(HERE, 'scripts-rpm', '%s.%s' % (p['name'], m))
        if os.path.exists(fp):
            w('%%%s -n %s' % (m, rn))
            w(open(fp, encoding='utf-8').read().rstrip('\n'))
            w('')
    if p['name'] == 'libpomelo0':
        w('%%post -n %s -p /sbin/ldconfig' % rn)
        w('%%postun -n %s -p /sbin/ldconfig' % rn)
        w('')
    w('%%files -n %s -f %%{_builddir}/pomelo-lists/%s.lst' % (rn, rn))
    if browser:
        w('%endif')
    w('')

w('%changelog')
w('* Fri Nov 27 2026 pake <pake@fedora.tw> - %s-1' % VERSION)
w('- Pomelo %s：從原始碼建置的 SRPM（packaging/build-srpm.sh 產生），內容與 dist/ 底下發行的 .rpm 相同' % VERSION)
w('- 完整更新紀錄見原始碼包裡的 CHANGELOG.txt')

# 註解行裡的 % 要寫成 %%（rpm 會展開註解裡的巨集，甚至執行 %if）
O = [l.replace('%', '%%') if l.lstrip().startswith('#') else l for l in O]
sys.stdout.write('\n'.join(O) + '\n')
