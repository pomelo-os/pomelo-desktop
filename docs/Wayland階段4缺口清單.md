# Wayland 階段 4：各程式需要的 libpomelo 能力與缺口（2026-11-20，第 1 步完成時盤點）

階段 4＝把還走 XWayland 的 Pomelo 程式改成原生 Wayland（見 Wayland轉移計畫.md）。第 1 步只動 libpomelo、compositor 與共用基礎，
這份清單是之後各批轉程式的依據。程式的主體在第 1 步沒有動。

## 第 1 步補好的 libpomelo 能力（pomelo-wl.h；X 的程式碼路徑完全沒動）

| 能力 | API | 說明 |
|---|---|---|
| 拖放（目標） | `pmwl_dnd_target`、`pmwl_dnd_accept`、`pmwl_dnd_fetch`、`pmwl_dnd_files`、`pmwl_dnd_has`、`pmwl_dnd_mimes`、`pmwl_dnd_action`；事件 `PMW_DND_ENTER／MOTION／LEAVE／DROP` | 登記收得下的格式就自動接受；同一程式內拖放也行；放下後程式回到 `pmwl_next` 時函式庫自動 `finish` |
| 拖放（來源） | `pmwl_drag_start`（自訂格式＋資料回呼）、`pmwl_drag_start_files`（text/uri-list＋text/plain）、`pmwl_drag_active`、`pmwl_drag_action`；事件 `PMW_DND_END` | 拖曳圖示（cairo 圖）、copy／move／ask、取消（Esc 由 compositor 處理）、10 秒逾時 |
| pm_ui 層 | `pm_ui_on_drop` 原生也能用；新 `pm_ui_drag_files(u, paths, n, icon, hot_x, hot_y)` | pomelo-network 的「拖 .conf／.ovpn 進視窗」原生測過 |
| 剪貼簿任何格式 | `pmwl_clip_set_type(s)`、`pmwl_clip_get_type`、`pmwl_clip_has_type`、`pmwl_clip_types` | image/png、text/uri-list、自訂格式；文字格式自動補齊（UTF8_STRING、STRING…）；最多 64 MB |
| primary selection | `pmwl_primary_set`、`pmwl_primary_get` | 終端機、文字編輯的選取＋中鍵貼上；只有文字 |
| 游標形狀 | `pmwl_cursor(win, PMWL_CURSOR_*)` | 15 種（文字、手、抓、十字、四種縮放、移動、不能放、等待、複製、隱藏） |
| 視窗屬性 | `pmwl_set_title`、`pmwl_set_app_id`、`pmwl_set_min_size`、`pmwl_set_max_size`、`pmwl_fullscreen`、`pmwl_maximize`、`pmwl_minimize`、`pmwl_is_fullscreen／maximized` | 狀態從 configure 追蹤（`PMW_SIZE` 時看） |
| 輸入 | 事件 `PMW_KEYUP`（`pmwl_want(PMWL_IN_KEYUP)`）、`PMW_KEY` 的 `button`＝evdev 代碼、`x`＝重複；滑鼠側鍵 8／9；水平捲動按鍵 6／7；精細捲動 `PMW_SCROLL_FINE`（`PMWL_IN_SCROLL_FINE`，1/256 像素） | 舊程式不 `pmwl_want` 就收不到新事件，行為不變 |
| IME | `PMW_PREEDIT`（`PMWL_IN_PREEDIT`）、`pmwl_ime_purpose`（密碼、終端機…） | 輸入框自己畫預編輯字串；確定的字照舊是只有 text 的 `PMW_KEY` |
| 相對滑鼠、快捷鍵抑制 | `pmwl_pointer_lock`（`PMW_RELMOTION`、`PMW_POINTER_LOCK`）、`pmwl_shortcuts_inhibit` | 虛擬機器、遠端桌面的畫面視窗 |
| 防止閒置 | `pmwl_idle_inhibit` | 取代 `XResetScreenSaver` 每 30 秒戳一次（player、slides、vm、remote） |
| 子畫面 | `pmwl_subsurface`、`pmwl_sub_move`、`pmwl_sub_resize` | 影片、虛擬機器畫面貼在視窗上，自己畫自己送、不同步 |

compositor 補的（pomelo-compositor）：
- `seat.c`：`request_start_drag`／`start_drag`（指標抓取、拖曳圖示 scene 跟著游標、Esc 取消、結束後補送 enter）。
- 新檔 `xdnd.c`：**X 程式 → 原生 Wayland 程式**的拖放橋（wlroots 0.17 完全沒做這個方向）。X 程式拖東西時指標焦點留在它的 X 視窗
  （等於 implicit grab），游標底下最上面是原生視窗時把一個蓋滿螢幕、XdndAware 的看不見 X 視窗拉到最上面接 XdndEnter／Position／Drop，
  換成 wl_data_device 的 enter／motion／drop，資料向 X 來源 XConvertSelection 再寫進管線。不支援 INCR（超大資料）。
- wlroots patch（`packaging/docker/wlroots-0.17.1-client-list-no-override-redirect.patch` 加第二個檔）：原生 → XWayland 放下時 wlroots
  會在 XdndDrop 後立刻送 XdndLeave 並拒絕資料請求；修一行。**沒有這個 patch，原生→X 的放下收不到東西**（拖過去、位置都對，放下沒資料）。

## 轉換方式（所有程式共通）

這些程式都是 Xlib＋cairo-xlib（或 Xft）自己寫事件迴圈。轉換＝把視窗與繪圖換成 `pmwl_window`／`pmwl_begin`／`pmwl_end`
（cairo 記憶體影像，不用 pixmap、不用 `XCopyArea`），事件迴圈換成 `pmwl_next`（跟 X 事件對照：`PMW_DOWN／UP／MOTION／SCROLL／KEY／SIZE／EXPOSE／CLOSE／FOCUS_*`，
keysym 與修飾鍵位元跟 X 一樣，所以 `XK_*`、`ControlMask` 的比對程式碼不用改）。選單用 `pmwl_menu`（取代 `pm_popup`）、檔案對話窗用
`pm_file_dialog`、詢問用 `pm_ask`（都已經原生）。外部 fd（pty、ffmpeg 管線、D-Bus）用 `pmwl_next_fds`。
X11 工作階段若要一直保留，大程式需要一層雙後端的薄包裝（見最後「需要決定的事」）。

