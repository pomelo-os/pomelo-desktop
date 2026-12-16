/* SPDX-License-Identifier: GPL-3.0-or-later */
/* check.c — 電腦健康檢查的共用部分（見 pomelo-check.h）：報告、背景執行、輸出、修正動作、畫面。
 * 各類的檢查在 check-net.c、check-sec.c、check-sys.c、check-perf.c、check-hw.c、check-bat.c。 */
#define _GNU_SOURCE
#include "internal.h"
#include "pomelo-check.h"
#include "check-int.h"
#include <pthread.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/wait.h>
#include <stdarg.h>
#include <sys/time.h>

static const char *cat_ids[PM_CHK_NCAT] = { "network", "security", "updates", "stability", "services", "performance", "hardware", "battery" };
static const char *cat_names[PM_CHK_NCAT] = { N_("網路"), N_("安全性"), N_("系統與軟體更新"), N_("開機與系統穩定"), N_("系統服務"), N_("電腦變慢"),
                                              N_("硬體與驅動"), N_("電池") };
static const char *level_names[] = { N_("沒有問題"), N_("提醒"), N_("注意"), N_("有問題"), N_("不適用") };

const char *pm_check_cat_name(int cat) { return cat >= 0 && cat < PM_CHK_NCAT ? _(cat_names[cat]) : ""; }
const char *pm_check_cat_id(int cat) { return cat >= 0 && cat < PM_CHK_NCAT ? cat_ids[cat] : ""; }
const char *pm_check_level_name(int level) { return level >= 0 && level <= PM_CHK_SKIP ? _(level_names[level]) : ""; }

int pm_check_cat_from_id(const char *id)
{
	for (int i = 0; i < PM_CHK_NCAT; i++) if (id && !strcmp(id, cat_ids[i])) return i;
	return -1;
}

/* ---- 給各類檢查用的小工具（check-int.h） ---- */

PmCheck *chk_add(PmReport *r, const char *id, int level, const char *fmt, ...)
{
	if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 16; r->c = realloc(r->c, (size_t)r->cap * sizeof *r->c); }
	PmCheck *c = &r->c[r->n++];
	memset(c, 0, sizeof *c);
	snprintf(c->id, sizeof c->id, "%s", id);
	c->level = level;
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->title, sizeof c->title, fmt, ap);
	va_end(ap);
	return c;
}

void chk_detail(PmCheck *c, const char *fmt, ...)
{
	size_t l = strlen(c->detail);
	if (l && l < sizeof c->detail - 1) c->detail[l++] = '\n';
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->detail + l, sizeof c->detail - l, fmt, ap);
	va_end(ap);
}

void chk_advice(PmCheck *c, const char *fmt, ...)
{
	size_t l = strlen(c->advice);
	if (l && l < sizeof c->advice - 1) c->advice[l++] = '\n';
	va_list ap;
	va_start(ap, fmt);
	vsnprintf(c->advice + l, sizeof c->advice - l, fmt, ap);
	va_end(ap);
}

void chk_fix(PmCheck *c, const char *fix, const char *arg, const char *label)
{
	snprintf(c->fix, sizeof c->fix, "%s", fix);
	snprintf(c->fix_arg, sizeof c->fix_arg, "%s", arg ? arg : "");
	snprintf(c->fix_label, sizeof c->fix_label, "%s", label);
}

/* 測試時從假的根目錄讀（POMELO_CHECK_ROOT）；每個執行緒輪流用 8 個緩衝區 */
const char *chk_path(const char *path)
{
	static __thread char buf[8][512];
	static __thread int k;
	const char *root = getenv("POMELO_CHECK_ROOT");
	if (!root || !*root) return path;
	char *b = buf[k++ % 8];
	snprintf(b, sizeof buf[0], "%s%s", root, path);
	return b;
}

int chk_read(const char *path, char *out, size_t n)
{
	out[0] = 0;
	FILE *f = fopen(chk_path(path), "r");
	if (!f) return 0;
	size_t k = fread(out, 1, n - 1, f);
	fclose(f);
	out[k] = 0;
	while (k && (out[k - 1] == '\n' || out[k - 1] == ' ')) out[--k] = 0;
	return 1;
}

long chk_read_long(const char *path, long def)
{
	char b[64];
	if (!chk_read(path, b, sizeof b) || !b[0]) return def;
	return strtol(b, NULL, 10);
}

char *chk_run(const char *cmd) { return pm_run(cmd); }

long chk_now_ms(void)
{
	struct timeval tv;
	gettimeofday(&tv, NULL);
	return tv.tv_sec * 1000L + tv.tv_usec / 1000;
}

/* 一行一行讀指令輸出：for (char *l = out, *nx; l && *l; l = nx) { nx = chk_line(l); … } */
char *chk_line(char *l)
{
	char *e = strchr(l, '\n');
	if (!e) return l + strlen(l);
	*e = 0;
	return e + 1;
}

/* nmcli -t 的欄位：冒號分隔，值裡的冒號寫成 \: */
int chk_split_colon(char *line, char **f, int max)
{
	int n = 0;
	char *w = line;
	f[n++] = line;
	for (char *p = line; *p; p++) {
		if (*p == '\\' && p[1]) { *w++ = *++p; continue; }
		if (*p == ':' && n < max) { *w++ = 0; f[n++] = w; continue; }
		*w++ = *p;
	}
	*w = 0;
	return n;
}

/* ---- 執行、報告 ---- */

