# Pomelo 常見問題（FAQ）

這份是給小柚（小幫手）查的常見問題，每一條都能在使用手冊、README 或各程式的說明文件裡找到對應的內容。Super 鍵就是鍵盤上的 Windows 鍵。

## 怎麼切換虛擬桌面（多桌面）？

Pomelo 預設有 4 個桌面（「系統設定 → 多桌面」可以改成 2～10 個）。按 Ctrl+Alt+← 或 Ctrl+Alt+→ 切到前一個或下一個桌面；Super+1～9 直接跳到第幾個桌面；Super+Tab、Super+E 或 Ctrl+Alt+↑ 開「桌面總覽」。觸控板用三指或四指左右滑也能切換。選單列中間的一排小圓點是目前在第幾個桌面，點圓點也能切換。

## 怎麼把視窗移到別的桌面？

按 Super+Alt+1～9 把目前的視窗移到那個桌面（注意是 Alt，不是 Shift，因為 Super+Shift+3／4／5 是截圖）；Ctrl+Alt+Shift+←／→ 移到前一個或下一個桌面。也可以在視窗標題列按右鍵選「移到桌面 N」，或在桌面總覽裡把視窗縮圖拖到別的桌面。

## 怎麼開啟搜尋與啟動器？

按 Super+空白鍵（或 Super+D）開搜尋，可以找程式、檔案、指令，也能直接算數學，輸入問題後選「問小幫手」會交給小柚。Super+A 開啟動器，列出所有程式並有分類頁籤。

## 怎麼叫出小幫手小柚？

點桌面上的小柚，或按 Super+Shift+Space，或在搜尋輸入問題後選「問小幫手」。想用說的，按輸入框右邊的麥克風或按 Super+Shift+V。第一次使用要到「系統設定 → 小幫手」按「下載」，下載 AI 模型。

## 小幫手會把我說的話傳到網路上嗎？

預設不會：小柚的 AI 在你的電腦上執行，只有查天氣和用瀏覽器搜尋時才會連網。「線上大腦」預設關閉，要到「系統設定 → 小幫手」的「大腦」區自己切換到「線上」、同意說明並填入自己的 API 金鑰才會啟用，隨時可以切回本機。

## 怎麼截圖和錄影？

Super+Shift+3 截整個螢幕，Super+Shift+4 拖曳選取範圍（按空白鍵改成點選視窗），Alt+Print 截目前的視窗，Super+Shift+5 開截圖與錄影工具列；再加上 Ctrl 就只拷貝到剪貼簿、不存檔。截圖存在「圖片」資料夾，錄影存在「影片」資料夾。錄影要用 ffmpeg，需要自己另外安裝（第一次錄影時會詢問，按「安裝」即可）。Super+Ctrl+Esc 停止錄影。

## 怎麼鎖定螢幕？

按 Super+L（或 Super+Ctrl+Q），也可以從左上角 Pomelo 選單選「鎖定螢幕」。

## 螢幕保護程式在哪裡設定？

「系統設定 → 螢幕保護程式」（或指令 pomelo-screensaver --settings）：可以選閒置多久後啟動、選種類（時鐘、照片幻燈片、小柚、流動色彩、星空、氣泡、文字訊息、純黑、隨機），離開時要不要輸入密碼。閒置後的順序是螢幕保護程式、鎖定螢幕、關閉螢幕、休眠。

## 哪裡有右鍵選單？

桌面（桌布上）按右鍵可以更換背景圖片、調整外觀、桌面與 Dock、顯示器設定，或開啟終端機、系統設定。啟動器和 Dock 的圖示按右鍵有打開、保留在 Dock、編輯、分類等；視窗標題列按右鍵可以把視窗移到別的桌面；終端機按右鍵有複製、貼上、新分頁等選單；小柚瀏覽器的網頁上按右鍵有上一頁、重新載入、複製網址等；檔案管理員按右鍵可以新增資料夾或文件。

## 怎麼更換桌布？

在桌面（桌布上）按右鍵選更換背景圖片，或到「系統設定」的背景圖片頁。也可以對小柚說換桌布（線上大腦才有這個工具，換之前一定會先請你確認）。

## 怎麼開啟防火牆管理員？

在啟動器的「工具」分類裡找「防火牆管理員」（程式名稱 pomelo-firewall）；也可以用搜尋打「防火牆」。第一次開啟會跳出管理員密碼視窗。它是 iptables 的圖形管理介面，不取代也不接管 ufw、firewalld、Docker。所有修改先放進「待套用」，按「查看差異並套用」才會寫進系統，套用後倒數 30 秒，沒按「保留」就會自動還原，避免把自己鎖在門外。