## 各程式需要什麼

「已有」＝第 1 步之前或第 1 步完成就可用；「缺」＝libpomelo／compositor 還沒有，要在該批轉換時補；「程式內」＝程式自己要改，不是函式庫缺口。

### 第 A 批：小而單純（先轉，驗證流程）——**2026-11-20 完成（calc、edit、viewer、system --about 都已原生雙後端）**
| 程式 | 現在的 X 用法 | 需要的能力 | 缺口 |
|---|---|---|---|
| pomelo-calc（1.3k 行） | 視窗、XLookupString、剪貼簿（XSetSelectionOwner） | pmwl_window、剪貼簿文字、固定大小（min＝max） | 已有 |
| pomelo-edit（2.6k） | 視窗、XIC＋Xutf8LookupString、剪貼簿、`pm_dnd`（收檔案）、`pm_popup` | 輸入法（`pmwl_ime`＋`PMW_PREEDIT`）、剪貼簿、`pmwl_dnd_target`（uri-list）、`pmwl_menu`、`pmwl_primary_*`（選取貼上） | 已有 |
| pomelo-viewer（2.3k） | 視窗、全螢幕（`_NET_WM_STATE`）、`XDefineCursor`、`pm_dnd`、剪貼簿 | `pmwl_fullscreen`、`pmwl_cursor`（隱藏游標）、`pmwl_dnd_target`、`pmwl_clip_set_type("image/png")` | 已有 |
| pomelo-system `--about`（小視窗） | 一個 `XCreateWindow`＋`XSetWMNormalHints` | `pmwl_window`＋固定大小 | 已有；程式內：`ConnectionNumber` 6 處是 X 事件 fd（pm_ui 路徑已原生，`--about` 要換成 pmwl_next） |
| pomelo-display | 只有 `XRRGetScreenResources` 取預設值 | 已原生（pmwl_heads） | 程式內：只剩 X11 路徑的 XRandR，不用動 |

### 第 B 批：中型文件／圖像程式——**2026-11-20 完成（paint、writer、sheet、slides、pdf 都已原生雙後端）**；仍缺：paint 的自訂筆刷游標與壓力感應（X11 版也沒有，用十字游標）；slides 雙螢幕簡報者畫面只編譯、未實測；edit 預編輯畫法（pomelo-input 不送預編輯字串）未實測
| 程式 | 現在的 X 用法 | 需要的能力 | 缺口 |
|---|---|---|---|
| pomelo-paint（3.2k） | 後備 pixmap＋`cairo_xlib_surface`、剪貼簿（image/png）、`pm_dnd`、15 種 `XCreateFontCursor`、XIC | `pmwl_begin` 直接畫、`pmwl_clip_*_type`（image/png 貼上與複製）、`pmwl_dnd_target`、`pmwl_cursor`（十字、手、移動、四向縮放；**自訂游標**如筆刷形狀要 wl_pointer.set_cursor＋自己的 surface，目前只有 15 種形狀） | 缺：自訂游標圖；壓力感應（tablet-v2）若要 |
| pomelo-writer／sheet／slides（5.1～5.9k；共用 pm_ui_run 的對話窗） | XIC、剪貼簿、`pm_popup` 7～9 處、`pm_file_dialog`、`pm_ask`；slides 簡報全螢幕＋`_NET_WM_STATE` | `pmwl_ime`＋`PMW_PREEDIT`（編輯區要畫預編輯）、剪貼簿（文字＋之後可加 HTML／圖片）、`pmwl_menu`、`pmwl_fullscreen`、`pmwl_idle_inhibit`（簡報）、`pmwl_cursor`（文字 I 形） | 已有；程式內：三個程式都已把對話窗走 pm_ui_run，主視窗要換 |
| pomelo-pdf（24.7k，其中 pomelo-pdf.c 7.4k 是介面） | `XDefineCursor` 3＋`XCreateFontCursor` 7、全螢幕、`pm_dnd`、剪貼簿 | 同上＋滑鼠滾輪精細捲動（`PMW_SCROLL_FINE`，翻頁手感）、`pmwl_cursor`（手、十字） | 已有；pdf 引擎（pdf-*.c）與 X 無關，不用動 |

### 第 C 批：檔案管理與終端機（互動最多）——**2026-11-20 完成（見本節最後的「第 C 批完成後」）**
| 程式 | 現在的 X 用法 | 需要的能力 | 缺口 |
|---|---|---|---|
| pomelo-files（2.9k） | **自己做的 XDND 來源＋目標**（`XdndAware`、`XSetSelectionOwner(XdndSelection)`、拖曳圖示用 override-redirect 視窗＋Shape＋`XGrabPointer`）、`XQueryPointer`、剪貼簿（複製檔案）、`XMoveWindow`（拖曳圖示）、`pm_popup` | `pmwl_drag_start_files`（拖出去，含圖示與 copy／move）、`pmwl_dnd_target`＋`pmwl_dnd_files`（拖進來，**自己的視窗內也要能拖：已測同程式內拖放**）、`pmwl_clip_set_types`（`text/uri-list`＋`x-special/gnome-copied-files` 讓複製貼上跨程式）、`pmwl_menu`、`pmwl_cursor`（不能放的游標：`pmwl_drag_action()==0`） | 已有。**注意**：拖曳進行時來源視窗收不到滑鼠事件（會收到 `PMW_LEAVE`），程式的「拖曳中」狀態要用 `PMW_DND_END` 結束；拖放目標高亮用 `PMW_DND_MOTION` 的座標與 `pmwl_dnd_accept(NULL,0,0)` 拒絕不能放的列 |
| pomelo-terminal（2.6k） | **Xft 直接畫字**（`XftDrawRect`、`XftDrawString`）、XRender、`XCopyArea` 後備、XIC、剪貼簿＋PRIMARY（選取貼上）、`pm_dnd`、`pm_popup` | `pmwl_primary_set／get`（選取＝放上、中鍵貼上）、剪貼簿、`pmwl_ime_purpose(PMWL_IME_TERMINAL)`＋`PMW_PREEDIT`（游標處畫預編輯）、`pmwl_dnd_target`（拖檔案進來＝貼上路徑，text/uri-list）、`pmwl_cursor`（I 形）、`PMW_SCROLL_FINE`（捲動）、`pmwl_next_fds`（pty fd）、鍵盤全部經 xkb（Ctrl+Shift+C/V 等照舊）、按住重複由 libpomelo 做（`PMW_KEY.x=1` 可識別） | 已有。**程式內最大工程：Xft 繪字要換成 cairo（FreeType／pango）畫格狀文字**——不是 libpomelo 缺口，但終端機轉換的主要工作量；注意字元格對齊、粗體／斜體、全形、底線與游標形狀、XRender 的抗鋸齒 |