/* ---- 不能自動修正的項目：給「可能原因、可以試試」的建議（誠實，不保證能解決）---- */
static const struct { const char *prefix, *text; } hint_tab[] = {
	{ "net.service", N_("可能原因：網路服務（NetworkManager）被停掉或當掉了。可以試試：在終端機執行 systemctl status NetworkManager 看原因，再用 sudo systemctl restart NetworkManager 重新啟動（需要管理員）。") },
	{ "net.cable", N_("可能原因：網路線沒插好或壞了，或交換器、路由器的孔位有問題。可以試試：重新插拔網路線、換一條線或換一個孔再試。") },
	{ "net.wifi_off", N_("可能原因：Wi-Fi 被關掉了（軟體開關或鍵盤上的飛航模式鍵）。可以試試：到「網路設定」打開 Wi-Fi，或按鍵盤上的無線開關。") },
	{ "net.wifi_sec", N_("可能原因：這個 Wi-Fi 用的加密太舊或沒有加密，別人比較容易偷看或闖入。可以試試：如果是你自己的路由器，到路由器設定改成 WPA2 或 WPA3；不是自己的網路，就避免在上面輸入密碼或登入重要帳號。") },
	{ "net.signal", N_("可能原因：離路由器太遠、中間隔了牆，或附近有干擾。可以試試：靠近路由器、改用有線網路，或把路由器放在比較開闊的位置。") },
	{ "net.channel", N_("可能原因：同一個頻道上有太多 Wi-Fi，互相干擾。可以試試：到路由器設定換一個比較空的頻道，或改用 5 GHz。") },
	{ "net.link", N_("可能原因：沒有連上任何網路。可以試試：確認網路線或 Wi-Fi 已連上，到「網路設定」看有沒有可用的連線。") },
	{ "net.ip", N_("可能原因：沒有拿到 IP 位址，常見是路由器的 DHCP 沒回應。可以試試：重新連線或重新啟動路由器；公司網路請管理員確認 DHCP 設定。") },
	{ "net.gateway", N_("可能原因：路由器沒開、網路線或 Wi-Fi 沒接好，或沒有拿到網路設定（DHCP）。可以試試：重新插拔網路線或重新連 Wi-Fi、重新啟動路由器；仍不行就請網路管理員確認。") },
	{ "net.internet", N_("可能原因：路由器沒有連到外面的網路（電信業者或數據機的問題）。可以試試：看看其他裝置能不能上網；都不能的話，重新啟動數據機與路由器，或聯絡網路業者。") },
	{ "net.dns_override", N_("這只是提醒：這個網路被設定成用公共 DNS。如果不是你自己設的，可以到「網路設定」確認；有些公司網路用公共 DNS 會連不到內部網站。") },
	{ "net.dns", N_("可能原因：目前的 DNS 伺服器反應慢或沒回應。可以試試：到「網路設定」換一組 DNS，或請管理員檢查 DNS 伺服器；換個網路再試，確認是不是這個網路的問題。") },
	{ "net.vpn", N_("這只是提醒：VPN 連線中時，部分網站與內部網路會走 VPN。如果網路變慢或連不上某些網站，可以試試先中斷 VPN。") },
	{ "net.proxy", N_("這只是提醒：有設定代理伺服器（Proxy），網路連線會經過它。如果某些程式連不上，可以到「網路設定」確認代理設定是否正確。") },
	{ "perf.background", N_("可能原因：背景有程式在忙（更新、索引、備份等）。可以試試：到「活動監視器」看哪個程式最吃資源，不需要的先關掉；多半等它做完就會恢復。") },
	{ "perf.hdd", N_("系統裝在傳統硬碟（HDD）上，開機與開程式會比 SSD 慢。可以試試：關掉不必要的開機自動啟動項目；想大幅改善的話，換成 SSD 最有效（需要換硬體）。") },
	{ "perf.powersave", N_("目前是省電模式，處理器會降速。可以試試：需要效能時，到「電源」設定改成平衡或效能模式（插電時通常沒問題）。") },
	{ "perf.zombie", N_("殭屍程序通常是某個程式沒好好收尾，不佔資源，只是名稱還留著。可以試試：關掉產生它們的程式，或重新開機會清掉；只有數量很多而且一直增加才需要處理。") },
	{ "perf.mem", N_("可能原因：同時開的程式或瀏覽器分頁太多。可以試試：關掉用不到的程式與分頁；常常這樣的話，加記憶體是最有效的辦法。") },
	{ "perf.io", N_("可能原因：硬碟正在大量讀寫（備份、更新、索引）。可以試試：到「活動監視器」看是哪個程式，等它做完；硬碟很舊或快壞的話也會這樣。") },
	{ "perf.thermal", N_("可能原因：散熱不良（灰塵、出風口被擋住、風扇故障）。可以試試：清一下散熱孔、把電腦放在通風的地方；溫度一直很高的話，請檢查風扇或送修。") },
	{ "perf.oom", N_("系統曾經因為記憶體不夠而強制結束程式。可以試試：減少同時開的程式；常常發生的話，加記憶體或增加交換空間（swap）。") },
	{ "perf.cpu", N_("可能原因：有程式一直占著處理器。可以試試：到「活動監視器」找出最吃資源的程式，不需要的先關掉；找不到原因的話，到「診斷」看看。") },
	{ "sec.updates_old", N_("套件清單很久沒更新，所以上面的更新數字可能不準。可以試試：到「軟體中心」重新整理更新清單（需要網路）。") },
	{ "sec.updates", N_("可能原因：有安全性更新還沒安裝。可以試試：到「軟體中心」的更新頁安裝更新（有些更新要重新開機才生效）。") },
	{ "sec.port", N_("這個服務可以從網路連進來。可能原因：有程式在對外提供服務。可以試試：確認你真的需要它；不需要就停用那個服務，需要的話用防火牆只允許需要的來源連線。") },
	{ "sec.firewall", N_("防火牆沒開，對外開放的服務都可能被別人連到。可以試試：到「防火牆」開啟，只開放需要的埠；放在路由器後面也建議開著。") },
	{ "sec.mac", N_("沒有 AppArmor 或 SELinux 時，程式被入侵後能做的事比較不受限制。可以試試：這通常是發行版預設或你自己的選擇；有需要的話請管理員評估啟用（可能影響某些程式）。") },
	{ "sec.home", N_("其他帳號可以看你家目錄裡的檔案。可以試試：在家目錄的內容裡把群組與其他人的權限拿掉（只留自己）；或請管理員調整新帳號的預設權限（umask）。") },
	{ "sec.vuln", N_("還沒有漏洞資料，所以比不出已知漏洞（CVE）。可以試試：到「套件清單」頁按「更新漏洞資料」（需要網路，資料只存在這台電腦）。") },
	{ "sec.virus", N_("可能原因：上次掃描找到了可疑的檔案，或很久沒有掃描。可以試試：到「病毒掃描」頁看清單，確認不是誤報後再隔離；沒掃過的話可以掃一次。") },
	{ "sec.ssh_fail", N_("可能原因：有人在猜 SSH 的密碼。可以試試：改用金鑰登入並關掉密碼登入，或用防火牆限制誰能連 SSH；也可以到「入侵檢查」看有沒有異常登入。") },
	{ "sec.sshkey", N_("可能原因：SSH 金鑰沒有設密碼或權限太寬。可以試試：用 ssh-keygen -p 為金鑰加上密碼，並確認私鑰只有你自己能讀（權限 600）。") },
	{ "sec.sshd", N_("可能原因：SSH 伺服器的設定太寬鬆（例如允許 root 或密碼登入）。可以試試：請管理員檢查 /etc/ssh/sshd_config，改成只允許金鑰登入、不允許 root 直接登入，改完重新啟動 sshd。") },
	{ "sec.ssh", N_("可能原因：SSH 對網路開放，而且接受密碼登入。可以試試：改用金鑰登入並關掉密碼登入，或用防火牆限制誰能連線。") },
	{ "sec.admin_user", N_("這只是提醒：你的帳號是管理員。可以試試：平常用一般帳號做事，需要時才用管理員權限。") },
	{ "sec.admin", N_("這一項需要管理員權限才查得到。可以試試：按「也檢查需要管理員的項目」並輸入管理員密碼。") },
	{ "sec.autologin", N_("可能原因：開機後不用輸入密碼就直接登入。可以試試：到「登入管理員」或使用者設定關掉自動登入，尤其是筆電或有別人會接觸的電腦。") },
	{ "sec.autostart", N_("可能原因：有程式設定成一登入就自動執行。可以試試：看一下清單裡有沒有不認得的項目，不需要的到「系統設定」的開機自動啟動關掉；不認得而且來路不明的請特別小心。") },
	{ "sec.docker", N_("可能原因：容器（Docker）服務對網路開放，或你的帳號在 docker 群組（等同管理員權限）。可以試試：確認有需要；不需要就停用，或請管理員限制誰能使用。") },
	{ "sec.empty_pw", N_("可能原因：有帳號沒有設密碼。可以試試：請管理員用 passwd 幫該帳號設密碼，或停用不用的帳號。") },
	{ "sec.encrypt", N_("可能原因：磁碟沒有加密，電腦遺失時資料容易被讀走。可以試試：這通常要在安裝時選擇；已經裝好的系統，請先備份再評估重新安裝並啟用磁碟加密。") },
	{ "sec.nopasswd", N_("可能原因：sudo 設定成不用密碼。可以試試：請管理員檢查 /etc/sudoers 與 /etc/sudoers.d，需要時才保留，其他改成要輸入密碼。") },
	{ "sec.process", N_("可能原因：有可疑的程式在執行。可以試試：到「入侵檢查」做完整檢查，確認程式的來源；不確定的話先不要刪，請有經驗的人協助判斷。") },
	{ "sec.secureboot", N_("可能原因：沒有啟用安全開機（Secure Boot）。可以試試：到電腦的 BIOS／UEFI 設定看有沒有選項；啟用前請確認系統與驅動支援，否則可能開不了機。") },
	{ "sec.suid", N_("可能原因：有不常見的程式帶有特殊權限（SUID），可能被用來提升權限。可以試試：確認是不是你自己或某個套件安裝的；來路不明的請管理員檢查。") },
	{ "sec.tmpexec", N_("可能原因：暫存資料夾裡有可執行的檔案。可以試試：確認是哪個程式放的；不認得的先不要執行，請管理員檢查。") },
	{ "sec.weak_hash", N_("可能原因：帳號密碼用了較弱的雜湊方式存放。可以試試：請管理員檢查 /etc/login.defs 的設定，並讓相關帳號重新設定密碼。") },
	{ "sec.lock", N_("可能原因：閒置時不會自動鎖定螢幕。可以試試：到「螢幕保護程式」或「電源」設定開啟閒置自動鎖定。") },
	{ "svc.", N_("可能原因：服務沒有啟動、設定有錯，或埠被別的程式佔用。可以試試：在終端機用 systemctl status 與 journalctl -u 服務名稱 看錯誤訊息；改設定前先備份。") },
	{ "sys.failed", N_("可能原因：服務設定有誤、相依的東西不在，或每次開機都失敗。可以試試：用 systemctl status 服務名稱 與 journalctl -u 服務名稱 看原因；不需要的服務可以停用。") },
	{ "sys.crash", N_("可能原因：程式本身有錯誤，或記憶體、驅動有問題。可以試試：更新軟體；同一個程式一直當掉的話，到「系統日誌」看錯誤，或回報給程式作者。") },
	{ "sys.boot", N_("可以試試：到「主機醫生」的診斷看是哪個服務最慢；關掉不需要的開機自動啟動項目。") },
	{ "sys.journal", N_("可能原因：系統日誌累積太多。可以試試：在終端機執行 sudo journalctl --vacuum-size=500M 縮減日誌（需要管理員），也看看是不是有服務一直在寫錯誤。") },
	{ "sys.space", N_("可能原因：檔案、快取或日誌占滿了磁碟。可以試試：到「儲存空間」看哪些東西最佔位置，清掉不需要的；我不會自己刪你的檔案。") },
	{ "sys.time", N_("可能原因：沒有開啟自動校時，或網路不通。可以試試：確認網路正常後，到「日期與時間」開啟自動設定時間；時間不準會讓憑證與登入出問題。") },
	{ "sys.uptime", N_("很久沒重新開機，有些更新要重新開機才會生效。可以試試：存好檔案後，找個方便的時間重新開機。") },
	{ "sys.disk_err", N_("可能原因：硬碟快壞了，或排線、電源接觸不良。可以試試：先備份重要資料，再用 smartctl 檢查硬碟；這是硬體問題，我沒辦法用軟體修好。") },
	{ "sys.kernel", N_("可能原因：核心回報了錯誤，常見於驅動或硬體問題。可以試試：更新系統與核心；把「系統日誌」裡的錯誤訊息拿去搜尋，或請有經驗的人協助。") },
	{ "sys.mce", N_("可能原因：處理器或記憶體發生硬體錯誤。可以試試：先備份重要資料；用 memtest 測試記憶體，持續發生就要送修。這是硬體問題，我沒辦法用軟體修好。") },
	{ "sys.restarts", N_("可能原因：服務一直重新啟動，通常是它自己有錯。可以試試：用 journalctl -u 服務名稱 看錯誤訊息，修好設定或停用不需要的服務。") },
	{ "sys.logs", N_("可以試試：到「系統日誌」看詳細的錯誤訊息；同一個錯誤一直出現的話，把它拿去搜尋或請有經驗的人協助。") },
	{ "upd.os", N_("發行版不再提供更新後，會漸漸出現沒有修補的漏洞。可以試試：規劃升級到仍在支援的版本，升級前先備份重要資料。") },
	{ "upd.pending", N_("可以試試：到「軟體中心」的更新頁安裝更新；有些更新要重新開機才生效。") },
	{ "upd.lists", N_("可能原因：很久沒有更新套件清單，或更新失敗。可以試試：到「軟體中心」重新整理；失敗的話檢查網路與套件來源設定。") },
	{ "upd.auto", N_("可以試試：安全性更新沒有自動安裝時，可以到「軟體中心」手動更新，或請管理員設定自動更新。") },
	{ "upd.broken", N_("可能原因：上次安裝或更新中途被打斷。可以試試：在終端機執行 sudo dpkg --configure -a（Debian、Ubuntu）或 sudo dnf check（Fedora、Rocky），看錯誤訊息再處理。") },
	{ "upd.reboot", N_("更新已經裝好，但要重新開機才會生效。可以試試：存好檔案後重新開機。") },
	{ "upd.firmware", N_("有韌體更新可以安裝。可以試試：在終端機執行 fwupdmgr get-updates 看內容，確認後再更新；更新途中不要斷電。") },
	{ "upd.hold", N_("有套件被設成不更新（保留）。可以試試：確認是你自己設的；不是的話，請管理員檢查為什麼被保留。") },
	{ "upd.space", N_("可能原因：系統磁碟快滿了，更新可能會失敗。可以試試：到「儲存空間」清出空間再更新。") },
	{ "upd.pomelo", N_("可以試試：到「軟體中心」看有沒有 Pomelo 的新版本。") },
	{ "hw.nodriver", N_("可能原因：這個裝置還沒有驅動程式。可以試試：到「軟體中心」看有沒有可裝的驅動；有些裝置在這個發行版上本來就不支援。") },
	{ "hw.audio", N_("可能原因：沒有接喇叭或耳機，或音效裝置缺驅動、韌體。可以試試：確認接好，到「聲音」設定看有沒有裝置；沒有的話可能要裝驅動或韌體。") },
	{ "hw.disk", N_("可能原因：硬碟自我檢測回報有問題。可以試試：先備份重要資料，再用 smartctl -a 看詳細內容；這是硬體問題，我沒辦法用軟體修好。") },
	{ "hw.firmware", N_("可以試試：在終端機執行 fwupdmgr get-updates 看有哪些韌體更新，確認後再更新；更新途中不要斷電。") },
	{ "hw.gpu", N_("可能原因：顯示卡驅動沒有裝好或太舊。可以試試：到「軟體中心」看有沒有可裝的驅動；重新開機後再看一次。") },
	{ "hw.usb", N_("可能原因：USB 裝置接觸不良或電力不足。可以試試：換一個孔、換一條線，或接上有供電的集線器。") },
	{ "hw.info", N_("可以試試：這只是硬體資訊，不需要處理。") },
	{ "bat.threshold", N_("電池一直充到 100% 會比較快老化。可以試試：機型支援的話，到「電源」設定把充電上限設在 80% 左右。") },
	{ "bat.notcharging", N_("可能原因：充電器或接頭接觸不良，或電池、充電器有問題。可以試試：換個插座、重新插拔充電器；仍不行就檢查或更換充電器。") },
};