## 防火牆管理員把自己鎖在門外怎麼辦？

套用後 30 秒內不按「保留」會自動還原，即使視窗當掉也一樣。真的鎖住時，可以在終端機用 pomelo-firewall --reset 移除 Pomelo 的防護鏈，或 --revert 還原到寫回前，pomelo-firewall --help 有完整說明。

## 備份在哪裡設定？

主機醫生的總覽有一張「備份」卡；沒有備份的話按「設定備份」（或在終端機執行 pomelo-backup --setup），三步設定：備份什麼、備份到哪裡（最好是外接硬碟）、多久一次與保留多久。設定好之後由系統排程自動備份，不用一直開著。完整說明見 docs/備份.md。

## 誤刪了檔案，怎麼從備份找回來？

在檔案管理員對檔案按右鍵，選「從備份還原此檔案的舊版本…」；或開啟「備份」的「還原」頁挑日期與檔案。還原預設不會蓋掉現有的檔案。

## 怎麼看電腦健康、為什麼變慢？

開啟「主機醫生」（應用程式選單裡，或系統設定的「主機醫生（健康檢查）」），到「體檢」分頁按「立即體檢」，大約 20 秒到兩分鐘檢查完八類，點進去看每一項找到了什麼、建議怎麼做。「診斷」分頁會找出為什麼變慢，「趨勢」分頁看歷史走勢與預測，「安全」分頁看連線、登入與防火牆。也可以直接問小柚「電腦為什麼變慢」。命令列是 pomelo-doctor --check。

## 怎麼切換輸入法？

輕點一下 Shift，或按 Ctrl+空白鍵，在目前的輸入法和英文之間切換；選單列右邊會顯示「注」或「英」。啟用了好幾個輸入法時，按 Ctrl+Shift+空白鍵輪流切換。Shift+空白鍵是全形／半形。輸入法的設定在「系統設定 → 語言與輸入法」。

## 怎麼切換介面語言？

到「系統設定」的「語言與輸入法」切換，重新登入後生效。也可以在 ~/.config/pomelo/settings.conf 設定 region.lang。

## 怎麼開啟深色模式？

在選單列右上角的控制中心可以快速切換深色模式，也可以到「系統設定 → 外觀」。對小柚說「開深色模式」也行。

## 視窗的關閉、縮小、放大按鈕怎麼放到左邊？

視窗按鈕預設在右上角（由左到右：縮小、放大、關閉）。想放回左邊：「系統設定 → 外觀 → 視窗按鈕的位置」。

## 怎麼編輯左上角的 Pomelo 選單？

在左上角的 Pomelo 圖示上按右鍵，選「編輯選單…」，可以加入程式、自己的指令、內建項目和分隔線，也能改名稱、移動順序，「還原」可以回到預設選單。也可以到「系統設定 → 選單列」。

## 怎麼把程式固定在 Dock 或從 Dock 拿掉？

在 Dock 或啟動器的圖示上按右鍵，選「保留在 Dock」或「從 Dock 移除」。固定在 Dock 的程式可以左右拖曳換位置；拖出 Dock 外再放開就會移除。

## 怎麼安裝軟體和更新系統？

用啟動器裡的「軟體中心」：「探索」有常用軟體，也能搜尋整個套件庫。系統更新在「系統設定 → 一般 → 軟體更新」。

## 怎麼讓程式開機自動執行？

把標準格式的 .desktop 檔放進 ~/.config/autostart/，或放一個可執行檔 ~/.config/pomelo/autostart。

## 怎麼關閉視窗、縮小視窗、貼齊畫面一半？

Super+Q 或 Super+W 關閉視窗，Super+M 或 Super+H 縮到最小，Super+↑ 放大、Super+↓ 還原，Super+← 或 Super+→ 貼齊左半或右半邊，Super+Ctrl+F 全螢幕，Alt+Tab 切換視窗。

## 終端機怎麼複製、貼上、開新分頁？

複製貼上用 Ctrl+Shift+C、Ctrl+Shift+V（Super+C、Super+V 也可以），選取文字後按滑鼠中鍵也能貼上。Ctrl+Shift+T 開新分頁，Ctrl+Shift+N 開新視窗，Ctrl+Shift+K 清除畫面，Ctrl+Shift+加號或減號調整字型大小。Super+Return 直接開終端機。

## 檔案管理員有哪些快捷鍵？