**第 C 批完成後（2026-11-20）**

- 兩個程式都已雙後端（`pmwl_connect()`；X 後端行為不變）。上表的缺口實際只多出一個：`pmwl_next_fds` 要等的 fd 數（終端機每分頁一個 pty）從 16 提高到 48。
- 檔案管理員：用到 `pmwl_drag_start_files`、`pmwl_dnd_target／accept／files`、`pmwl_clip_set_types／get_type／has_type`、`pmwl_menu`、`pmwl_set_title`、`pmwl_ime`（輸入框）、`PMW_PREEDIT`。
  單一實例交接與檔案對話窗角色：檔案管理員本來就沒有「同時只開一個視窗」（Ctrl+N 另開行程），也不當檔案對話窗，所以不適用。
- 終端機：用到 `pmwl_primary_set／get`、`pmwl_clip_set／get`、`pmwl_ime_purpose(TERMINAL)`＋`pmwl_ime`、`PMW_SCROLL_FINE`、`pmwl_dnd_target`、`pmwl_next_fds`（pty）、`pmwl_xkey`、`pmwl_menu`。
  Xft → cairo 的畫法差異見 `docs/Wayland轉移計畫.md` 階段 4 第 3 步。
- **仍缺／沒驗證**：
  - 檔案管理員：原生拖曳圖示沒有「＋」「不能放」角落標記；同資料夾內 Ctrl 拖曳複製（原生）不支援；ask 動作沒有 UI；沒有框選（X 版也沒有）；拖放來源是 XWayland 的超大資料（INCR）不支援；
    掛載／退出外接裝置的流程沒有實機測（沒有外接裝置）；縮放螢幕（HiDPI）沒測。
  - 終端機：沒有搜尋功能、沒有響鈴（X 版也沒有）；pomelo-input 不送預編輯字串（終端機與檔案管理員畫預編輯的程式碼只編譯過、沒有實測，要 fcitx5／ibus 之類會送預編輯的輸入法才能測）；視窗大小無法以整格為單位（Wayland 沒有 resize increment）；
    字型 dpi 固定 96；URL 只有「選取後右鍵開啟連結」（X 版同）；`PMW_SCROLL_FINE` 水平捲動沒用；焦點事件（`CSI ?1004h`）沒測。
  - 兩個程式都沒在真實 GPU／實機的 compositor 上測，也沒在 Fedora／Rocky／Debian 的容器裡重新建置驗證（只在 Ubuntu 24.04 主機編）。

### 第 D 批：視窗類外殼與提示窗——**2026-11-20 完成（見本節最後的「第 D 批完成後」）**
| 程式 | 現在的 X 用法 | 需要的能力 | 缺口 |
|---|---|---|---|
| pomelo-screenshot（1.8k） | `XGetImage` 抓整個螢幕、`XGrabPointer／Keyboard／Key`（選區時獨佔）、全螢幕覆蓋層視窗、`XQueryPointer`（選視窗）、剪貼簿（image/png） | 抓畫面已有 `pmwl_capture`（錄影已用）；覆蓋層用 `pmwl_layer`（overlay、全螢幕、kb=1 獨佔）；`pmwl_clip_set_type("image/png")`；`pmwl_cursor(PMWL_CURSOR_CROSSHAIR)`；選視窗用 `pmwl_toplevels`／`_POMELO_WL_STACK`（compositor 已寫） | 已有；程式內：多螢幕座標用 `pmwl_outputs` |
| pomelo-polkit（0.5k）、pomelo-keyring 提示窗、system 密碼窗、pomelo-launcher | `XGrabKeyboard／Key`、`XSetInputFocus`、無外框置中視窗 | `pmwl_layer`（overlay、kb=1）或一般視窗＋`pmwl_shortcuts_inhibit`；`PMW_KEY` 的密碼欄不經輸入法（`pmwl_ime_purpose(PMWL_IME_PASSWORD)`） | 已有（launcher、keyring 管理視窗已原生；提示窗在另外的模式還走 X） |
| pomelo-power（0.4k）、pomelo-notify、pomelo-session | 只留 X 做 IPC（根視窗屬性、IDLETIME）；power 的閒置偵測仍讀 X 的 IDLETIME | 閒置偵測原生版＝ext-idle-notify（compositor 已有，libpomelo 還沒包） | **缺：`pmwl_idle_*`（ext-idle-notify 用戶端）**——要拿掉 X 連線時才需要；現在 compositor 把原生輸入歸零 X 的 IDLETIME，照舊可用 |
| pomelo-lock 的密碼視窗（X11 路徑） | 已有原生路徑（ext-session-lock） | — | 不用動；X11 工作階段保留 X 版 |
| pomelo-assistant／panel／display／greeter／launcher／control-center／screensaver／archive（混合者） | 主畫面原生，X 連線只做 IPC 或 X11 路徑 | — | 屬階段 3 的「拆掉 xbridge 的 X 替身與 `_POMELO_WL_*`」，不是階段 4 的轉換；pomelo-archive 的 gui-browse.c 還走 X（`pm_dnd`、`pm_popup`，同第 B 批做法） |