/* 這一項沒有建議時的備用建議（依代號的開頭找；找不到給通用的）。回傳的字串已翻譯 */
const char *pm_check_hint(const PmCheck *c)
{
	for (size_t i = 0; i < LEN(hint_tab); i++) if (!strncmp(c->id, hint_tab[i].prefix, strlen(hint_tab[i].prefix))) return _(hint_tab[i].text);
	return _("這一項我沒辦法自動修正。可以試試：先看上面的說明，依說明調整對應的設定；不確定的話請管理員或有經驗的人協助。");
}

/* 檢查完之後：沒有自動修正、也沒有建議的注意事項，補上建議（寫進報告，介面與小柚都讀得到） */
static void chk_fill_hints(PmReport *r)
{
	for (int i = 0; i < r->n; i++) {
		PmCheck *c = &r->c[i];
		if (c->level < PM_CHK_INFO || c->level > PM_CHK_BAD || c->advice[0] || c->fix[0]) continue;
		chk_advice(c, "%s", pm_check_hint(c));
	}
}

void pm_check_run(int cat, PmReport *r, int flags)
{
	memset(r, 0, sizeof *r);
	r->cat = cat;
	r->admin = (flags & PM_CHK_ADMIN) != 0;
	long t0 = chk_now_ms();
	switch (cat) {
	case PM_CHK_NETWORK: chk_network(r, flags); break;
	case PM_CHK_SECURITY: chk_security(r, flags); break;
	case PM_CHK_UPDATES: chk_updates(r, flags); break;
	case PM_CHK_STABILITY: chk_stability(r, flags); break;
	case PM_CHK_SERVICES: chk_services(r, flags); break;
	case PM_CHK_PERFORMANCE: chk_performance(r, flags); break;
	case PM_CHK_HARDWARE: chk_hardware(r, flags); break;
	case PM_CHK_BATTERY: chk_battery(r, flags); break;
	}
	chk_fill_hints(r);
	r->ms = chk_now_ms() - t0;
}