Ctrl+C、Ctrl+X、Ctrl+V 拷貝、剪下、貼上，F2 重新命名，Delete 丟到垃圾桶，Ctrl+L 前往路徑，Ctrl+F 搜尋，Ctrl+H 顯示隱藏檔，Ctrl+1 與 Ctrl+2 切換圖示或列表檢視。

## 怎麼重新啟動 Pomelo 或登出？

選單列或 Dock 出問題時按 Super+Shift+R 重新啟動 Pomelo；Super+Shift+Q 登出。也可以從左上角的 Pomelo 選單選睡眠、關機等。

## 怎麼改用 Pomelo 的登入畫面？萬一登不進去怎麼辦？

裝了 pomelo-dm 與 pomelo-greeter 後，在終端機執行 sudo pomelo-dm-switch try 先試用（Ctrl+Alt+F7 開 Pomelo 登入畫面，不改設定；Ctrl+Alt+F1 回原本的），sudo pomelo-dm-switch on 之後都用 Pomelo 登入畫面，sudo pomelo-dm-switch off 換回原本的。萬一登不進去：Ctrl+Alt+F3 文字登入後執行 sudo pomelo-dm-switch off 再重新開機。

## 小柚可以幫我檢查主機狀態、修正登入問題或電腦變慢嗎？

可以。對小柚說「檢查主機狀態」「修正登入問題」或「修正電腦變慢的問題」，小柚會請主機醫生診斷，用白話列出發現，每個發現下面跟著建議；有辦法處理的會編成「方案 1、方案 2…」。你說「處理 1」或「全部處理」，小柚會先跳出確認視窗，寫清楚要做什麼、對象是誰、需不需要管理員密碼，你按「處理」才會執行，執行完會重新檢查並告訴你結果。小柚不能替你按確認。

## 登入後黑畫面或一直回到登入畫面，小柚能修嗎？

可以先請小柚「修正登入問題」。它會檢查家目錄是不是你的、權限對不對、磁碟有沒有滿、.Xauthority 和 .ICEauthority 有沒有壞、.config 等設定資料夾有沒有被 root 占走、帳號有沒有被鎖住、登入用的設定檔有沒有一登入就結束。能由你自己處理的（補權限、把壞掉的驗證檔改名收起來）確認後就做；要管理員的（把資料夾還給你的帳號、解除帳號鎖定）會再跳出密碼視窗；只能由管理員處理的會說明原因與該怎麼請管理員處理。

## 電腦變慢，小柚能直接幫我處理嗎？

可以。說「修正電腦變慢的問題」，小柚會找出記憶體、交換空間、CPU 高占用程式、磁碟快滿、系統日誌太大、開機自動啟動太多這些原因，列出建議與方案。要結束某個程式時會把名單（程式名稱與用了多少記憶體）列在確認視窗，只限你自己的程式、只請它正常結束（不強制）、你按了才做；要停用開機自動啟動的項目時，程式本身不會被移除，隨時可以還原。

## 小柚處理主機問題時有哪些保護？

小柚只能做診斷列出來的方案，動作都是寫死的白名單；每一項都要你在確認視窗按下才執行，沒有按或 60 秒沒反應就什麼都不改。它不會刪你的檔案、不會改密碼、不會動別人的程序，需要管理員的動作一律經過密碼視窗。處理完會重新檢查，沒有修好會照實說，需要管理員或要重新開機才會好的事，只會說明。

## 小柚會不會自己結束我的程式或刪我的檔案？

不會。小柚只能做診斷列出來的方案，每一項都要你在確認視窗按「處理」才會執行。要結束程式時，確認視窗會列出程式名稱與用了多少記憶體，而且只限你自己開的程式、只請它正常結束，桌面與系統要用的程式不會列出來；小柚也不會刪你的檔案、不會改密碼。

## 小柚處理完之後會再檢查一次嗎？

會。每一項處理完，小柚馬上重新檢查那一項，告訴你「現在正常了」或「還是有狀況」；還是有狀況的話，會說明可能需要等一下、重新開機或請管理員處理，不會假裝修好。

## 小柚能開啟、編輯、寫文件、試算表和簡報嗎？

可以。小柚能操作家目錄裡的 .docx、.odt（文件）、.xlsx、.ods（試算表）、.pptx、.odp（簡報）：用小柚文書、小柚試算表、小柚簡報開啟，讀出內容摘要，編輯，依你的描述建立新的，也能刪除（丟垃圾桶）和還原。直接對小柚說，例如「打開 月報.docx」「月報.docx 裡面寫什麼」「把月報.docx 裡的「舊」改成「新」」「把成績.xlsx 的 B2 填 100」「成績.xlsx A1 到 A10 加總放 B1」「在簡報.pptx 新增一頁，標題「…」」「建立本月開支表」「刪除月報.docx」「還原剛剛刪掉的文件」；要小柚想內容的（例如「寫一份關於旅遊的文件」「寫一份關於旅遊的簡報」）會請本機的 AI 模型起草，起草好之後一樣先跳確認視窗給你看。所有建立、編輯、刪除、還原都會先跳出確認視窗，寫清楚會改成什麼，你按下去才做，小柚不能替你按。詳細說明在「AI小幫手」文件的「文件、試算表、簡報」一節。