**第 D 批完成後（2026-11-20）**

- 已雙後端（`pmwl_connect()`／`pmwl_has_layer()`；X 後端行為不變）：pomelo-screenshot、pomelo-polkit、pomelo-power、pomelo-keyring 的密碼提示窗（--daemon 開的）。pomelo-lock 本來就原生，確認原生路徑沒有 X 殘留。
- 新增的 libpomelo 能力只有兩項：`pmwl_idle_watch`／`pmwl_idle_clear`／`pmwl_can_idle`＋事件 `PMW_IDLE`（ext-idle-notify-v1 用戶端；協定 XML 放 `libpomelo/protocol/`），`pmwl_clip_owned`（剪貼簿還是不是我們放的；截圖拷貝後留著服務用）。
- 做法：
  - 截圖：選取範圍＝每個螢幕一張 overlay 層全螢幕 layer 視窗（第一張獨佔鍵盤），畫面是先 `pmwl_capture` 拍好的凍結畫面；工具列、倒數、縮圖也是 layer 視窗（圓角外面透明）。
    **仍要臨時連 XWayland 的兩件事**：`_POMELO_RECORDING`（錄影狀態，選單列計時與 `--stop`／`--pause` 看的）與 `_POMELO_WL_STACK`（點選視窗的視窗清單；pmwl_toplevels 沒有位置與大小）。
    連不上 X 時：錄影照錄但選單列沒有計時；「視窗」模式只剩範圍選取。
  - polkit／keyring 提示窗：overlay 層、`kb=1` 獨佔鍵盤、不啟用輸入法（密碼只經過 PMW_KEY）；沒有 fd 可交給 glib／select，改用計時器取事件（有視窗 20～40 毫秒、沒有時 250～500 毫秒）。
  - power：每個步驟（保護程式、鎖定、關螢幕、休眠）各登記一個 idle 監看；設定改了（PMW_CONF）或電池／市電換了就重新登記；有輸入（`PMW_IDLE` x=0）就把「做過了」旗標清掉。
    只剩 `_POMELO_LOCKED`（鎖定狀態）要臨時連 XWayland——ext-session-lock 沒有「問現在鎖了沒」的辦法。
- **其他混合程式的 X 連線逐一判斷（不動 xbridge 的 `_POMELO_WL_*`）**：
  | 程式 | 剩下的 X 用途 | 判斷 |
  |---|---|---|
  | pomelo-session | `_NET_SUPPORTING_WM_CHECK`、`_POMELO_PANEL_READY`（等 WM 與面板就緒）、`wm_already_present` | **IPC 必要**：面板在根視窗寫 `_POMELO_PANEL_READY`；要拆得先決定 panel↔session 的就緒訊號換成什麼（socket 或 fd），與 pomelo-wm 的 X11 工作階段共用，留到階段 5 一起決定 |
  | pomelo-panel | `_POMELO_SPAWN`、輸入法／播放器／錄影屬性、`_POMELO_PANEL_READY`、螢幕使用時間的 IDLETIME | **IPC 必要**（同上，pomelo-input、播放器、截圖都在寫這些屬性）；IDLETIME 可改 `pmwl_idle_watch`（API 已備，沒有急迫性，因為 X 連線本來就要留） |
  | pomelo-assistant（小柚） | `_POMELO_ASSISTANT` 單一實例與轉交、`_POMELO_LOCKED`、IDLETIME、`_POMELO_WL_*` | **IPC 必要**；IDLETIME 同面板可改 `pmwl_idle_watch` |
  | pomelo-screensaver | `_POMELO_LOCKED`（鎖定中不啟動） | **IPC 必要**（同 power） |
  | pomelo-display | 無（原生時 `wl_mode` 完全不開 X；X 路徑的 XRandR 留給 X11 工作階段） | 已拆 |
  | pomelo-lock | 無（原生路徑，`DISPLAY` 不設定也能鎖） | 已拆 |
  要把「必要的 IPC」也拆掉，需要一組不靠 XWayland 的程式間訊號（`$XDG_RUNTIME_DIR` 的 socket 或 compositor 的自訂協定），這是階段 5（X11 工作階段的去留）的前提，不在階段 4。
- **仍缺／沒驗證**：
  - 真的 polkit 流程沒有實機測（需要真 polkit 授權與 root；只測了 `--demo` 假後端的 UI、錯誤密碼、取消、切換身分、按鍵不外漏）。polkit 的 session／listener 程式碼沒改。pomelo-backup、cluster、doctor 的 pkexec 流程照舊（它們呼叫 pkexec，由這個代理顯示視窗）。
  - 在沒有 XWayland 的環境：截圖「視窗」模式與選單列錄影計時退化（見上）。
  - 電源：真 logind 的 PrepareForSleep 路徑、真的睡眠／醒來、實機螢幕關閉；保護程式的 SIGUSR1 交棒只用假程式測。
  - 螢幕縮放（HiDPI）：覆蓋層與縮圖在縮放螢幕上沒測。
  - 截圖的縮圖「拷貝」選單項、「用繪圖編輯」、「在檔案中顯示」只測到選單顯示，沒逐項點。
  - 多螢幕時工具列／倒數／縮圖放在哪個螢幕由 compositor 決定（游標所在的螢幕）；X 後端是 `pm_pointer_mon()`，行為相同但原生版沒有指定螢幕的能力。

### 第 E 批：最麻煩——**2026-11-20 完成（影音播放器、虛擬機器畫面視窗、遠端桌面都已原生雙後端）**

**第 5 步新增的 libpomelo 能力**（舊程式不受影響：新事件型態加在列舉最後面、新函式只是新增）：

