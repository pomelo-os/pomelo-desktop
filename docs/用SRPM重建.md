# 用 SRPM 自己重建 Pomelo 的 .rpm

Pomelo 除了各發行版現成的 .rpm，也附一份**原始碼 RPM**：

| 檔案 | 說明 |
|---|---|
| `pomelo-0.43-1.src.rpm` | SRPM：裡面是 spec 與原始碼包（`pomelo-0.43-source.tar.gz`），重建不需要上網 |
| `pomelo.spec` | 同一份 spec，可以直接閱讀（一份 spec 含全部子套件） |

用它可以在自己的 Fedora 44／45、Rocky Linux／RHEL／AlmaLinux 9 上，從原始碼重建出和我們發行的套件一樣的 .rpm
（套件名稱、相依、檔案清單相同）。想改程式再打包、想確認發行的 .rpm 真的是這份原始碼編出來的，都可以這樣做。

## 前置

Fedora：

```sh
sudo dnf install rpm-build dnf-plugins-core
```

Rocky／RHEL／AlmaLinux 9：要先啟用 EPEL 與 CRB（libchewing、uthash 等在那邊）：

```sh
sudo dnf install epel-release dnf-plugins-core rpm-build
sudo dnf config-manager --set-enabled crb
```

## 方法一：rpmbuild --rebuild

```sh
rpm -Uvh pomelo-0.43-1.src.rpm                          # 解到 ~/rpmbuild/（SOURCES 與 SPECS）
sudo dnf builddep ~/rpmbuild/SPECS/pomelo.spec          # 裝建置需要的 -devel 套件（只要做一次）
rpmbuild --rebuild pomelo-0.43-1.src.rpm
```

建置相依請用 **spec** 裝（上面第二行），不要直接對 .src.rpm 做 `dnf builddep`：SRPM 的標頭是在 Fedora 上產生的，記的是 Fedora 的相依
（例如 `webkitgtk6.0-devel`、`xcb-imdkit-devel`），在 Rocky／RHEL 9 上找不到；spec 裡用 `%if 0%{?rhel}` 區分，由 dnf 依你的系統判斷。
`rpmbuild --rebuild` 與 mock 都會重新讀 spec，不受影響。

建好的套件在 `~/rpmbuild/RPMS/x86_64/`（`pomelo-desktop` 等只有 meta 的套件在 `noarch/`），新的 SRPM 在 `~/rpmbuild/SRPMS/`。
`Release` 會依你的發行版展開，例如 Fedora 44 是 `pomelo-terminal-0.43-1.fc44.x86_64.rpm`、Rocky 9 是 `…-0.43-1.el9.x86_64.rpm`。
整個過程不需要網路下載原始碼（wlroots、xcb-imdkit 等第三方原始碼和補丁都在 SRPM 的原始碼包裡）。

安裝：

```sh
cd ~/rpmbuild/RPMS
sudo dnf install ./x86_64/*.rpm ./noarch/*.rpm     # 或只裝要的，例如 sudo dnf install ./x86_64/libpomelo-0.43* ./x86_64/pomelo-terminal-0.43*
```

## 方法二：mock（乾淨的環境，不弄髒本機）

```sh
sudo dnf install mock && sudo usermod -aG mock $USER      # 第一次，重新登入後生效
mock -r fedora-44-x86_64 --rebuild pomelo-0.43-1.src.rpm
mock -r rocky+epel-9-x86_64 --rebuild pomelo-0.43-1.src.rpm    # Rocky 9（要有 mock-core-configs 的 rocky+epel-9 設定）
```

結果在 `/var/lib/mock/<設定名>/result/`。

## 要改程式再打包

```sh
rpm -ivh pomelo-0.43-1.src.rpm                 # 解到 ~/rpmbuild/SOURCES 與 SPECS
# 改 ~/rpmbuild/SOURCES/pomelo-0.43-source.tar.gz 裡的程式，或在 spec 裡加 Patch
rpmbuild -ba ~/rpmbuild/SPECS/pomelo.spec
```

## 補充

- **spec 的樣子**：一個 `pomelo` 本體加上 56 個子套件（`%package -n pomelo-terminal` 等；Rocky 9 沒有 WebKitGTK 6.0，少了 `pomelo-browser`，共 55 個）。
  Fedora 與 RHEL 9 系的差別用 `%if 0%{?rhel}` 區分。每個子套件的檔案清單是 `%install` 裡依安裝結果寫出來的（`/etc` 底下是 `%config(noreplace)`、授權檔是 `%license`）。
- **私有附帶的函式庫**：`pomelo-compositor` 自己附一份 wlroots 0.17.1（套了一個補丁，說明在 `packaging/third-party/wlroots/NOTICE.txt`），
  Rocky 9 還附 wayland、pixman；`pomelo-input` 在 Rocky 9 附 xcb-imdkit。它們裝在 `/usr/lib64/pomelo-compositor/`、`/usr/lib64/pomelo-input/`，
  用 rpath 載入，不會對外宣稱提供，也不會蓋掉系統的版本。Rocky 9 的 meson 太舊，建置時改用原始碼包裡的 meson（只在建置時用，不安裝）。
- **編譯時間**：我們的測試機（12 核心）上約 3 分鐘；`pomelo-compositor` 的 wlroots 在 Rocky 9 要連 wayland、pixman 一起編。
- **編譯旗標**：spec 會清掉 rpm 放進環境的 `CFLAGS`／`LDFLAGS`（-flto、annobin 等），用各 Makefile 自己的旗標（堆疊保護、PIE、FORTIFY、完整 RELRO），跟發行的 .rpm 一樣。
- **跟發行的 .rpm 的差別**：套件名稱、檔案清單、權限、相依與腳本逐一比對過，只有自動算出的共用函式庫相依多幾行（`libpomelo-devel` 多 `libpomelo.so.0`；Rocky 9 的 `pomelo-compositor` 多系統 wayland／pixman 的 soname，系統套件本來就有）；二進位檔本身因編譯時間與路徑不同，不會逐位元相同。
- **只重建一部分**：spec 一次建全部子套件；要少裝就安裝時只挑需要的 .rpm。
- **簽章**：SRPM 與 .rpm 沒有 GPG 簽章，`rpm -K` 會顯示沒有簽章，`dnf install ./xxx.rpm` 安裝本機檔案時預設不檢查簽章。
- **arm64**：這份 spec 沒有在 aarch64 上驗證過。
