第三方原始碼（只放建置要用的原始碼壓縮檔，授權各自獨立；Pomelo 本身是 GPL-3.0-or-later）

wlroots-0.17.1.tar.gz          pomelo-compositor 私有附帶的 libwlroots（MIT）。補丁在 ../docker/wlroots-0.17.1-client-list-no-override-redirect.patch，
                               說明見 wlroots/NOTICE.txt
xcb-imdkit-1.0.9.tar.gz        Rocky／RHEL 9 沒有這個套件，pomelo-input 私有附帶（LGPL-2.1-only，見 xcb-imdkit/NOTICE.txt）
wayland-1.26.0.tar.xz          Rocky／RHEL 9 的系統 wayland 比 wlroots 0.17.1 要求的舊（需要 >= 1.22），meson 改用這份原始碼一起編進
pixman-0.46.4.tar.gz           pomelo-compositor 的私有目錄（兩者都是 MIT）；系統版本夠新的發行版（Fedora）不會用到
wraps/wayland.wrap、pixman.wrap  上面兩個原始碼包對應的 meson wrap 檔（wrapdb 原檔，雜湊值可對照）；預先放好原始碼，meson 就不會上網下載
meson-1.11.2.tar.gz            只有建置時用（不安裝）：pixman 0.46.4 要求 meson >= 1.3，Rocky／RHEL 9 的系統版本是 0.63；
                               用這份直接以 python3 執行，不需要網路、不需要 pip

重建 .rpm 時這些都在 SRPM 裡，rpmbuild --rebuild 不需要網路。