| 能力 | API | 說明 |
|---|---|---|
| 自訂游標圖 | `pmwl_cursor_image(win, cairo影像, 熱點x, 熱點y)` | ARGB32（預乘）影像，最大 256×256，內容複製；用 `wl_pointer.set_cursor`＋共用的游標 surface（cursor-shape 做不到）。`pmwl_cursor()` 會取消它。來賓游標（虛擬機器、遠端桌面）用 |
| frame callback | `pmwl_frame_request(win)`、`pmwl_frame_wait(win)`、事件 `PMW_FRAME` | 下一次 `pmwl_end` 順便掛一個 `wl_surface.frame`；回傳 1＝上一個還沒回來，影片／整張重畫的程式先別畫（超過 250 毫秒當作回來了，視窗被遮住時不會卡死）。影片不丟格、不白白重畫 |
| 剪貼簿變了 | 事件 `PMW_CLIP`（`x`＝有沒有內容） | 別的程式放了新東西、或視窗拿到鍵盤焦點時送一次；自己放的也會收到，用 `pmwl_clip_owned()` 分辨。虛擬機器、遠端桌面的剪貼簿同步用 |
| 掃描碼 | `pmwl_scancode(evdev碼)` | evdev 按鍵碼（`PMW_KEY.button`）→ PC 掃描碼 set 1（延伸鍵加 0x100、Pause＝0xffff）；遠端桌面、虛擬機器不再看 XKB 按鍵名稱 |
| 其他 | `pmwl_fd()`、`pmwl_pointer_hint(win, x, y)` | `pmwl_fd`：程式要自己跟別的事件（FreeRDP 的 WaitForMultipleObjects）一起等 Wayland fd；`pmwl_pointer_hint`：鎖住滑鼠時告訴 compositor 來賓游標的位置（放開鎖定時游標會出現在那裡；目前沒有程式用，因為 vm／remote 都是絕對座標） |

**沒補、並說明理由**：
- **xdg-activation**：E 批程式用不到（單一實例交接改用視窗清單 `pmwl_toplevel_do(ACTIVATE)`，跟文字編輯器同做法）；compositor 已支援，之後有程式要「啟動別的程式並把焦點帶過去」再包。
- **HiDPI／fractional-scale**：評估結果**不做**。compositor 的輸出沒有縮放設定（`pomelo-compositor` 的 output.c／outmgr.c 沒有 `scale`，`wlr_output_layout` 一律 1×，`pmwl_heads` 的 `scale` 永遠是 1），
  程式端就算綁 `wp_fractional_scale_v1` 也只會收到「1.0」，沒有東西可驗證；要等 compositor 先有輸出縮放（設定程式、output-management 套用 scale、xdg-output 邏輯座標、XWayland 的縮放策略）再做，是階段 3 延後的那項，不屬於 E 批。
  現況：原生程式在縮放螢幕上是 1×（不糊但小）。
- **tablet-v2**：沒有程式要求（繪圖壓力感應 X11 版也沒有）。

| 程式 | 現在的做法（原生後端） | 缺口／沒做 |
|---|---|---|
| pomelo-player | 影片與音樂畫面本來就不是 X 視窗嵌入（自己的 ffmpeg 管線→cairo 影像；音樂用 mpg123／sndfile／libpulse-simple），所以不需要 libmpv 或子畫面：整個視窗 `pmwl_begin`／`pmwl_end`；影片播放時每次送出都 `pmwl_frame_request`，上一格還沒顯示就先不畫（`pmwl_frame_wait`）；全螢幕 `pmwl_fullscreen`、游標隱藏 `PMWL_CURSOR_HIDDEN`、防止閒置 `pmwl_idle_inhibit`（取代每 30 秒 `XResetScreenSaver`）、拖放 `pmwl_dnd_target`（text/uri-list）、精細捲動（`PMW_SCROLL_FINE`：清單一格 3 列、音量一格 5％，累積到整數才動；進度列滾一格 5 秒）、選單 `pmwl_menu` | **選單列的播放小圖示**：選單列從 X 根視窗的 `_POMELO_PLAYER_STATE` 讀狀態，所以有 XWayland 時臨時開一條 X 連線寫它（連不上就略過，播放器照常）。媒體鍵／`--toggle` 等指令與「同時只開一個視窗」、開檔轉交改用抽象 Unix socket（原生沒有根視窗屬性）。**X11 後端若有人用 `POMELO_BACKEND=x11` 開了第二個、而第一個是原生的，兩個不會互相認出來**（socket 與 X 屬性是兩套）。沒測：真的聲音輸出（測試環境沒有 PulseAudio，畫面上會出現「沒有聲音輸出」）、字幕、嵌入封面、M4A 轉碼提示、音樂庫分頁的點擊切換（只截到清單分頁）、HiDPI |
| pomelo-vm 畫面視窗（console.c） | VNC 用戶端不動；畫面畫在記憶體影像 `xsurf` 上（所有既有的局部重畫程式碼不動），主迴圈整張送給 compositor（上一張沒顯示出去就先等 frame callback）；全螢幕用 `pmwl_fullscreen`＋`pmwl_shortcuts_inhibit`（取代 `XGrabKeyboard`，Alt+Tab、Super 交給來賓）＋`pmwl_idle_inhibit`；來賓游標用 `pmwl_cursor_image`（VNC Cursor 偽編碼，0×0＝隱藏；沒有硬體游標時本機畫小圓點）；鍵盤用 `PMW_KEY.button`（evdev）→`pmwl_scancode`→QEMU 延伸按鍵事件（不靠 keysym 反查）；工具列選單 `pmwl_menu`；剪貼簿同步（ServerCutText／ClientCutText）；單一視窗檢查改用視窗清單（`pmwl_toplevels`）叫到前面；視窗大小跟著來賓解析度：`pmwl_resize` | 剪貼簿只有 **Latin-1**（傳統 VNC 剪貼簿；QEMU 的延伸剪貼簿編碼沒做），**只有原生後端有剪貼簿同步，X11 版本來就沒有**。相對滑鼠（pointer-constraints／relative-pointer）：**不適用**——這個畫面視窗用 USB 繪圖板的絕對座標，X11 版也沒有相對模式（libpomelo 的 `pmwl_pointer_lock` 備著，沒有程式用）。輸入法：不啟用（鍵盤原樣送給來賓，來賓自己處理輸入法）。Wayland 程式不能決定視窗位置，「視窗大小跟著畫面」只調大小不調位置。沒有拖放（X11 版也沒有）。沒測：真的 QEMU（USB 穿透、快照、光碟、儲存狀態、聲音通道）、`ExtendedDesktopSize`（解析度跟著視窗）、真來賓的帶透明度游標、HiDPI |
| pomelo-remote 連線視窗（session.c） | FreeRDP 不動；同 vm 的做法：畫面畫在記憶體影像上整張送；全螢幕＋快捷鍵抑制＋防止閒置；遠端游標 `pmwl_cursor_image`（把 RDP 游標圖解成預乘 ARGB；隱藏／預設分別對 `PMWL_CURSOR_HIDDEN／DEFAULT`）；鍵盤 `pmwl_scancode`；剪貼簿（CF_UNICODETEXT／CF_TEXT 與 `PMW_CLIP`；FreeRDP 2 的頻道在別的執行緒，所以剪貼簿工作丟給主迴圈處理，不在回呼裡碰 Wayland）；對話框（憑證、登入、中斷）本來就走 `pm_ui_run`，原生時是 xdg 視窗；`pmwl_fd` 讓 `WaitForMultipleObjects` 一起等 Wayland fd | 伺服器移動游標（`ptr_set_position` 的 XWarpPointer）：Wayland 不允許，本機游標留在原地。鎖定鍵（Caps／Num）同步：Wayland 沒有查詢 API，用最近一次事件的修飾鍵（Scroll Lock 不同步）。沒測：真的 Windows／xrdp 伺服器（只用 FreeRDP 3 自己的伺服器 API 寫的假伺服器：TLS＋NLA、未壓縮的 surface bits、游標、cliprdr）、動態解析度（disp 頻道，假伺服器沒做，所以全螢幕時是置中不放大）、RemoteFX／NSCodec／GFX 管線／H.264、聲音、磁碟機／印表機對應、FreeRDP 2（Ubuntu 22.04、Rocky 9 的版本；只在 Ubuntu 24.04 的 FreeRDP 3 建置測過）、HiDPI |
| pomelo-assistant（小柚）的 X 殘留、pomelo-screensaver | 已有原生路徑 | 不在階段 4 範圍 |