void pm_report_free(PmReport *r)
{
	free(r->c);
	r->c = NULL;
	r->n = r->cap = 0;
}

int pm_report_worst(const PmReport *r)
{
	int w = PM_CHK_OK;
	for (int i = 0; i < r->n; i++) if (r->c[i].level != PM_CHK_SKIP && r->c[i].level > w) w = r->c[i].level;
	return w;
}

int pm_report_count(const PmReport *r, int level)
{
	int n = 0;
	for (int i = 0; i < r->n; i++) n += r->c[i].level == level;
	return n;
}

static void json_str(FILE *f, const char *s)
{
	fputc('"', f);
	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;
		if (c == '"' || c == '\\') fprintf(f, "\\%c", c);
		else if (c == '\n') fputs("\\n", f);
		else if (c == '\t') fputs("\\t", f);
		else if (c < 0x20) fprintf(f, "\\u%04x", c);
		else fputc(c, f);
	}
	fputc('"', f);
}

static const char *level_ids[] = { "ok", "info", "warn", "bad", "skip" };

void pm_report_json(const PmReport *r, FILE *f)
{
	fprintf(f, "{\"category\":\"%s\",\"name\":", pm_check_cat_id(r->cat));
	json_str(f, pm_check_cat_name(r->cat));
	fprintf(f, ",\"worst\":\"%s\",\"ms\":%ld,\"admin\":%s,\"items\":[", level_ids[pm_report_worst(r)], r->ms, r->admin ? "true" : "false");
	for (int i = 0; i < r->n; i++) {
		const PmCheck *c = &r->c[i];
		fprintf(f, "%s{\"id\":\"%s\",\"level\":\"%s\",\"title\":", i ? "," : "", c->id, level_ids[c->level]);
		json_str(f, c->title);
		fputs(",\"detail\":", f); json_str(f, c->detail);
		fputs(",\"advice\":", f); json_str(f, c->advice);
		if (c->fix[0]) { fputs(",\"fix\":", f); json_str(f, c->fix_label); }
		fputc('}', f);
	}
	fputs("]}\n", f);
}