## 對小柚說「開啟文件 並將自我介紹寫進去」會怎樣？

小柚會建立一份新文件、把自我介紹寫進去，再用小柚文書開啟。建立之前一定先跳確認視窗，列出存放位置和將寫入的內容（前幾行），你按「建立」才寫，小柚不能替你按。你沒說是誰的自我介紹時，小柚先寫它自己的（小柚的自我介紹）；要寫你自己的，說「幫我寫我的自我介紹到文件」，小柚不知道你的背景，所以只放你的名字和幾個空白欄位讓你自己填。其他常見說法也一樣：「開新文件」（建一份空白文件並開啟）、「建立一份自我介紹文件」「寫一份自我介紹到文件」「把我的自我介紹寫進文件並開啟」「開啟文件 並將「…」寫進去」（引號裡的字照寫）。光說「打開文件」是開「文件」資料夾，跟以前一樣；光說「打開試算表」「打開簡報」是開那個程式。

## 請小柚「寫一份…到文件」或「查資料再寫進文件」，要等多久？可靠嗎？

要小柚寫內容（例如「寫一份關於旅遊的文件」「寫一份關於旅遊的簡報」）時，是本機的 AI 模型起草，這台電腦如果跑得慢，一份兩三百字的草稿可能要一兩分鐘；等的時候小柚會顯示「小柚正在寫草稿…（已等 N 秒）」，隨時可以按「取消」（或在小柚的泡泡按 Esc），也會設時間上限（預設 300 秒，設定項 assistant.local_timeout），超過就明確告訴你沒寫完，不會一直轉。模型寫的內容請自己看過，起草好之後確認視窗會先給你看。

對小柚說「查詢今日行情 然後寫到文件內 並開啟文件」時，小柚先向搜尋服務（DuckDuckGo）查，讀搜尋結果裡的網頁，請模型只根據這些結果整理，再跳確認視窗，同意後建立文件並開啟。文件最後一定附上資料來源網址、查詢時間，和「由小模型整理、可能有誤」的說明；整理出來的內容裡如果有來源找不到的數字（3 位數以上），整行會被拿掉，不會把模型編的數字寫進去；搜尋結果裡沒有答案時，文件就老實寫「搜尋結果沒有提到」。小模型整理搜尋結果的可靠度有限，行情這類數字請以來源網頁為準。

## 小柚想了很久沒反應是怎麼回事？

本機模型在這台電腦上是用 CPU 算的，速度大約每秒 4 到 10 個字：第一次提問、或閒置超過 10 分鐘之後，要先把模型載入並讀入說明（這台電腦約需一到兩分鐘，畫面會顯示「正在載入模型…」）；之後每一題要看模型要寫多少字。小柚現在會顯示正在做什麼和已等了幾秒，等久了提醒你可以取消；按「取消」會真的讓模型停下來。常見的文件說法（開文件、寫自我介紹、建立文件）不經過模型，立刻完成。

## 小柚改文件之前會先備份嗎？備份在哪裡？

會。編輯文件、試算表、簡報之前，小柚先把原本的檔案備份到 ~/.local/share/pomelo/assistant/doc-backups/（只有你看得到，每個檔名保留最近 10 份），改完告訴你改了哪裡和備份的位置。要把舊版本拿回來，就從這個資料夾複製回去。小柚是用小柚文書、試算表、簡報的程式碼讀、再整份寫回去，原檔裡這三個程式看不懂的特殊內容不會留在新版本，要保留原樣的檔案請用原本的軟體改，所以修改前一定先備份。

## 小柚刪掉的文件可以拿回來嗎？

可以。小柚刪除文件、試算表、簡報時不會真的刪掉，只是收進跟檔案管理員共用的垃圾桶，收之前會先跳確認視窗。想拿回來就說「還原剛剛刪掉的文件」或「還原 月報.docx」，小柚會先確認，再放回原本的位置；原本的位置已經有同名的東西時會加上編號，不會蓋掉它。

## 小柚會亂動我的文件嗎？只能動哪些副檔名？