**第 E 批測試方法**（`pomelo-player／pomelo-vm／pomelo-remote/tests/`；`POMELO_TEST_DIR=/home/pake/.p4` 這種短路徑，先 `sh libpomelo/tests/wl-apps/setup.sh`）：
- 影片／音樂：ffmpeg 現場產生測試影片（`testsrc`＋正弦波）與 MP3，不放進 repo。
- 遠端桌面：**沒有真的 Windows 主機**，所以寫了 `pomelo-remote/tests/fake-rdp-server.c`（FreeRDP 3 的 server API，用 pomelo-build:24.04 容器編：`sh pomelo-remote/tests/build-fake-rdp.sh`，主機有 libfreerdp-server3 就能跑）；
  `md4hash.py` 產生 NLA 用的 SAM 檔（OpenSSL 3 沒有 md4）。伺服器把收到的鍵盤掃描碼、滑鼠旗標與座標、剪貼簿寫進記錄檔，畫面上也顯示，並送一個黃圈十字游標。
- 虛擬機器：沒有真的 QEMU，`pomelo-vm/tests/fake-qemu.py` 是最小的 VNC 伺服器（RFB 3.8、Raw、Cursor、QEMU 延伸按鍵）加 QMP（ctl／qmp 兩個 socket、`qemu.pid`），命令列含 `ctl.sock` 路徑所以 `vm_pid` 認得；**不碰使用者的虛擬機器**。
- 鍵盤：`libpomelo/tests/wl-apps/vkbd`（新）送標準 evdev 按鍵碼與修飾鍵狀態（wtype 會自己換一份 keymap，按鍵碼不對，測掃描碼不能用它）；`idleprobe`（新）用 ext-idle-notify 驗證防止閒置；剪貼簿用 clipget。

## 還沒做的共用缺口（依重要性）

1. ~~自訂游標圖~~ **第 5 步補好**（`pmwl_cursor_image`；vm、remote 用；paint 的自訂筆刷游標仍沒做，X11 版也只用字型游標）。
2. ~~frame callback~~ **第 5 步補好**（`pmwl_frame_request`／`pmwl_frame_wait`／`PMW_FRAME`；player、vm、remote 用）。
3. **HiDPI／fractional-scale**：第 5 步評估後**不做**——compositor 沒有輸出縮放設定，程式端沒東西可接也沒東西可驗證（理由見「第 E 批」）。要等 compositor 先有輸出縮放，再做 `wp_fractional_scale`＋viewporter（libpomelo 已有 viewporter）。
4. ~~ext-idle-notify 用戶端~~ **第 4 步補好**（`pmwl_idle_watch`；pomelo-power 已用）。
5. **tablet-v2**（paint 壓力感應；沒有人要求前不做）。
6. **xdg-activation**（程式啟動另一個程式時把焦點帶過去；compositor 已支援，libpomelo 沒包）：E 批用不到，沒有人要求前不做。
7. **多格式拖放來源的「ask」動作**目前只傳遞；沒有「問使用者複製或移動」的 UI。
8. **X 來源的 INCR**（超大拖放資料）不支援（xdnd.c）。

## A、B 批轉換時新增的共用做法（2026-11-20）

- `pmwl_to_xevent`／`pmwl_xkey`／`pmwl_resize`／`PMWL_POPUP`／`PMWL_XLATE`（pomelo-wl.h 最後一節）：雙後端程式共用同一份事件處理。
- 抽象 Unix socket 取代 X 根視窗屬性做「同時只開一個視窗」；開著的檔案清單寫 `$XDG_RUNTIME_DIR` 下的檔案（小柚讀）。

## 階段 4 完成後仍連 X 的程式與理由（2026-11-20 稽核：整個樹 grep `XOpenDisplay`／`xcb_connect`／`pm_ui_native`／`pmwl_connect`，pomelo-wm 不算）