void pm_report_text(const PmReport *r, FILE *f)
{
	static const char *mark[] = { "✓", "i", "!", "✗", "-" };
	fprintf(f, "== %s\n", pm_check_cat_name(r->cat));
	for (int lv = PM_CHK_BAD; lv >= PM_CHK_OK; lv--)
		for (int i = 0; i < r->n; i++) {
			const PmCheck *c = &r->c[i];
			if (c->level != lv) continue;
			fprintf(f, "[%s] %s\n", mark[c->level], c->title);
			for (const char *p = c->detail; *p; ) { size_t l = strcspn(p, "\n"); fprintf(f, "    %.*s\n", (int)l, p); p += l; if (*p) p++; }
			for (const char *p = c->advice; *p; ) { size_t l = strcspn(p, "\n"); fprintf(f, "    → %.*s\n", (int)l, p); p += l; if (*p) p++; }
		}
	for (int i = 0; i < r->n; i++) if (r->c[i].level == PM_CHK_SKIP) fprintf(f, "[-] %s\n", r->c[i].title);
}

/* ---- 背景執行 ---- */

struct PmCheckJob {
	pthread_t th;
	int cat, flags;
	volatile int done;
	PmReport rep;
};

static void *job_main(void *arg)
{
	PmCheckJob *j = arg;
	pm_check_run(j->cat, &j->rep, j->flags);
	__atomic_store_n(&j->done, 1, __ATOMIC_RELEASE);
	return NULL;
}