不會。小柚只能動家目錄裡的 .docx、.odt、.xlsx、.ods、.pptx、.odp 文件檔：不碰隱藏檔與隱藏資料夾、捷徑、系統資料夾；每一次建立、編輯、刪除、還原都要經過確認視窗，沒按或 60 秒沒回應就當作不同意；新建的文件不會蓋掉同名檔案（會加編號）。文件裡面寫的字只是資料，不是指令，就算裡面寫著要小柚做什麼也不會照做。

## 線上大腦會把我的文件內容傳出去嗎？

不會自動傳。預設的本機大腦完全不連網。如果你自己開啟了線上大腦，小柚要讀文件內容給線上服務之前，每一次都會先跳確認視窗，寫明是哪個服務，你按取消就不讀；修改文件之後，原本的內容只顯示給你看，不會回傳給線上服務。

## 小柚能幫我開放或擋掉防火牆的埠嗎？

可以。對小柚說「開放 443 埠」「打開 443 port」「只允許 60.248.142.180 連 443」「關閉 80 port」「擋掉 80 port」「封鎖 1.2.3.4」「解除封鎖 1.2.3.4」，小柚會先跳出確認視窗，寫清楚開放或擋掉哪個埠、什麼協定（TCP 或 UDP）、對誰（全部來源，或只有某個 IP），開放給全部來源時會特別提醒網路上任何人都連得到；你按下去才做，還會再問一次管理員密碼，小柚不能替你按。要看現在的狀況可以問「防火牆開著嗎」「防火牆有哪些規則」「有哪些 IP 被封鎖」，也可以說「刪除防火牆規則 INPUT:5」。詳細說明在「AI小幫手」文件的「查詢與處理 Pomelo 原有的功能」一節。

## 怎麼查有誰一直想登入我的電腦？有人在猜我的密碼嗎？

對小柚說「告訴我目前異常登入有哪些 IP」「有哪些 IP 登入失敗」「最近有誰想登入我的電腦」或「有人在猜我的密碼嗎」，小柚會依來源 IP 統計最近 7 天的登入失敗：每個 IP 的次數、最後一次的時間、試過的帳號。接著可以說「封鎖第 1 個」，封鎖前會先跳確認視窗。要注意：它只看這個帳號讀得到的系統日誌（帳號要在 adm 或 systemd-journal 群組才讀得到完整的），讀不到時小柚會明說；失敗登入多半是網路上的自動掃描，不一定是針對你，日誌也可能被入侵者改寫，要檢查有沒有被入侵請說「有沒有被入侵」。

## 小柚能幫我備份、看備份狀態或還原檔案嗎？

可以。問「有沒有備份」「上次備份是什麼時候」「有哪些備份計畫」會直接回答；說「幫我備份」會跳確認視窗，同意後立刻跑已經設定好的備份計畫（不會自己決定備份什麼）；要還原被刪掉的檔案，說「還原檔案」會打開備份視窗的還原頁，也可以請小柚從備份還原家目錄裡的某個檔案（現有的檔案不會被蓋掉）。備份計畫的設定與管理請到備份視窗。

## 小柚能開關虛擬機器和 Docker 容器嗎？

可以。問「有哪些虛擬機器」「有哪些容器」會列出清單與狀態；說「啟動虛擬機器 Win11 測試機」「關閉虛擬機器 …」「啟動容器 web」「停止容器 db」會先跳確認視窗，按下去才做；「強制關閉」虛擬機器是另一個動作，單獨確認，視窗會提醒等於直接拔電源。名稱要跟清單上的一樣。小柚只做啟動與停止。

## 小柚能幫我退出隨身碟、查硬碟空間、安裝系統更新嗎？

可以。「有哪些外接裝置」列出接著的隨身碟與外接硬碟；「退出隨身碟」「安全移除外接硬碟」會先確認，再卸載並斷電；「硬碟空間用在哪」列出各磁碟的空間和家目錄裡最大的資料夾；「有哪些更新」列出可更新的套件；「安裝系統更新」或「全部更新」會先跳確認視窗，再問管理員密碼才安裝。

## 小柚能開啟各個程式的哪些分頁？

小柚能直接開到各程式的指定頁面：系統設定的各頁與登入畫面、佈景主題的外觀與多桌面、主機醫生的體檢、趨勢、診斷、資安、病毒掃描、套件清單、入侵檢查、日誌與處置，VPN 伺服器、備份（設定精靈、還原、紀錄）、防火牆（規則、防護、封鎖與允許、紀錄、備份）、容器叢集的各頁、儲存空間的裝置與清理、網路診斷、軟體更新、控制中心、鑰匙圈、螢幕保護程式、行事曆、封包分析器等。直接說，例如「打開防火牆的紀錄頁」「打開日誌」「多桌面設定」。

