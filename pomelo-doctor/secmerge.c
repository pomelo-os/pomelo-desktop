/* SPDX-License-Identifier: GPL-3.0-or-later */
/* secmerge.c — 安全總覽併入既有的 SBOM／CVE 比對與病毒掃描結果（用本機已有的資料，不連網） */
#include "doctor.h"
#include <pomelo.h>
#include <pomelo-check.h>

static DrFinding *fnew(DrFindings *r, const char *id, int sev, int conf)
{
	if (r->n == r->cap) { r->cap = r->cap ? r->cap * 2 : 16; r->f = realloc(r->f, r->cap * sizeof *r->f); }
	DrFinding *f = &r->f[r->n++];
	memset(f, 0, sizeof *f);
	snprintf(f->id, sizeof f->id, "%s", id);
	f->sev = sev; f->conf = conf;
	return f;
}

int dr_sec_cve_merge(DrFindings *out)
{
	PmSbom *s = pm_sbom_load();
	if (s) {
		int rc = pm_sbom_match(s);
		if (rc < 0) {
			DrFinding *f = fnew(out, "sec.cve.nodata", DR_SEV_INFO, 50);
			snprintf(f->title, sizeof f->title, "%s", _("還沒有已知漏洞的資料，所以沒有比對套件"));
			snprintf(f->why, sizeof f->why, "%s", _("沒有比對，就不知道已安裝的軟體有沒有被公開的漏洞。"));
			snprintf(f->advice, sizeof f->advice, "%s", _("到「系統設定 → 套件清單」按「更新漏洞資料」（會連網下載一次，之後都在本機比對）。"));
			snprintf(f->fix, sizeof f->fix, "open"); snprintf(f->fix_arg, sizeof f->fix_arg, "pomelo-system --page sbom"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("打開套件清單"));
		} else {
			int worst = 0;
			char names[300] = "";
			int shown = 0;
			for (int i = 0; i < s->n; i++) {
				const PmPkg *p = &s->p[i];
				if (!p->nfix) continue;
				for (int k = 0; k < p->nv; k++) if (p->v[k].status == PM_VULN_FIXABLE && p->v[k].sev > worst) worst = p->v[k].sev;
				if (shown < 4) { size_t l = strlen(names); snprintf(names + l, sizeof names - l, "%s%s", l ? "、" : "", p->name); shown++; }
			}
			if (s->nfix_pkgs > 0) {
				DrFinding *f = fnew(out, "sec.cve.fixable", worst >= 4 ? DR_SEV_HIGH : worst == 3 ? DR_SEV_MED : DR_SEV_LOW, 90);
				snprintf(f->title, sizeof f->title, _("%d 個套件有已知漏洞，而且更新已經出了"), s->nfix_pkgs);
				snprintf(f->evidence, sizeof f->evidence, _("例如：%s%s；最嚴重的程度：%s"), names, s->nfix_pkgs > shown ? _(" 等") : "", pm_vuln_sev_name(worst));
				snprintf(f->why, sizeof f->why, "%s", _("公開的漏洞，攻擊程式通常很快就有人寫出來；更新已經有了，不裝就是白白留著破口。"));
				snprintf(f->advice, sizeof f->advice, "%s", _("安裝更新（安全性更新優先）。"));
				snprintf(f->fix, sizeof f->fix, "open"); snprintf(f->fix_arg, sizeof f->fix_arg, "pomelo-software --updates"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("安裝更新"));
			}
			if (s->nopen_pkgs > 0) {
				DrFinding *f = fnew(out, "sec.cve.open", DR_SEV_INFO, 40);
				snprintf(f->title, sizeof f->title, _("另有 %d 個套件有尚未修補的漏洞"), s->nopen_pkgs);
				snprintf(f->why, sizeof f->why, "%s", _("發行版還沒釋出修正；多半要等官方更新，平常留意即可。"));
				snprintf(f->advice, sizeof f->advice, "%s", _("沒有立即能做的事；有更新時會出現在上面那一項。"));
			}
		}
		pm_sbom_free(s);
	}
	/* 病毒掃描（上次的結果） */
	long last = pm_conf_int("virus.last_scan", 0), found = pm_conf_int("virus.last_found", 0);
	if (last > 0 && found > 0) {
		DrFinding *f = fnew(out, "sec.virus.found", DR_SEV_HIGH, 85);
		snprintf(f->title, sizeof f->title, _("上次病毒掃描找到 %ld 個可疑的檔案"), found);
		snprintf(f->why, sizeof f->why, "%s", _("可疑的檔案可能是病毒或惡意程式；留著它們可能被執行或傳給別人。"));
		snprintf(f->advice, sizeof f->advice, "%s", _("打開病毒掃描，看清單並處理（隔離或刪除）。"));
		snprintf(f->fix, sizeof f->fix, "open"); snprintf(f->fix_arg, sizeof f->fix_arg, "pomelo-system --page virus"); snprintf(f->fix_label, sizeof f->fix_label, "%s", _("打開病毒掃描"));
	}
	return 0;
}