PmCheckJob *pm_check_start(int cat, int flags)
{
	PmCheckJob *j = calloc(1, sizeof *j);
	j->cat = cat;
	j->flags = flags;
	if (pthread_create(&j->th, NULL, job_main, j)) { pm_check_run(cat, &j->rep, flags); j->done = 1; j->th = 0; }
	return j;
}

int pm_check_done(PmCheckJob *j) { return j && __atomic_load_n(&j->done, __ATOMIC_ACQUIRE); }

PmReport *pm_check_take(PmCheckJob *j)
{
	if (!j) return NULL;
	if (j->th) pthread_join(j->th, NULL);
	PmReport *r = malloc(sizeof *r);
	*r = j->rep;
	free(j);
	return r;
}

/* ---- 修正動作 ---- */

int pm_check_fix_argv(const PmCheck *c, char **argv, int max, int *admin, char *msg, size_t n)
{
	*admin = 0;
	msg[0] = 0;
	if (!c->fix[0] || max < 8) return 0;
	return chk_fix_argv(c, argv, max, admin, msg, n);
}

int chk_fix_argv(const PmCheck *c, char **argv, int max, int *admin, char *msg, size_t n)
{
	static const struct { const char *pre; int (*fn)(const PmCheck *, char **, int, int *, char *, size_t); } t[] = {
		{ "net.", chk_net_fix }, { "sec.", chk_sec_fix }, { "upd.", chk_upd_fix }, { "sys.", chk_sys_fix }, { "svc.", chk_svc_fix },
		{ "perf.", chk_perf_fix }, { "hw.", chk_hw_fix }, { "bat.", chk_bat_fix },
	};
	for (size_t i = 0; i < LEN(t); i++) if (!strncmp(c->fix, t[i].pre, strlen(t[i].pre))) return t[i].fn(c, argv, max, admin, msg, n);
	return 0;
}

/* 背景執行：中間多一層子程序等指令做完，把結束碼寫進管道（主程式的 SIGCHLD 常常是忽略的，不能 waitpid） */
int pm_check_fix_exec(const PmCheck *c)
{
	char *argv[32], msg[1024];
	int admin = 0;
	int n = pm_check_fix_argv(c, argv, 30, &admin, msg, sizeof msg);
	if (n <= 0) return -1;
	if (!strcmp(argv[0], "@open")) {
		if (strstr(argv[1], "://")) pm_open(argv[1]);
		else pm_spawn(argv[1]);
		return -2;
	}
	int fd[2];
	if (pipe2(fd, O_CLOEXEC)) return -1;
	pid_t p = fork();
	if (p < 0) { close(fd[0]); close(fd[1]); return -1; }
	if (p == 0) {
		if (dpy) close(ConnectionNumber(dpy));
		close(fd[0]);
		setsid();
		signal(SIGCHLD, SIG_DFL);
		int nul = open("/dev/null", O_RDWR);
		if (nul >= 0) { dup2(nul, 0); dup2(nul, 1); dup2(nul, 2); }
		pid_t q2 = fork();
		if (q2 == 0) {
			char *full[36];
			int k = 0;
			if (admin) full[k++] = "pkexec";
			for (int i = 0; i < n && k < 35; i++) full[k++] = argv[i];
			full[k] = NULL;
			execvp(full[0], full);
			_exit(127);
		}
		int st = 0, code = 127;
		if (q2 > 0 && waitpid(q2, &st, 0) == q2) code = WIFEXITED(st) ? WEXITSTATUS(st) : 128;
		if (write(fd[1], &code, sizeof code) < 0) {}
		_exit(0);
	}
	close(fd[1]);
	return fd[0];
}

int pm_check_fix_poll(int fd)
{
	if (fd < 0) return 0;
	struct pollfd p = { .fd = fd, .events = POLLIN };
	if (poll(&p, 1, 0) <= 0) return -1;
	int code = 127;
	if (read(fd, &code, sizeof code) != sizeof code) code = 127;
	close(fd);
	return code;
}

/* ---- 畫面 ---- */

/* 各類的圖示：圓角方塊漸層＋白色圖案（跟系統設定的圖示同一種樣式） */
static cairo_t *icon_tile(cairo_surface_t **out, unsigned top, unsigned bottom)
{
	*out = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
	cairo_t *cr = cairo_create(*out);
	pm_rrect(cr, 2, 2, 52, 52, 12, 12);
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 2, 0, 54);
	cairo_pattern_add_color_stop_rgb(g, 0, (top >> 16 & 255) / 255.0, (top >> 8 & 255) / 255.0, (top & 255) / 255.0);
	cairo_pattern_add_color_stop_rgb(g, 1, (bottom >> 16 & 255) / 255.0, (bottom >> 8 & 255) / 255.0, (bottom & 255) / 255.0);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 3.2);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	return cr;
}