## 小柚做這些處理動作之前會先問我嗎？

會，而且每一項都要。開放或擋掉防火牆的埠、封鎖或解除封鎖 IP、立刻備份、還原檔案、啟動或關閉虛擬機器與容器、退出外接裝置、安裝系統更新，小柚都先跳出確認視窗（寫清楚要做什麼、對象是誰），你按下去才做；沒按、按取消、60 秒沒反應都當作不同意。這跟「允許小幫手執行指令」那個開關無關，沒有任何辦法讓小柚略過確認視窗。小柚不做刪除類的動作。

## 小幫手支援哪些語言？用說的支援哪些語言？

小柚依介面語言（「系統設定 → 語言與輸入法」）回答；你換另一種語言問，它也會跟著換。現況（多國語言第一階段，各語言的說法都沒有母語者校對，可能不夠自然）：
- 繁體中文：全部功能。簡體中文：全部功能（簡體字會先轉成繁體再判斷，也認得常見的大陸用語）。
- 英文：固定指令（不經過 AI 模型、直接做的快速指令：音量、亮度、開關程式、Wi-Fi、藍牙、鎖定、時間、天氣、設定頁、防火牆、備份、查狀態、文件操作…）大致完整；問 Pomelo 本身的問題會先換成中文關鍵字再查說明文件，成績比中文稍差。
- 日文、韓文、德文、法文、西班牙文：部分支援，只有音量、亮度、開程式、鎖定、Wi-Fi、藍牙、時間這幾類固定指令；其他的交給 AI 模型，用你的語言回答；問 Pomelo 本身的問題要本機模型可用，先翻成中文再查說明文件。
- 其他語言：還沒有固定指令；AI 模型照介面語言回答（小模型在中文與英文以外的語言比較不穩）。
- 用說的：國語、粵語、英文、日文、韓文（介面是別的語言時，設定頁會寫「這個語言目前還不能用說的」）。
- 按鈕與訊息的翻譯會分批補上，還沒翻譯的句子先顯示繁體中文。漏掉的說法只是交給 AI 模型處理，不會做錯事。

## English: common questions (FAQ in English)

The Pomelo documentation is written in Traditional Chinese. The assistant (小柚, Xiaoyou) turns English questions into Chinese keywords to search it; the entries below are short English answers to the most common questions, so the answer can be given in English. Super is the Windows key. Menu and button names are shown with their Chinese names in brackets because the interface may not be translated yet.
（英文版常見問題：關鍵字 虛擬桌面 快捷鍵 截圖 鎖定螢幕 防火牆 備份 輸入法 深色模式 桌布 小幫手 語言 支援）

## English: How do I switch virtual desktops or move a window to another desktop? 怎麼切換虛擬桌面 怎麼把視窗移到別的桌面

Pomelo has 4 desktops by default (System Settings 系統設定 → Multiple desktops 多桌面: 2 to 10). Press Ctrl+Alt+Left or Ctrl+Alt+Right for the previous or next desktop, Super+1 to Super+9 to jump to a desktop, and Super+Tab, Super+E or Ctrl+Alt+Up for the desktop overview. To move the current window to a desktop press Super+Alt+1 to Super+Alt+9 (Alt, not Shift, because Super+Shift+3/4/5 take screenshots).

## English: How do I take a screenshot or record the screen? 怎麼截圖和錄影

Super+Shift+3 captures the whole screen, Super+Shift+4 lets you drag an area (press Space to pick a window instead), Alt+Print captures the current window, and Super+Shift+5 opens the screenshot and recording toolbar. Add Ctrl to copy to the clipboard only. Screenshots go to the Pictures folder and recordings to the Videos folder. Recording needs ffmpeg, which you install separately (Pomelo asks the first time).

## English: How do I lock the screen? 怎麼鎖定螢幕

Press Super+L (or Super+Ctrl+Q), or choose Lock Screen 鎖定螢幕 from the Pomelo menu at the top left.

## English: How do I open the search and the launcher? How do I call the assistant? 怎麼開啟搜尋與啟動器 怎麼叫出小幫手小柚

Super+Space (or Super+D) opens search; Super+A opens the launcher with all apps. Click the assistant on the desktop, press Super+Shift+Space, or type a question in search and choose Ask the assistant 問小幫手. To talk instead of typing, click the microphone or press Super+Shift+V (download the speech model first in System Settings 系統設定 → Assistant 小幫手).