**判讀**：下面是「Wayland 工作階段（有 pomelo-compositor、WAYLAND_DISPLAY）裡還會連 X（XWayland）的程式」。沒列在這裡的 Pomelo 自有圖形程式，Wayland 工作階段完全不連 X、`DISPLAY` 不設也能運作
（階段 2 的 `pm_ui_run` 設定程式、階段 3 的外殼、階段 4 的 A～F 批；A～E 批各程式的測試都用 `env -u DISPLAY` 啟動確認過；階段 2、3 的程式 2026-11-20 第 6 步用 `env -u DISPLAY` 在 headless compositor 逐一重測過，結果見下面「第 6 步回歸」）。
`POMELO_BACKEND=x11` 或 X11 工作階段時所有程式照舊走 X，那是雙後端的 X 路徑，不算在這裡。

| 程式 | Wayland 工作階段裡剩下的 X 連線 | 分類 | 沒有 X 能不能運作 |
|---|---|---|---|
| pomelo-session | `_NET_SUPPORTING_WM_CHECK`、`_POMELO_PANEL_READY`（等視窗管理員與面板就緒）、`wm_already_present` | **IPC 必要**（面板在根視窗寫就緒屬性；與 X11 工作階段共用，換成 socket 要等階段 5 決定） | 沒驗證（需要 XWayland 才能等到就緒屬性；等待邏輯有逾時，但沒在「沒有 XWayland」的環境實測） |
| pomelo-panel | 常駐一條：`_POMELO_SPAWN`、輸入法／播放器／錄影屬性、`_POMELO_PANEL_READY`、IDLETIME（螢幕使用時間） | **IPC 必要**（pomelo-input、播放器、截圖、小柚都在寫／讀這些屬性） | 面板畫面、視窗清單、Dock 走 layer-shell 與 foreign-toplevel，不需要；少了播放器／輸入法／錄影小圖示與使用時間（沒在無 XWayland 環境實測） |
| pomelo-assistant（小柚） | `_POMELO_ASSISTANT`（單一實例與轉交）、`_POMELO_LOCKED`、IDLETIME、`_POMELO_WL_*`、對話視窗讀螢幕寬度 | **IPC 必要** | 小柚的畫面是 layer 視窗；單一實例判斷與轉交、鎖定／閒置要靠 X 屬性，沒有 X 時的行為沒驗證 |
| pomelo-screensaver | `_POMELO_LOCKED`（鎖定中不啟動） | **IPC 必要**（有 `DISPLAY` 才連） | 可以 |
| pomelo-power | `_POMELO_LOCKED`（臨時連線，一次） | **IPC 必要**（ext-session-lock 沒有「現在鎖了沒」的查詢） | 可以（會當作沒鎖） |
| pomelo-screenshot | `_POMELO_RECORDING`（錄影狀態）、`_POMELO_WL_STACK`（點選視窗用的視窗清單），臨時連線 | **IPC 必要** | 錄影照錄（選單列沒有計時）、「視窗」模式只剩範圍選取 |
| pomelo-notify | 有 X 才連：鎖定狀態與主要顯示器 | **IPC 必要** | 可以 |
| pomelo-player（第 5 步） | `_POMELO_PLAYER_STATE`（選單列的播放小圖示），臨時連線；連不上就略過 | **IPC 必要** | 可以（測過 `DISPLAY` 不設；媒體鍵與單一視窗走抽象 socket） |
| pomelo-control-center | 沒帶 `--at` 時臨時連一次讀螢幕寬度（面板會帶 `--at`） | **IPC 必要**（可以改用 `pmwl_outputs`，沒有急迫性） | 可以（預設 800） |
| pomelo-input | xcb：XIM 伺服器，給 XWayland 的 X 程式（Electron、Qt xcb…）用；Wayland 程式走 input-method-v2（wl.c） | **第三方／X 程式需要** | Wayland 程式的輸入法不需要 X |
| pomelo-browser（WebKitGTK）、Firefox、Chromium、Electron、LibreOffice、GIMP、Qt、Wine | 自己決定 | **第三方** | — |
| pomelo-archive 的 gui-browse.c（第 6 步已轉） | 原生後端不開 X 連線（`pmwl_window`、`PMWL_POPUP`、原生拖放、`pmwl_clip_set`／`pmwl_primary_set`）；只有 X11 或 `POMELO_BACKEND=x11` 走原來的 X 路徑 | **已轉**（2026-11-20，開發機 headless 測過） | 可以（`env -u DISPLAY` 測過） |
| pomelo-wm | X11 工作階段的視窗管理員 | **刻意不改**（使用者決定轉移期間保留，階段 5 再決定） | — |
| pomelo-display（`--apply`／`--hotplug`／X11 路徑）、pomelo-lock（X11 路徑）、pomelo-screensaver 的 X 後端 | 只在 X11 工作階段走 | **刻意不改**（Wayland 工作階段走 `pmwl_heads`、ext-session-lock、layer 視窗，沒有 X 殘留） | 是 X 路徑本身 |

## 第 6 步（2026-11-20）：壓縮管理員轉換與回歸驗證——階段 4 完成

**驗證範圍（誠實）**：以下全部是**開發機 headless 測過**（pomelo-compositor headless＋虛擬滑鼠／wtype／grim，X11 後端用 Xvfb 對照）。**實機未驗證**：真的顯示卡與 GPU compositor、多螢幕、HiDPI、
使用者真實鍵盤與輸入法、真實桌面長時間使用；wlroots 補丁要重編 wlroots 才生效（packaging/docker/wlroots-0.17.1-client-list-no-override-redirect.patch；開發機測原生→XWayland 放下用的是自編的有 patch 版本）。

### pomelo-archive（gui-browse.c）