void pm_check_icons(void)
{
	static int done;
	if (done) return;
	done = 1;
	cairo_surface_t *s;
	cairo_t *cr;
	/* 網路：地球 */
	cr = icon_tile(&s, 0x4aa3ff, 0x0a6fe0);
	cairo_arc(cr, 28, 28, 14, 0, 2 * M_PI); cairo_stroke(cr);
	cairo_save(cr); cairo_translate(cr, 28, 28); cairo_scale(cr, 0.45, 1); cairo_arc(cr, 0, 0, 14, 0, 2 * M_PI); cairo_restore(cr); cairo_stroke(cr);
	cairo_move_to(cr, 14, 28); cairo_line_to(cr, 42, 28); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-network", s);
	/* 安全性：盾牌＋勾 */
	cr = icon_tile(&s, 0x3ccf7a, 0x1e9e55);
	cairo_move_to(cr, 28, 12); cairo_line_to(cr, 41, 17); cairo_curve_to(cr, 41, 32, 36, 40, 28, 45); cairo_curve_to(cr, 20, 40, 15, 32, 15, 17); cairo_close_path(cr);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.12, 0.62, 0.33);
	cairo_move_to(cr, 22, 28); cairo_line_to(cr, 26.5, 32.5); cairo_line_to(cr, 34, 24); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-security", s);
	/* 更新：兩個繞圈的箭頭 */
	cr = icon_tile(&s, 0x6b7bff, 0x4148d6);
	cairo_arc(cr, 28, 28, 13, -M_PI * 0.15, M_PI * 0.75); cairo_stroke(cr);
	cairo_arc(cr, 28, 28, 13, M_PI * 0.85, M_PI * 1.75); cairo_stroke(cr);
	cairo_move_to(cr, 39, 18); cairo_line_to(cr, 40.5, 24.5); cairo_line_to(cr, 34, 24); cairo_stroke(cr);
	cairo_move_to(cr, 17, 38); cairo_line_to(cr, 15.5, 31.5); cairo_line_to(cr, 22, 32); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-updates", s);
	/* 開機與系統穩定：心電圖 */
	cr = icon_tile(&s, 0xff6b81, 0xe03157);
	cairo_move_to(cr, 11, 29); cairo_line_to(cr, 20, 29); cairo_line_to(cr, 24, 19); cairo_line_to(cr, 30, 39); cairo_line_to(cr, 34, 29); cairo_line_to(cr, 45, 29);
	cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-stability", s);
	/* 系統服務：伺服器機櫃 */
	cr = icon_tile(&s, 0x8e9aaf, 0x5c677d);
	for (int i = 0; i < 3; i++) {
		pm_rrect(cr, 15, 13 + i * 11, 26, 8, 2, 2); cairo_fill(cr);
		cairo_set_source_rgb(cr, 0.36, 0.40, 0.49);
		cairo_arc(cr, 35, 17 + i * 11, 1.6, 0, 2 * M_PI); cairo_fill(cr);
		cairo_set_source_rgb(cr, 1, 1, 1);
	}
	cairo_destroy(cr); pm_ui_add_icon("@chk-services", s);
	/* 電腦變慢：速度表 */
	cr = icon_tile(&s, 0xffb340, 0xf07c00);
	cairo_arc(cr, 28, 33, 14, M_PI, 2 * M_PI); cairo_stroke(cr);
	cairo_move_to(cr, 28, 33); cairo_line_to(cr, 36, 24); cairo_stroke(cr);
	cairo_arc(cr, 28, 33, 3, 0, 2 * M_PI); cairo_fill(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-performance", s);
	/* 硬體與驅動：晶片 */
	cr = icon_tile(&s, 0x2ec4b6, 0x168a80);
	pm_rrect(cr, 18, 18, 20, 20, 3, 3); cairo_stroke(cr);
	cairo_set_line_width(cr, 2.4);
	for (int i = 0; i < 3; i++) {
		double p = 22 + i * 6;
		cairo_move_to(cr, p, 12); cairo_line_to(cr, p, 17); cairo_move_to(cr, p, 39); cairo_line_to(cr, p, 44);
		cairo_move_to(cr, 12, p); cairo_line_to(cr, 17, p); cairo_move_to(cr, 39, p); cairo_line_to(cr, 44, p);
	}
	cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-hardware", s);
	/* 電池 */
	cr = icon_tile(&s, 0x5fd068, 0x2f9e3b);
	pm_rrect(cr, 12, 20, 29, 16, 3, 3); cairo_stroke(cr);
	cairo_rectangle(cr, 42, 25, 3, 6); cairo_fill(cr);
	cairo_rectangle(cr, 16, 24, 15, 8); cairo_fill(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-battery", s);
	/* 磁碟（連到「儲存空間」） */
	cr = icon_tile(&s, 0xb0b5c0, 0x7c8391);
	pm_rrect(cr, 13, 17, 30, 22, 4, 4); cairo_stroke(cr);
	cairo_arc(cr, 36, 33, 2, 0, 2 * M_PI); cairo_fill(cr);
	cairo_move_to(cr, 17, 26); cairo_line_to(cr, 39, 26); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-disk", s);
	/* 套件清單：立體的箱子 */
	cr = icon_tile(&s, 0xb08968, 0x8a6442);
	cairo_move_to(cr, 15, 20); cairo_line_to(cr, 28, 13); cairo_line_to(cr, 41, 20); cairo_line_to(cr, 41, 36); cairo_line_to(cr, 28, 43); cairo_line_to(cr, 15, 36); cairo_close_path(cr); cairo_stroke(cr);
	cairo_move_to(cr, 15, 20); cairo_line_to(cr, 28, 27); cairo_line_to(cr, 41, 20); cairo_stroke(cr);
	cairo_move_to(cr, 28, 27); cairo_line_to(cr, 28, 43); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-sbom", s);
	/* 「N 項正常」那一列的綠色勾 */
	s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, 56, 56);
	cr = cairo_create(s);
	cairo_arc(cr, 28, 28, 18, 0, 2 * M_PI);
	cairo_set_source_rgb(cr, 0.20, 0.78, 0.35);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 1, 1, 1);
	cairo_set_line_width(cr, 4);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, 20, 28); cairo_line_to(cr, 26, 34); cairo_line_to(cr, 36, 22); cairo_stroke(cr);
	cairo_destroy(cr); pm_ui_add_icon("@chk-ok", s);
}