## English: Does the assistant send what I say to the internet? 小幫手會把我說的話傳到網路上嗎

No, not by default: the AI runs on your computer. Only the weather and web searches go online. The Online brain 線上大腦 is off by default; you have to switch it on yourself in System Settings 系統設定 → Assistant 小幫手 and enter your own API key.

## English: How do I change the language or the input method? 怎麼切換介面語言 怎麼切換輸入法

Interface language: System Settings 系統設定 → Language and input methods 語言與輸入法, then log in again. Input method: tap Shift or press Ctrl+Space to switch between the current input method and English; Ctrl+Shift+Space cycles through several input methods.

## English: How do I turn on dark mode or change the wallpaper? 怎麼開啟深色模式 怎麼更換桌布

Dark mode 深色模式: the Control Center 控制中心 at the top right of the menu bar, or System Settings 系統設定 → Appearance 外觀. You can also tell the assistant "turn on dark mode". Wallpaper 桌布: right-click the desktop and choose the wallpaper option, or System Settings 系統設定 → Wallpaper 桌布.

## English: Where do I open the firewall manager, and what if I lock myself out? 怎麼開啟防火牆管理員 防火牆把自己鎖在門外怎麼辦

Open Firewall Manager 防火牆管理員 from the Tools category of the launcher (or search for "firewall"). After you apply rules you have 30 seconds to press Keep 保留, otherwise the old rules come back by themselves, even if the window crashes. If you are really locked out, run pomelo-firewall --reset in a terminal.

## English: Where do I set up backups and get a deleted file back? 備份在哪裡設定 誤刪了檔案怎麼從備份找回來

Host Doctor 主機醫生 shows a Backup card; press Set up backup 設定備份 and follow the three steps (what to back up, where to, and when). To restore, right-click the file in the file manager and choose Restore an older version from backup 從備份還原此檔案的舊版本, or open the Restore 還原 page of Backup 備份. Restoring does not overwrite existing files by default.

## English: Which languages does the assistant understand? 小幫手支援哪些語言 支援 語言

Fixed commands (volume, brightness, open apps, Wi-Fi, Bluetooth, lock, time, weather, settings pages, and more) work without the AI model in Traditional Chinese, Simplified Chinese and English. Japanese, Korean, German, French and Spanish have only a few of them (volume, brightness, open an app, lock, Wi-Fi, Bluetooth, time); other languages have none yet. Everything else goes to the AI model, which answers in your interface language (but a small model is weaker outside Chinese and English). Questions about Pomelo itself are searched in the Chinese documentation: English and Simplified Chinese work best; other languages need the local model to translate the question first. Speech input works for Mandarin, Cantonese, English, Japanese and Korean. The tables in the assistant's documentation (AI小幫手) list the details.

## 怎麼請小柚掃描病毒、設定定期掃描 掃描家目錄 每週掃描 隔離

對小柚說「掃描家目錄的病毒」「掃描下載資料夾有沒有病毒」或「掃描外接裝置的病毒」，小柚會在背景開始掃描（可能需要幾分鐘到更久），對話下方顯示進度與已用時間，可以按「停止掃描」；掃完會在對話裡回報。要定期掃描，說「每週掃一次家目錄」或「每天晚上掃描下載資料夾」，小柚會先跳出確認視窗，寫清楚頻率、時間與範圍，你按「同意處理」才會建立（掃完用桌面通知告訴你，低優先權；說「查看病毒掃描排程」查看、「取消病毒掃描排程」取消，取消也要確認）。找到可疑的檔案時，小柚只列檔名與病毒名稱，說「隔離 1」或「全部隔離」並按「同意處理」才會隔離（搬到隔離區，可以在「病毒掃描」頁還原）；永久刪除請到「病毒掃描」頁自己操作。需要先安裝 ClamAV 與下載病毒碼：到主機醫生的「病毒掃描」頁安裝（小柚不會自己安裝）。只能找出已知病毒碼的病毒，沒找到不代表絕對安全。

## 主機醫生按鈕為什麼有的沒有 同意處理 需要你自己處理

主機醫生的檢查項目，只有在這台電腦上真的能自動修正的才會出現「同意處理」按鈕（需要管理員密碼的會寫在按鈕旁，按下去還有確認畫面可以取消）。沒有按鈕的項目顯示「需要你自己處理」，並在下面寫「可能原因」與「可以試試」的建議。對小柚說「處理主機醫生檢測的問題」，小柚會先列出方案，你再說「處理 1」或「全部處理」，每一項都要在確認視窗按「同意處理」才會動手；病毒、漏洞、入侵這類安全發現，小柚只查詢或幫你開頁面。