- 同一份程式碼雙後端：`pmwl_connect()` 成功就 `pm_ui_native = 1`＋`pmwl_window`、不開 X；失敗（X11 工作階段、`POMELO_BACKEND=x11`）走原來的 X 路徑。事件處理共用（`pmwl_to_xevent`／`pmwl_xkey`，`dispatch_ev`）。
- 原生做了：視窗標題（`pmwl_set_title`）、`pmwl_begin`／`pmwl_end` 繪圖、右鍵選單與工具列選單（`PMWL_POPUP`）、剪貼簿「拷貝路徑」（`pmwl_clip_set`＋`pmwl_primary_set`）、拖放進視窗（`pmwl_dnd_target`＋`PMW_DND_DROP`／`pmwl_dnd_files`：壓縮檔＝開啟、其他檔案＝加入或建立）、
  子程序（解壓縮進度視窗、加入、測試、密碼視窗）的管子用 `pmwl_next_fds` 等、`PMW_CONF` 換主題。對話窗（`pm_file_dialog`、`pm_ask`、解壓／加入／密碼視窗）本來就原生。
- **拖出**：X 版沒有（壓縮檔內容不能拖到檔案管理員），原生版也沒有新增。
- 測過：開窗、雙擊進資料夾、右鍵選單、解壓縮選取的項目到家目錄（完成視窗）、拖檔案進視窗加入（用 `dnd-test` 當來源）並重新載入、拷貝路徑（clipget 讀到）、內容資訊、開啟對話窗、加密 zip 的密碼視窗（錯誤→再問→正確）；X11 後端（Xvfb）開窗、雙擊、右鍵選單。
  腳本：`pomelo-archive/test/test-wl.sh`、`test-x11.sh`；截圖 `/home/pake/.p4/shots/arch-*.png`。
- **沒測到**：X11 後端的拖放進視窗（程式碼沒動）、檔案編碼選單、壓縮檔格式（7z、tar.*、iso 等，核心沒動，`test-core.sh` 照舊）、超大壓縮檔的捲動效能、實機。
- 順手修正（X 版也有）：加入檔案後重新載入壓縮檔，檔名變空字串（`load_archive(arcfile, …)` 來源與目的相同的 `snprintf`）。

### 看圖與文字編輯器回歸

- pomelo-viewer 在 pomelo-build:24.04 容器編（缺 `gif_lib.h`；26.04 容器編出來的主機 glibc 跑不起來），原生測過看圖、下一張、縮放、旋轉、拷貝、右鍵選單、資訊、全螢幕、拖放開圖；舊的二進位（10-20 的）已換成新編的。
- pomelo-edit 的二進位（`pmwl_window` 在內，編譯時間在最後一次改原始碼之後）是原生版；`edit-test.sh` 測過開檔、拖放、第二個實例交接、關閉。

### 第 6 步回歸：DISPLAY 未設（`env -u DISPLAY`，headless compositor，假 HOME、私有 D-Bus、系統 D-Bus 指向不存在）

| 程式 | 結果 |
|---|---|
| docker、language、monitor、network、sound、storage、theme、bluetooth、software、system（含 `--about`）、vm、remote、keyring、control-center | 開窗正常（截圖看過）；沒有 PulseAudio、藍牙硬體、金鑰圈服務等是環境沒有，不是 X 的問題 |
| notify | 常駐；`notify-send` 送通知後右上角出現 |
| launcher、greeter（`--preview`）、lock | layer 視窗正常（lock 沒有輸入密碼，只看畫面） |
| display | 開窗正常 |
| screensaver（`--settings`、`--preview`） | 開窗、全螢幕預覽正常 |
| power | 常駐（沒有 UI）；「沒有系統 D-Bus，休眠前鎖定停用」是測試環境刻意的 |
| panel | 選單列、Dock 正常；log 只有 PulseAudio 連不上（環境）。X IPC 沒了：`_POMELO_SPAWN`、輸入法／播放器／錄影圖示、`_POMELO_PANEL_READY`、IDLETIME（螢幕使用時間）不工作 |
| 小柚（pomelo-assistant 你好，模型已就緒的假資料夾） | 桌面小柚出現、泡泡可開；單一實例判斷與「第二次呼叫轉交」靠 X 屬性，沒有 X 時會多開一隻 |

### 沒有 XWayland 時降級行為（IPC 程式的如實記錄）

- **pomelo-session：不能用。** `wm_already_present()` 讀 X 根視窗屬性，沒有 X 時回傳 0，session 會去啟動 X 視窗管理員 `pomelo`，它連不到 X 以結束碼 2 結束，session 當成「使用者登出」把整個工作階段結束。
  這是**靜態檢查程式碼的結果，沒有實際跑**（在使用者工作階段旁邊跑 session 風險太高）。**階段 5 的前提**：session 的就緒判斷與啟動順序要換成不依賴 X 的方式。
- **（2026-11-20 已修，現在原生、沒有 X 也能開）pomelo-assistant 的設定、確認與對話視窗：原本沒有 X 不能開**（`pm_ui_run` 沒設 `pm_ui_native`，印「無法開啟 X display」，結束碼 1；模型還沒下載時 `--autostart` 之外的啟動會走到設定視窗）。小柚本體（桌面上的角色與泡泡）原生、不需要 X。**階段 5 的前提**。
- **pomelo-panel**：見上表，畫面與 Dock 不受影響，IPC 功能沒有。**階段 5 的前提**：輸入法／播放器／錄影圖示、`_POMELO_SPAWN`、使用時間要換成 socket 或 compositor 協定。
- **pomelo-screensaver、pomelo-power、pomelo-notify、pomelo-screenshot、pomelo-player、pomelo-control-center**：沒有 X 照常運作，只少了鎖定狀態判斷等輔助（見上面表格）。

## 需要決定的事

1. 雙後端薄包裝：階段 5 若決定 pomelo-wm 下架，轉換後的程式可以只剩 Wayland（刪掉 Xlib 路徑，每個程式少一半程式碼）；若 X11 工作階段繼續維護，
   檔案管理員、終端機、三套辦公室這種大程式需要 `PmWin` 之類的雙後端視窗層（`pm_ui_run` 已經示範過，但它是立即模式，不適用）。建議先決定階段 5 再動第 C 批。
2. 終端機的 Xft → cairo 畫字是不是順便換成 pango（斷行、全形、組字）？