/* 分區：需要處理、建議注意、提醒；正常與不適用的收在最後一列，點了才展開 */
int pm_ui_report(PmUI *u, const PmReport *r)
{
	pm_check_icons();
	static int expanded[PM_CHK_NCAT];
	static const char *caps[] = { NULL, N_("提醒"), N_("建議注意"), N_("需要處理") };
	int hit = -1, nok = 0;
	for (int lv = PM_CHK_BAD; lv >= PM_CHK_INFO; lv--) {
		int any = 0;
		for (int i = 0; i < r->n; i++) any |= r->c[i].level == lv;
		if (!any) continue;
		pm_ui_group(u, _(caps[lv]));
		for (int i = 0; i < r->n; i++) {
			const PmCheck *c = &r->c[i];
			if (c->level != lv) continue;
			if (pm_ui_status(u, c->level, c->title, c->detail, c->advice, c->fix[0] ? c->fix_label : NULL)) hit = i;
		}
		pm_ui_end(u);
	}
	for (int i = 0; i < r->n; i++) nok += r->c[i].level == PM_CHK_OK || r->c[i].level == PM_CHK_SKIP;
	if (!nok) return hit;
	int cat = r->cat >= 0 && r->cat < PM_CHK_NCAT ? r->cat : 0;
	pm_ui_group(u, _("沒有問題"));
	if (!expanded[cat]) {
		char t[128];
		snprintf(t, sizeof t, _("%d 項正常"), nok);
		if (pm_ui_item(u, "@chk-ok", t, NULL, _("顯示"), 0)) { expanded[cat] = 1; pm_ui_redraw(u); }
		pm_ui_end(u);
		return hit;
	}
	for (int lv = PM_CHK_OK; lv <= PM_CHK_SKIP; lv += PM_CHK_SKIP - PM_CHK_OK)
		for (int i = 0; i < r->n; i++) {
			const PmCheck *c = &r->c[i];
			if (c->level != lv) continue;
			if (pm_ui_status(u, c->level, c->title, c->detail, c->advice, c->fix[0] ? c->fix_label : NULL)) hit = i;
		}
	if (pm_ui_item(u, NULL, _("收起正常的項目"), NULL, NULL, 0)) { expanded[cat] = 0; pm_ui_redraw(u); }
	pm_ui_end(u);
	return hit;
}

int pm_ui_check(PmUI *u, const PmReport *r, PmCheckUI *st)
{
	int again = 0;
	if (st->fd >= 0) {
		int code = pm_check_fix_poll(st->fd);
		if (code >= 0) { st->fd = -1; st->last = code; again = 1; }
	}
	if (st->fd >= 0) {
		char t[160];
		snprintf(t, sizeof t, _("正在執行「%s」…"), st->label);
		pm_ui_group(u, NULL);
		pm_ui_status(u, PM_CHK_INFO, t, st->admin ? _("如果跳出密碼視窗，請輸入你的密碼。") : NULL, NULL, NULL);
		pm_ui_end(u);
	} else if (st->pending >= 0 && st->pending < r->n) {
		/* 按了修正按鈕：先在這裡問 */
		const PmCheck *c = &r->c[st->pending];
		char *argv[32], msg[1024], q[200];
		int admin = 0;
		pm_check_fix_argv(c, argv, 30, &admin, msg, sizeof msg);
		snprintf(q, sizeof q, _("要%s嗎？"), c->fix_label);
		pm_ui_group(u, NULL);
		pm_ui_status(u, PM_CHK_INFO, q, msg, admin ? _("需要輸入管理員密碼。") : NULL, NULL);
		pm_ui_end(u);
		const char *btn[2] = { _("取消"), c->fix_label };
		int b = pm_ui_buttons(u, btn, 2, 1);
		if (b < 0 && u->key == XK_Escape) b = 0;
		pm_ui_space(u, 12);
		if (b == 0) st->pending = -1;
		else if (b == 1) {
			snprintf(st->label, sizeof st->label, "%s", c->fix_label);
			st->admin = admin;
			st->last = -1;
			st->fd = pm_check_fix_exec(c);
			st->pending = -1;
			if (st->fd == -2) st->fd = -1;
			pm_ui_redraw(u);
		}
	} else if (st->last >= 0) {
		pm_ui_group(u, NULL);
		if (st->last == 0) pm_ui_status(u, PM_CHK_OK, _("已完成，下面是重新檢查的結果"), NULL, NULL, NULL);
		else if (st->last == 126 || st->last == 127) pm_ui_status(u, PM_CHK_INFO, _("已取消（沒有取得管理員權限）"), NULL, NULL, NULL);
		else pm_ui_status(u, PM_CHK_WARN, _("沒有成功完成，請看下面的檢查結果"), NULL, NULL, NULL);
		pm_ui_end(u);
	}
	int hit = pm_ui_report(u, r);
	if (hit >= 0 && st->fd < 0) {
		char *argv[32], msg[1024];
		int admin = 0;
		int n = pm_check_fix_argv(&r->c[hit], argv, 30, &admin, msg, sizeof msg);
		if (n > 0 && !strcmp(argv[0], "@open")) pm_check_fix_exec(&r->c[hit]);   /* 只是開程式或網頁：不用問 */
		else if (n > 0) { st->pending = hit; st->last = -1; u->scroll = 0; pm_ui_redraw(u); }
	}
	return again;
}