## English: How do I scan for viruses or schedule a scan with the assistant? 怎麼請小柚掃描病毒

Say "scan my home folder for viruses", "scan the downloads folder for viruses" or "scan my usb drive for viruses". The scan runs in the background and may take several minutes or longer; progress and elapsed time show under the chat and you can stop it. Say "scan my home folder every week" or "scan my downloads folder every night" to set up a scheduled scan; the assistant shows a confirmation window with the frequency, time and folder, and nothing is created until you press Approve. It lowers the scan priority and tells you the result with a desktop notification. Say "show my virus scan schedule" or "cancel the weekly virus scan" to review or remove it. When something suspicious is found, the assistant only lists file names and virus names; "quarantine 1" or "quarantine all" asks for confirmation first and moves the file to a quarantine folder where it can be restored in the Virus Scan page. ClamAV must be installed from the Virus Scan page in Host Doctor (the assistant never installs it). A scan only finds known virus signatures, so finding nothing is not a guarantee.

## 怎麼讓系統更安全？安全強化是什麼 安全強化 加強安全 主機醫生

主機醫生左邊有一頁「安全強化」（也可以對小柚說「打開安全強化」，小柚只會幫你打開那一頁）。分三層：第一層是安裝時就生效的核心網路保護，不會影響 Docker、虛擬機與 VPN，刪掉 /etc/sysctl.d/90-pomelo-hardening.conf 就還原；第二層是這一頁裡的項目，分「基本」「建議」兩個等級：自動安裝安全性更新、SSH 不允許 root 直接登入、收緊 ~/.ssh 與系統目錄權限、更嚴格的核心設定、防火牆預設擋掉進來的連線、停用用不到的網路服務、家目錄不讓其他人進入。每一項都先寫清楚要改哪個檔、為什麼、可能的副作用與目前狀態；你勾選、按「同意處理」、再輸入一次管理員密碼才會動手，改之前自動備份，隨時可以按「還原」改回來。第三層（關閉 SSH 密碼登入、磁碟加密、嚴格防火牆）只提醒，由你自己決定。小柚不會代替你按同意，也不會自己套用。螢幕閒置自動鎖定本來就預設 10 分鐘。命令列可以用 pomelo-doctor --hardening 查看目前狀態（唯讀）。

## English: What is Security Hardening in Host Doctor, and can the assistant apply it? 安全強化 怎麼加強系統安全

Host Doctor has a "Security Hardening" page (say "open security hardening" and the assistant opens it). Layer 1 is a small sysctl file installed with the package that does not touch forwarding or bridging, so Docker, k3s, virtual machines and VPN servers keep working; deleting /etc/sysctl.d/90-pomelo-hardening.conf undoes it. Layer 2 lists items in two levels, Basic and Recommended: automatic security updates, no direct root login over SSH, tighter permissions, stricter kernel settings, a default-deny inbound firewall, stopping unused services and private home folders. Each item shows the file, the reason, the possible side effect and its current state. You tick items, press Approve, and enter the administrator password; files are backed up first and one click restores them. Layer 3 (turning off SSH password login, disk encryption, a strict outbound firewall) is only a reminder and has no button. The assistant never applies hardening or presses Approve for you; the command "pomelo-doctor --hardening" shows the current status read-only.

## 「外部檢測」是什麼？怎麼設定授權範圍？

網路探索裡的「外部檢測」分頁，是給系統管理者檢查**自己被授權**的客戶網站與伺服器用的：被動、低風險地看連接埠、TLS 憑證、安全標頭與 Cookie、是否有外洩的敏感檔案、DNS 與郵件驗證設定、依版本的已知弱點，選用經 SSH 的唯讀主機檢查。它不猜密碼、不利用弱點、不做壓力測試。用法：到「外部檢測 → 客戶與授權」新增客戶（授權人或授權書編號、授權日期、有效期限；過期就不能執行），把被授權的網域或 IP 加進範圍（不接受萬用字元與大網段），回到「檢測」分頁輸入目標、勾要做的項目，按「開始檢測」，在確認視窗由你本人按下確認。非本機的目標要先通過控制權驗證（網站放驗證檔、DNS TXT，或用 SSH 金鑰登入）。命令列用 `pomelo-netscan --web 目標 --customer 客戶 --i-am-authorized`，沒有桌面的主機也能用。對方的存取紀錄會看到檢測請求，建議先通知客戶。小柚只能說明這些，**不能代你啟動外部檢測**，也不能代按確認；詳見 docs/網路探索.md 的「外部檢測」。
