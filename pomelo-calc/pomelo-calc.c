/* SPDX-License-Identifier: GPL-3.0-or-later */
/* pomelo-calc — Pomelo 計算機
 *
 * 基本模式（四則運算、百分比）與工程模式（括號、次方、根號、三角函數、對數、階乘）。
 * 可以直接用鍵盤輸入整個算式，邊打邊顯示結果；按 = 或 Enter 算出來，並記在「紀錄」裡。
 *
 * 用法：pomelo-calc [--scientific]
 * 快捷鍵：Enter／= 計算、Backspace 刪一個字、Esc 全部清除、Ctrl+C 拷貝結果、Ctrl+V 貼上算式、
 *   Ctrl+H 紀錄、Ctrl+1／Ctrl+2 基本／工程模式、Ctrl+W／Q 關閉
 */
#define _GNU_SOURCE
#include <pomelo.h>
#include <errno.h>
#include <float.h>
#include <sys/select.h>
#include <pomelo-wl.h>

#define PAD 12
#define GAP 8
#define TOP_H 40
#define DISP_H 112
#define MAX_HIST 100

/* ------------------------------------------------------------------ */
/* 計算                                                                */
/* ------------------------------------------------------------------ */

/* 算式內部用 ASCII 存：數字 . + - * / ^ ( ) % ! E，函數 sin( cos( tan( asin( acos( atan( ln( log( sqrt( cbrt(，
 * 常數 pi、e。畫面上再換成 × ÷ − √ π 等符號。 */
enum { E_OK, E_SYNTAX, E_DIV0, E_DOMAIN, E_RANGE };

typedef struct { const char *s; int err, deg; } Parser;

static long double p_add(Parser *p);
static long double p_unary(Parser *p);

static void p_space(Parser *p) { while (*p->s == ' ') p->s++; }

static long double p_number(Parser *p)
{
	const char *s = p->s;
	char buf[128];
	int k = 0, dot = 0;
	while ((isdigit((unsigned char)*s) || (*s == '.' && !dot)) && k < 100) { if (*s == '.') dot = 1; buf[k++] = *s++; }
	if (k == 1 && buf[0] == '.') { p->err = E_SYNTAX; return 0; }
	if (*s == 'E' && (isdigit((unsigned char)s[1]) || ((s[1] == '-' || s[1] == '+') && isdigit((unsigned char)s[2])))) {
		buf[k++] = *s++;
		if (*s == '-' || *s == '+') buf[k++] = *s++;
		while (isdigit((unsigned char)*s) && k < 120) buf[k++] = *s++;
	}
	buf[k] = 0;
	p->s = s;
	errno = 0;
	long double v = strtold(buf, NULL);
	if (errno == ERANGE && isinf(v)) p->err = E_RANGE;
	return v;
}

/* 三角函數的結果很接近 0 時當成 0（例如 sin(π)、cos(90°)） */
static long double snap(long double r, long double x) { return fabsl(r) < 1e-17L * MAX(1.0L, fabsl(x)) ? 0 : r; }

static long double p_call(Parser *p, const char *fn, long double x)
{
	long double a = p->deg ? x * M_PIl / 180 : x;
	if (!strcmp(fn, "sin")) {
		if (p->deg && fmodl(x, 180) == 0) return 0;
		return snap(sinl(a), a);
	}
	if (!strcmp(fn, "cos")) {
		if (p->deg && fmodl(fabsl(x) - 90, 180) == 0) return 0;
		return snap(cosl(a), a);
	}
	if (!strcmp(fn, "tan")) {
		if (p->deg && fmodl(fabsl(x) - 90, 180) == 0) { p->err = E_DOMAIN; return 0; }
		if (p->deg && fmodl(x, 180) == 0) return 0;
		return snap(tanl(a), a);
	}
	long double k = p->deg ? 180 / M_PIl : 1;
	if (!strcmp(fn, "asin") || !strcmp(fn, "acos")) {
		if (x < -1 || x > 1) { p->err = E_DOMAIN; return 0; }
		return (fn[1] == 's' ? asinl(x) : acosl(x)) * k;
	}
	if (!strcmp(fn, "atan")) return atanl(x) * k;
	if (!strcmp(fn, "ln") || !strcmp(fn, "log")) {
		if (x <= 0) { p->err = E_DOMAIN; return 0; }
		return fn[1] == 'n' ? logl(x) : log10l(x);
	}
	if (!strcmp(fn, "sqrt")) {
		if (x < 0) { p->err = E_DOMAIN; return 0; }
		return sqrtl(x);
	}
	if (!strcmp(fn, "cbrt")) return cbrtl(x);
	if (!strcmp(fn, "abs")) return fabsl(x);
	p->err = E_SYNTAX;
	return 0;
}

static long double p_primary(Parser *p)
{
	p_space(p);
	const char *s = p->s;
	if (isdigit((unsigned char)*s) || *s == '.') return p_number(p);
	if (*s == '(') {
		p->s++;
		long double v = p_add(p);
		p_space(p);
		if (*p->s == ')') p->s++;
		else if (*p->s) p->err = E_SYNTAX;   /* 結尾沒關的括號自動補上 */
		return v;
	}
	if (isalpha((unsigned char)*s)) {
		char name[16];
		int k = 0;
		while (isalpha((unsigned char)s[k]) && k < 15) { name[k] = s[k]; k++; }
		name[k] = 0;
		if (!strcmp(name, "pi")) { p->s += 2; return M_PIl; }
		if (!strcmp(name, "e")) { p->s += 1; return M_El; }
		static const char *fns[] = { "asin", "acos", "atan", "sin", "cos", "tan", "ln", "log", "sqrt", "cbrt", "abs" };
		for (unsigned i = 0; i < LEN(fns); i++) {
			if (strcmp(name, fns[i])) continue;
			p->s += k;
			p_space(p);
			long double x;
			if (*p->s == '(') x = p_primary(p);   /* sin(30) */
			else if (!*p->s) { p->err = E_SYNTAX; return 0; }
			else x = p_unary(p);                  /* sin30 */
			if (p->err) return 0;
			return p_call(p, name, x);
		}
		/* "e" 後面接別的字母（例如 epi）：當成 e 乘下一個 */
		if (name[0] == 'e') { p->s += 1; return M_El; }
	}
	p->err = E_SYNTAX;
	return 0;
}

static int pct_flag;   /* 上一個項目是不是「x%」（a + b% 要算成 a 的 b%） */

static long double p_postfix(Parser *p)
{
	long double v = p_primary(p);
	pct_flag = 0;
	for (;;) {
		p_space(p);
		if (*p->s == '!') {
			p->s++;
			if (v < 0 && v == floorl(v)) { p->err = E_DOMAIN; return 0; }
			if (v > 1754) { p->err = E_RANGE; return 0; }
			if (v == floorl(v)) { long double f = 1; for (int i = 2; i <= (int)v; i++) f *= i; v = f; }
			else v = tgammal(v + 1);
			pct_flag = 0;
		} else if (*p->s == '%') {
			p->s++;
			v /= 100;
			pct_flag = 1;
		} else break;
	}
	return v;
}

static long double p_power(Parser *p)
{
	long double b = p_postfix(p);
	int pct = pct_flag;
	p_space(p);
	if (*p->s == '^') {
		p->s++;
		long double e = p_unary(p);   /* 右結合：2^3^2 = 2^9；也可以 2^-1 */
		if (p->err) return 0;
		if (b < 0 && e != floorl(e)) {
			/* 負數開奇數次方根，例如 (-8)^(1/3) */
			long double inv = 1 / e;
			if (fabsl(inv - roundl(inv)) < 1e-12L && ((long long)roundl(inv)) % 2) return -powl(-b, e);
			p->err = E_DOMAIN;
			return 0;
		}
		if (b == 0 && e < 0) { p->err = E_DIV0; return 0; }
		b = powl(b, e);
		pct = 0;
	}
	pct_flag = pct;
	return b;
}

static long double p_unary(Parser *p)
{
	p_space(p);
	if (*p->s == '-') { p->s++; long double v = -p_unary(p); return v; }
	if (*p->s == '+') { p->s++; return p_unary(p); }
	return p_power(p);
}

/* 下一個字可以直接接在後面當乘法嗎（2π、3(4+5)、(1+2)(3+4)、2sin30） */
static int implicit_mul(const char *s) { return *s == '(' || isalpha((unsigned char)*s) || isdigit((unsigned char)*s) || *s == '.'; }

static long double p_mul(Parser *p, int *pct)
{
	long double v = p_unary(p);
	int n = 1;
	*pct = pct_flag;
	for (;;) {
		if (p->err) return 0;
		p_space(p);
		char op = *p->s;
		if (op == '*' || op == '/') p->s++;
		else if (op && implicit_mul(p->s)) op = '*';
		else break;
		long double r = p_unary(p);
		if (p->err) return 0;
		if (op == '/') {
			if (r == 0) { p->err = E_DIV0; return 0; }
			v /= r;
		} else v *= r;
		n++;
	}
	if (n > 1) *pct = 0;
	return v;
}

static long double p_add(Parser *p)
{
	int pct;
	long double v = p_mul(p, &pct);
	for (;;) {
		p_space(p);
		char op = *p->s;
		if (op != '+' && op != '-') break;
		p->s++;
		long double r = p_mul(p, &pct);
		if (p->err) return 0;
		if (pct) r = v * r;   /* 200 + 10% = 220 */
		long double sum = op == '+' ? v + r : v - r;
		/* 0.3 - 0.1 - 0.2 這種只剩誤差的結果當成 0 */
		if (fabsl(sum) < 1e-17L * MAX(fabsl(v), fabsl(r))) sum = 0;
		v = sum;
	}
	return v;
}

static long double evaluate(const char *s, int deg, int *err)
{
	Parser p = { s, E_OK, deg };
	if (!*s) { *err = E_SYNTAX; return 0; }
	long double v = p_add(&p);
	p_space(&p);
	if (!p.err && *p.s) p.err = E_SYNTAX;
	if (!p.err && isnan(v)) p.err = E_DOMAIN;
	if (!p.err && (isinf(v) || fabsl(v) > LDBL_MAX / 10)) p.err = E_RANGE;
	*err = p.err;
	return v;
}

static const char *err_text(int e)
{
	switch (e) {
	case E_DIV0: return _("無法除以零");
	case E_DOMAIN: return _("超出可以計算的範圍");
	case E_RANGE: return _("數字太大");
	default: return _("算式不完整");
	}
}

/* ---------------- 數字格式 ---------------- */

/* 畫面上的字串用 \1…\2 包住上標（次方、×10 的指數）：字型裡沒有完整的上標字元，改成自己畫小字 */
#define SUP_ON "\001"
#define SUP_OFF "\002"

/* 16 位有效數字。pretty = 畫面用（千分位、×10ⁿ），否則是可以再放回算式的寫法（1.5E20） */
static void fmt_num(long double v, char *out, size_t n, int pretty)
{
	if (v == 0) v = 0;   /* -0 */
	char t[64];
	snprintf(t, sizeof t, "%.15Le", v);
	char *ep = strchr(t, 'e');
	int e10 = ep ? atoi(ep + 1) : 0;
	char buf[128];
	if (e10 >= 16 || e10 < -9) {
		*ep = 0;
		char *dot = strchr(t, '.');
		if (dot) { char *z = t + strlen(t) - 1; while (z > dot && *z == '0') *z-- = 0; if (z == dot) *z = 0; }
		if (pretty) snprintf(out, n, "%s%s×10" SUP_ON "%s%d" SUP_OFF, t[0] == '-' ? "−" : "", t + (t[0] == '-'), e10 < 0 ? "−" : "", abs(e10));
		else snprintf(out, n, "%sE%d", t, e10);
		return;
	}
	snprintf(buf, sizeof buf, "%.*Lf", MAX(0, 15 - e10), v);
	if (strchr(buf, '.')) { char *z = buf + strlen(buf) - 1; while (*z == '0') *z-- = 0; if (*z == '.') *z = 0; }
	if (!strcmp(buf, "-0")) strcpy(buf, "0");
	if (!pretty) { snprintf(out, n, "%s", buf); return; }
	/* 千分位 */
	const char *s = buf;
	size_t k = 0;
	if (*s == '-') { if (k + 4 < n) { memcpy(out + k, "−", 3); k += 3; } s++; }
	int intlen = (int)strcspn(s, ".");
	for (int i = 0; s[i] && k + 2 < n; i++) {
		if (i < intlen && i > 0 && (intlen - i) % 3 == 0) out[k++] = ',';
		out[k++] = s[i];
	}
	out[k] = 0;
}

/* 內部算式 → 畫面上的寫法 */
static void pretty_expr(const char *s, char *out, size_t n)
{
	size_t k = 0;
#define PUT(str) do { const char *_p = (str); size_t _l = strlen(_p); if (k + _l < n) { memcpy(out + k, _p, _l); k += _l; } } while (0)
	while (*s) {
		if (isdigit((unsigned char)*s) || (*s == '.' && isdigit((unsigned char)s[1]))) {
			/* 一個數字：整數部分加千分位 */
			const char *b = s;
			while (isdigit((unsigned char)*s)) s++;
			int il = (int)(s - b);
			for (int i = 0; i < il; i++) {
				if (i > 0 && (il - i) % 3 == 0) PUT(",");
				char c[2] = { b[i], 0 };
				PUT(c);
			}
			if (*s == '.') { PUT("."); s++; while (isdigit((unsigned char)*s)) { char c[2] = { *s++, 0 }; PUT(c); } }
			if (*s == 'E' && (isdigit((unsigned char)s[1]) || s[1] == '-' || s[1] == '+')) {
				PUT("×10" SUP_ON);
				s++;
				if (*s == '-') { PUT("−"); s++; } else if (*s == '+') s++;
				while (isdigit((unsigned char)*s)) { char c[2] = { *s++, 0 }; PUT(c); }
				PUT(SUP_OFF);
			}
			continue;
		}
		if (*s == '^' && isdigit((unsigned char)s[1])) {
			const char *q = s + 1;
			while (isdigit((unsigned char)*q)) q++;
			if (*q != '.' && q - s <= 6) {
				PUT(SUP_ON);
				for (s++; s < q; s++) { char c[2] = { *s, 0 }; PUT(c); }
				PUT(SUP_OFF);
				continue;
			}
		}
		static const struct { const char *in, *out; } map[] = {
			{ "asin", "sin" SUP_ON "−1" SUP_OFF }, { "acos", "cos" SUP_ON "−1" SUP_OFF }, { "atan", "tan" SUP_ON "−1" SUP_OFF },
			{ "sqrt", "√" }, { "cbrt", SUP_ON "3" SUP_OFF "√" },
			{ "pi", "π" }, { "*", "×" }, { "/", "÷" }, { "-", "−" },
		};
		int hit = 0;
		for (unsigned i = 0; i < LEN(map) && !hit; i++) {
			size_t l = strlen(map[i].in);
			if (!strncmp(s, map[i].in, l)) { PUT(map[i].out); s += l; hit = 1; }
		}
		if (hit) continue;
		char c[2] = { *s++, 0 };
		PUT(c);
	}
	out[k] = 0;
#undef PUT
}

/* ------------------------------------------------------------------ */
/* 算式編輯                                                            */
/* ------------------------------------------------------------------ */

static char ex[512];            /* 正在輸入的算式 */
static int done;                /* 剛按過 =：畫面顯示結果，接著打數字會重新開始 */
static char res_plain[96], res_pretty[160], last_expr[512];
static int last_err;            /* 按 = 時算不出來的原因 */
static int deg = 1, sci;

typedef struct { char expr[512], res[96]; } Hist;
static Hist hist[MAX_HIST];
static int nhist;

static int is_binop(char c) { return c == '+' || c == '-' || c == '*' || c == '/' || c == '^'; }

static void hist_path(char *out, size_t n)
{
	const char *x = getenv("XDG_DATA_HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/calc-history", x);
	else snprintf(out, n, "%s/.local/share/pomelo/calc-history", getenv("HOME") ? getenv("HOME") : "/tmp");
}

static void hist_load(void)
{
	char p[PATH_MAX], line[1024];
	hist_path(p, sizeof p);
	FILE *f = fopen(p, "r");
	if (!f) return;
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		char *tab = strchr(line, '\t');
		if (!tab) continue;
		*tab = 0;
		if (nhist == MAX_HIST) { memmove(hist, hist + 1, (MAX_HIST - 1) * sizeof *hist); nhist--; }
		snprintf(hist[nhist].expr, sizeof hist[0].expr, "%s", line);
		snprintf(hist[nhist].res, sizeof hist[0].res, "%s", tab + 1);
		nhist++;
	}
	fclose(f);
}

static void hist_save(void)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8];
	hist_path(p, sizeof p);
	char dir[PATH_MAX];
	snprintf(dir, sizeof dir, "%s", p);
	for (char *q = dir + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(dir, 0755); *q = '/'; }
	*strrchr(dir, '/') = 0;
	mkdir(dir, 0755);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	for (int i = 0; i < nhist; i++) fprintf(f, "%s\t%s\n", hist[i].expr, hist[i].res);
	if (fclose(f) == 0) rename(tmp, p); else unlink(tmp);
}

/* 算式最後一個運算元的開頭（數字、常數、括號群組連同前面的函數名稱）；沒有就回傳 n */
static int operand_start(const char *s, int n)
{
	int i = n;
	while (i > 0 && (s[i - 1] == '!' || s[i - 1] == '%')) i--;
	if (i > 0 && s[i - 1] == ')') {
		int depth = 0;
		while (i > 0) {
			i--;
			if (s[i] == ')') depth++;
			else if (s[i] == '(' && --depth == 0) break;
		}
		while (i > 0 && isalpha((unsigned char)s[i - 1])) i--;
		return i;
	}
	if (i > 0 && (isdigit((unsigned char)s[i - 1]) || s[i - 1] == '.')) {
		while (i > 0 && (isdigit((unsigned char)s[i - 1]) || s[i - 1] == '.' ||
		                 (s[i - 1] == 'E' && i > 1 && isdigit((unsigned char)s[i - 2])) ||
		                 ((s[i - 1] == '-' || s[i - 1] == '+') && i > 1 && s[i - 2] == 'E')))
			i--;
		return i;
	}
	if (i > 0 && isalpha((unsigned char)s[i - 1])) {
		while (i > 0 && isalpha((unsigned char)s[i - 1])) i--;
		return i;
	}
	return n;
}

static void ex_append(const char *s)
{
	size_t n = strlen(ex), l = strlen(s);
	if (n + l < sizeof ex - 1) memcpy(ex + n, s, l + 1);
}

/* 剛按過 =：要接著上一個結果算，還是重新開始 */
static void continue_from_result(int keep)
{
	if (!done) return;
	done = 0;
	last_err = 0;
	if (keep && res_plain[0]) {
		if (res_plain[0] == '-') snprintf(ex, sizeof ex, "(%s)", res_plain);
		else snprintf(ex, sizeof ex, "%s", res_plain);
	} else ex[0] = 0;
}

static void insert(const char *s)
{
	char c = s[0];
	int postfix = c == '%' || c == '!' || (c == '^');
	continue_from_result(is_binop(c) || postfix);
	last_err = 0;
	size_t n = strlen(ex);
	if (is_binop(c) && c != '-' && !n) { ex_append("0"); n = 1; }
	if (is_binop(c) && n && is_binop(ex[n - 1]) && !(c == '-' && (ex[n - 1] == '*' || ex[n - 1] == '/' || ex[n - 1] == '^'))) {
		/* 連按兩個運算子：換成後面那個 */
		if (n >= 2 && ex[n - 1] == '-' && is_binop(ex[n - 2])) ex[--n] = 0;
		if (n == 1 && ex[0] == '-') return;
		ex[n - 1] = 0;
		n--;
	}
	if (c == '.') {
		int i = operand_start(ex, (int)n);
		if (i < (int)n && memchr(ex + i, '.', n - i)) return;              /* 這個數字已經有小數點 */
		if (i < (int)n && memchr(ex + i, 'E', n - i)) return;
		if (!n || !isdigit((unsigned char)ex[n - 1])) { ex_append("0."); return; }
	}
	if (isdigit((unsigned char)c)) {   /* 數字開頭的 0 換掉（05 → 5） */
		int i = operand_start(ex, (int)n);
		if ((int)n - i == 1 && ex[i] == '0') ex[i] = 0;
	}
	ex_append(s);
}

static void backspace(void)
{
	if (done) { continue_from_result(1); return; }
	last_err = 0;
	size_t n = strlen(ex);
	if (!n) return;
	/* 函數名稱整個刪掉（sin(、sqrt(），常數 pi 也是 */
	if (ex[n - 1] == '(' || isalpha((unsigned char)ex[n - 1])) {
		size_t i = ex[n - 1] == '(' ? n - 1 : n;
		while (i > 0 && isalpha((unsigned char)ex[i - 1])) i--;
		if (i < n - 1 || (ex[n - 1] != '(' && i < n)) { ex[i] = 0; return; }
	}
	ex[n - 1] = 0;
}

static void clear_all(void) { ex[0] = 0; done = 0; last_err = 0; }

static void negate(void)
{
	if (done) {
		done = 0;
		last_err = 0;
		if (res_plain[0] == '-') snprintf(ex, sizeof ex, "%s", res_plain + 1);
		else snprintf(ex, sizeof ex, "-%s", res_plain);
		return;
	}
	int n = (int)strlen(ex), i = operand_start(ex, n);
	if (i == n) { insert("-"); return; }
	char tmp[sizeof ex];
	if (i > 0 && ex[i - 1] == '-' && (i == 1 || is_binop(ex[i - 2]) || ex[i - 2] == '(')) {
		/* 已經是負數：拿掉負號 */
		snprintf(tmp, sizeof tmp, "%.*s%s", i - 1, ex, ex + i);
	} else if (i > 0 && (ex[i - 1] == '-' || ex[i - 1] == '+')) {
		snprintf(tmp, sizeof tmp, "%.*s%c%s", i - 1, ex, ex[i - 1] == '-' ? '+' : '-', ex + i);
	} else {
		snprintf(tmp, sizeof tmp, "%.*s-%s", i, ex, ex + i);
	}
	snprintf(ex, sizeof ex, "%s", tmp);
}

static void reciprocal(void)
{
	continue_from_result(1);
	int n = (int)strlen(ex), i = operand_start(ex, n);
	if (i == n) { insert("1/("); return; }
	char tmp[sizeof ex];
	snprintf(tmp, sizeof tmp, "%.*s1/(%s)", i, ex, ex + i);
	snprintf(ex, sizeof ex, "%s", tmp);
}

static void equals(void)
{
	if (done || !ex[0]) return;
	int err;
	long double v = evaluate(ex, deg, &err);
	if (err) { last_err = err; return; }
	/* 把沒關的括號補上，紀錄裡才是完整的算式 */
	int depth = 0;
	for (const char *q = ex; *q; q++) depth += *q == '(' ? 1 : *q == ')' ? -1 : 0;
	while (depth-- > 0) ex_append(")");
	snprintf(last_expr, sizeof last_expr, "%s", ex);
	fmt_num(v, res_plain, sizeof res_plain, 0);
	fmt_num(v, res_pretty, sizeof res_pretty, 1);
	if (!nhist || strcmp(hist[nhist - 1].expr, ex) || strcmp(hist[nhist - 1].res, res_plain)) {
		if (nhist == MAX_HIST) { memmove(hist, hist + 1, (MAX_HIST - 1) * sizeof *hist); nhist--; }
		snprintf(hist[nhist].expr, sizeof hist[0].expr, "%s", ex);
		snprintf(hist[nhist].res, sizeof hist[0].res, "%s", res_plain);
		nhist++;
		hist_save();
	}
	done = 1;
	last_err = 0;
}

/* ------------------------------------------------------------------ */
/* 按鍵                                                                */
/* ------------------------------------------------------------------ */

enum { A_INS, A_CLEAR, A_BACK, A_EQ, A_NEG, A_INV, A_DEG };
enum { K_NUM, K_FUNC, K_OP, K_EQ };
typedef struct { const char *label, *ins; int act, kind; KeySym key; } Btn;

static const Btn basic[5][4] = {
	{ { "AC", NULL, A_CLEAR, K_FUNC, XK_Escape }, { "⌫", NULL, A_BACK, K_FUNC, XK_BackSpace }, { "%", "%", A_INS, K_FUNC, XK_percent }, { "÷", "/", A_INS, K_OP, XK_slash } },
	{ { "7", "7", A_INS, K_NUM, XK_7 }, { "8", "8", A_INS, K_NUM, XK_8 }, { "9", "9", A_INS, K_NUM, XK_9 }, { "×", "*", A_INS, K_OP, XK_asterisk } },
	{ { "4", "4", A_INS, K_NUM, XK_4 }, { "5", "5", A_INS, K_NUM, XK_5 }, { "6", "6", A_INS, K_NUM, XK_6 }, { "−", "-", A_INS, K_OP, XK_minus } },
	{ { "1", "1", A_INS, K_NUM, XK_1 }, { "2", "2", A_INS, K_NUM, XK_2 }, { "3", "3", A_INS, K_NUM, XK_3 }, { "+", "+", A_INS, K_OP, XK_plus } },
	{ { "±", NULL, A_NEG, K_NUM, 0 }, { "0", "0", A_INS, K_NUM, XK_0 }, { ".", ".", A_INS, K_NUM, XK_period }, { "=", NULL, A_EQ, K_EQ, XK_Return } },
};
static const Btn science[5][4] = {
	{ { "(", "(", A_INS, K_FUNC, XK_parenleft }, { ")", ")", A_INS, K_FUNC, XK_parenright }, { "x" SUP_ON "2" SUP_OFF, "^2", A_INS, K_FUNC, 0 }, { "x" SUP_ON "y" SUP_OFF, "^", A_INS, K_FUNC, XK_asciicircum } },
	{ { "sin", "sin(", A_INS, K_FUNC, 0 }, { "cos", "cos(", A_INS, K_FUNC, 0 }, { "tan", "tan(", A_INS, K_FUNC, 0 }, { "√", "sqrt(", A_INS, K_FUNC, 0 } },
	{ { "sin" SUP_ON "−1" SUP_OFF, "asin(", A_INS, K_FUNC, 0 }, { "cos" SUP_ON "−1" SUP_OFF, "acos(", A_INS, K_FUNC, 0 }, { "tan" SUP_ON "−1" SUP_OFF, "atan(", A_INS, K_FUNC, 0 }, { SUP_ON "3" SUP_OFF "√", "cbrt(", A_INS, K_FUNC, 0 } },
	{ { "ln", "ln(", A_INS, K_FUNC, 0 }, { "log", "log(", A_INS, K_FUNC, 0 }, { "e" SUP_ON "x" SUP_OFF, "e^", A_INS, K_FUNC, 0 }, { "π", "pi", A_INS, K_FUNC, 0 } },
	{ { "DEG", NULL, A_DEG, K_FUNC, 0 }, { "n!", "!", A_INS, K_FUNC, XK_exclam }, { "1/x", NULL, A_INV, K_FUNC, 0 }, { "e", "e", A_INS, K_FUNC, 0 } },
};

static int ncols(void) { return sci ? 8 : 4; }

static const Btn *btn_at(int r, int c)
{
	if (sci) return c < 4 ? &science[r][c] : &basic[r][c - 4];
	return &basic[r][c];
}

static void press(const Btn *b)
{
	switch (b->act) {
	case A_INS: insert(b->ins); break;
	case A_CLEAR: clear_all(); break;
	case A_BACK: backspace(); break;
	case A_EQ: equals(); break;
	case A_NEG: negate(); break;
	case A_INV: reciprocal(); break;
	case A_DEG: deg = !deg; pm_conf_set_int("calc.degrees", deg); break;
	}
}

/* ------------------------------------------------------------------ */
/* 視窗                                                                */
/* ------------------------------------------------------------------ */

static Window win;
static PmWl *wl;   /* 原生 Wayland 的視窗（NULL＝X11） */
static int W = 340, H = 520;
static Atom a_delete, a_utf8, a_targets, a_clipboard, a_paste, a_netname;
static char *clipbuf;
static int hover_r = -1, hover_c = -1, down_r = -1, down_c = -1;
static int flash_r = -1, flash_c = -1;
static long flash_until, toast_until;
static char toast[128];
static int show_hist, hist_scroll, hover_hist = -1, hover_top = -1;
static int seg_x[3], hist_btn_x;

static unsigned col_bg, col_text, col_dim, col_num, col_func, col_line;

static void colors(void)
{
	col_bg = pm_dark ? 0x1c1c1e : 0xf2f2f7;
	col_text = pm_dark ? 0xf2f2f2 : 0x1d1d1f;
	col_dim = pm_dark ? 0x98989d : 0x8e8e93;
	col_num = pm_dark ? 0x3a3a3c : 0xffffff;
	col_func = pm_dark ? 0x2c2c2e : 0xe3e3e8;
	col_line = pm_dark ? 0x3a3a3c : 0xd1d1d6;
}

static void grid(double *x0, double *y0, double *bw, double *bh)
{
	*x0 = PAD;
	*y0 = TOP_H + DISP_H;
	int nc = ncols();
	*bw = (W - 2 * PAD - (nc - 1) * GAP) / (double)nc;
	*bh = (H - *y0 - PAD - 4 * GAP) / 5.0;
}

static void draw_clock_icon(cairo_t *cr, double cx, double cy)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.6);
	cairo_arc(cr, cx, cy, 7.5, 0, 2 * M_PI);
	cairo_stroke(cr);
	cairo_move_to(cr, cx, cy - 4.5);
	cairo_line_to(cr, cx, cy);
	cairo_line_to(cr, cx + 3.5, cy + 2);
	cairo_stroke(cr);
}

/* 有上標記號（\1…\2）的字串：量寬度、畫出來 */
static double rich(cairo_t *cr, const char *s, double x, double yc, double fs, int bold, int paint)
{
	double w = 0;
	int sup = 0;
	char run[1200];
	while (*s) {
		size_t k = 0;
		while (s[k] && s[k] != 1 && s[k] != 2 && k < sizeof run - 1) k++;
		memcpy(run, s, k);
		run[k] = 0;
		if (k) {
			pm_font(cr, sup ? fs * 0.6 : fs, bold);
			if (paint) pm_text(cr, x + w, sup ? yc - fs * 0.34 : yc, run);
			w += pm_textw(cr, run);
		}
		s += k;
		if (*s == 1) { sup = 1; s++; }
		else if (*s == 2) { sup = 0; s++; }
	}
	return w;
}

static double rich_w(cairo_t *cr, const char *s, double fs, int bold) { return rich(cr, s, 0, 0, fs, bold, 0); }

static double fit_size(cairo_t *cr, const char *s, double maxw, double big, double small, int bold)
{
	double fs = big;
	while (fs > small && rich_w(cr, s, fs, bold) > maxw) fs -= 2;
	return fs;
}

/* 靠右畫；太長時保留右邊（最後打的字），左邊用 … */
static void right_text(cairo_t *cr, const char *s, double right, double yc, double maxw, double fs, int bold)
{
	double w = rich_w(cr, s, fs, bold);
	if (w <= maxw) { rich(cr, s, right - w, yc, fs, bold, 1); return; }
	const char *p = s;
	int sup = 0;
	char buf[1300];
	for (;;) {
		snprintf(buf, sizeof buf, "…%s%s", sup ? SUP_ON : "", p);
		if (!*p || rich_w(cr, buf, fs, bold) <= maxw) break;
		if (*p == 1) sup = 1;
		else if (*p == 2) sup = 0;
		p++;
		while (((unsigned char)*p & 0xc0) == 0x80) p++;
	}
	rich(cr, buf, right - rich_w(cr, buf, fs, bold), yc, fs, bold, 1);
}

/* ⌫ */
static void draw_backspace(cairo_t *cr, double cx, double cy, double k)
{
	cairo_new_path(cr);
	cairo_set_line_width(cr, 1.7);
	cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
	cairo_move_to(cr, cx - 11 * k, cy);
	cairo_line_to(cr, cx - 5 * k, cy - 7.5 * k);
	cairo_line_to(cr, cx + 11 * k, cy - 7.5 * k);
	cairo_line_to(cr, cx + 11 * k, cy + 7.5 * k);
	cairo_line_to(cr, cx - 5 * k, cy + 7.5 * k);
	cairo_close_path(cr);
	cairo_stroke(cr);
	cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
	cairo_move_to(cr, cx - 1 * k, cy - 3.5 * k); cairo_line_to(cr, cx + 6 * k, cy + 3.5 * k);
	cairo_move_to(cr, cx + 6 * k, cy - 3.5 * k); cairo_line_to(cr, cx - 1 * k, cy + 3.5 * k);
	cairo_stroke(cr);
}

static int u8count(const char *s) { int n = 0; for (; *s; s++) if (((unsigned char)*s & 0xc0) != 0x80 && *s != 1 && *s != 2) n++; return n; }

static void draw(void)
{
	Paint p;
	cairo_t *cr = wl ? pmwl_begin(wl, &W, &H) : pm_paint_begin(&p, win, W, H);
	pm_rgb(cr, col_bg);
	cairo_paint(cr);

	/* 上方：模式切換＋紀錄 */
	const char *modes[2] = { _("基本"), _("工程") };
	pm_font(cr, 12.5, 0);
	double sx = PAD, segw = 0;
	for (int i = 0; i < 2; i++) segw = MAX(segw, pm_textw(cr, modes[i]) + 24);
	pm_rrect(cr, sx, 8, segw * 2, 24, 7, 7);
	pm_rgb(cr, col_func);
	cairo_fill(cr);
	for (int i = 0; i < 2; i++) {
		double x = sx + i * segw;
		seg_x[i] = (int)x;
		if (i == sci) {
			pm_rrect(cr, x + 2, 10, segw - 4, 20, 5.5, 5.5);
			pm_rgb(cr, col_num);
			cairo_fill(cr);
		} else if (hover_top == i) {
			pm_rrect(cr, x + 2, 10, segw - 4, 20, 5.5, 5.5);
			pm_rgba(cr, col_text, 0.06);
			cairo_fill(cr);
		}
		pm_rgb(cr, i == sci ? col_text : col_dim);
		pm_text(cr, x + (segw - pm_textw(cr, modes[i])) / 2, 20, modes[i]);
	}
	seg_x[2] = (int)(sx + 2 * segw);
	hist_btn_x = W - PAD - 30;
	if (show_hist || hover_top == 2) {
		pm_rrect(cr, hist_btn_x, 6, 30, 28, 7, 7);
		pm_rgba(cr, show_hist ? T->sel : col_text, show_hist ? 0.18 : 0.07);
		cairo_fill(cr);
	}
	pm_rgb(cr, show_hist ? T->sel : col_dim);
	draw_clock_icon(cr, hist_btn_x + 15, 20);
	if (sci) {
		pm_font(cr, 11, 1);
		pm_rgb(cr, col_dim);
		const char *u = deg ? _("角度") : _("弧度");
		pm_text(cr, hist_btn_x - 10 - pm_textw(cr, u), 20, u);
	}

	/* 顯示區：上面一行小字、下面一行大字 */
	double right = W - PAD - 6, maxw = W - 2 * PAD - 12;
	char small_line[1200] = "", big_line[1200] = "", pe[1200];
	unsigned small_col = col_dim;
	if (done) {
		pretty_expr(last_expr, pe, sizeof pe);
		snprintf(small_line, sizeof small_line, "%s =", pe);
		snprintf(big_line, sizeof big_line, "%s", res_pretty);
	} else {
		pretty_expr(ex, big_line, sizeof big_line);
		if (!big_line[0]) strcpy(big_line, "0");
		if (last_err) {
			snprintf(small_line, sizeof small_line, "%s", err_text(last_err));
			small_col = 0xff453a;
		} else if (ex[0]) {
			int err;
			long double v = evaluate(ex, deg, &err);
			char r[160];
			if (!err) {
				fmt_num(v, r, sizeof r, 1);
				/* 算式本身就是那個數字時不重複顯示 */
				if (strcmp(r, big_line)) snprintf(small_line, sizeof small_line, "= %s", r);
			} else if (err == E_DIV0 || err == E_DOMAIN || err == E_RANGE) {
				snprintf(small_line, sizeof small_line, "%s", err_text(err));
			}
		}
	}
	if (toast_until > pm_now_ms()) { snprintf(small_line, sizeof small_line, "%s", toast); small_col = T->sel; }
	pm_rgb(cr, small_col);
	right_text(cr, small_line, right, TOP_H + 26, maxw, 15, 0);
	double fs = fit_size(cr, big_line, maxw, done ? 46 : 42, 22, 0);
	pm_rgb(cr, col_text);
	right_text(cr, big_line, right, TOP_H + 74, maxw, fs, 0);

	/* 按鍵 */
	double x0, y0, bw, bh;
	grid(&x0, &y0, &bw, &bh);
	int nc = ncols();
	long now = pm_now_ms();
	for (int r = 0; r < 5; r++)
		for (int c = 0; c < nc; c++) {
			const Btn *b = btn_at(r, c);
			double x = x0 + c * (bw + GAP), y = y0 + r * (bh + GAP);
			unsigned bg = b->kind == K_NUM ? col_num : b->kind == K_FUNC ? col_func : T->sel;
			unsigned fg = b->kind == K_OP || b->kind == K_EQ ? 0xffffff : col_text;
			int pressed = (r == down_r && c == down_c && r == hover_r && c == hover_c) || (r == flash_r && c == flash_c && now < flash_until);
			pm_rrect(cr, x, y, bw, bh, 10, 10);
			pm_rgb(cr, bg);
			cairo_fill(cr);
			if (b->kind == K_NUM && !pm_dark) {   /* 白色按鍵加一點邊，才看得出範圍 */
				pm_rrect(cr, x + 0.5, y + 0.5, bw - 1, bh - 1, 10, 10);
				pm_rgba(cr, 0x000000, 0.08);
				cairo_set_line_width(cr, 1);
				cairo_stroke(cr);
			}
			if (pressed || (r == hover_r && c == hover_c && !show_hist)) {
				pm_rrect(cr, x, y, bw, bh, 10, 10);
				if (b->kind == K_OP || b->kind == K_EQ) pm_rgba(cr, pressed ? 0x000000 : 0xffffff, pressed ? 0.2 : 0.12);
				else pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, pressed ? 0.16 : 0.05);
				cairo_fill(cr);
			}
			const char *label = b->act == A_DEG ? (deg ? "DEG" : "RAD") : b->act == A_CLEAR && ex[0] && !done ? "C" : b->label;
			double ls = b->kind == K_FUNC && u8count(label) >= 2 ? MIN(18.0, bh * 0.3) : MIN(24.0, bh * 0.42);
			if (b->kind == K_OP || b->kind == K_EQ) ls = MIN(28.0, bh * 0.48);
			pm_rgb(cr, fg);
			if (b->act == A_BACK) draw_backspace(cr, x + bw / 2, y + bh / 2, MIN(1.2, bh / 50));
			else rich(cr, label, x + (bw - rich_w(cr, label, ls, 0)) / 2, y + bh / 2, ls, 0, 1);
		}

	/* 紀錄（蓋在按鍵上面） */
	if (show_hist) {
		double hy = TOP_H, hh = H - TOP_H;
		pm_rgba(cr, col_bg, 0.97);
		cairo_rectangle(cr, 0, hy, W, hh);
		cairo_fill(cr);
		pm_rgb(cr, col_line);
		cairo_rectangle(cr, 0, hy, W, 1);
		cairo_fill(cr);
		double rowh = 58, listh = hh - 52;
		int vis = (int)(listh / rowh);
		hist_scroll = CLAMP(hist_scroll, 0, MAX(0, nhist - vis));
		if (!nhist) {
			pm_font(cr, 14, 0);
			pm_rgb(cr, col_dim);
			const char *m = _("還沒有紀錄");
			pm_text(cr, (W - pm_textw(cr, m)) / 2, hy + listh / 2, m);
		}
		cairo_save(cr);
		cairo_rectangle(cr, 0, hy + 1, W, listh);
		cairo_clip(cr);
		for (int i = 0; i < vis + 1 && i + hist_scroll < nhist; i++) {
			int k = nhist - 1 - (i + hist_scroll);   /* 最新的在上面 */
			double y = hy + 6 + i * rowh;
			if (hover_hist == k) {
				pm_rrect(cr, PAD - 4, y, W - 2 * PAD + 8, rowh - 4, 8, 8);
				pm_rgba(cr, pm_dark ? 0xffffff : 0x000000, 0.06);
				cairo_fill(cr);
			}
			char pe2[1200], pr[160];
			pretty_expr(hist[k].expr, pe2, sizeof pe2);
			int err;
			long double v = evaluate(hist[k].res, 1, &err);
			if (err) snprintf(pr, sizeof pr, "%s", hist[k].res); else fmt_num(v, pr, sizeof pr, 1);
			pm_rgb(cr, col_dim);
			char t[1300];
			snprintf(t, sizeof t, "%s =", pe2);
			right_text(cr, t, W - PAD - 4, y + 16, W - 2 * PAD - 8, 13, 0);
			pm_rgb(cr, col_text);
			right_text(cr, pr, W - PAD - 4, y + 38, W - 2 * PAD - 8, 20, 0);
		}
		cairo_restore(cr);
		if (nhist) {
			pm_font(cr, 13, 0);
			const char *c = _("清除紀錄");
			double tw = pm_textw(cr, c), bx = (W - tw - 28) / 2, by = H - 42;
			pm_rrect(cr, bx, by, tw + 28, 30, 8, 8);
			pm_rgb(cr, col_func);
			cairo_fill(cr);
			pm_rgb(cr, 0xff453a);
			pm_text(cr, bx + 14, by + 15, c);
		}
	}
	if (wl) { pmwl_end(wl, cr); return; }
	pm_paint_end(&p, cr, 0, 0);
	XFlush(dpy);
}

static void set_title(void)
{
	const char *t = _("計算機");
	if (wl) { pmwl_set_title(wl, t); return; }
	XStoreName(dpy, win, t);
	XChangeProperty(dpy, win, a_netname, a_utf8, 8, PropModeReplace, (const unsigned char *)t, (int)strlen(t));
}

/* 切換基本／工程：視窗跟著變寬變窄，每個按鍵維持一樣大 */
static void set_mode(int s)
{
	if (s == sci) return;
	double bw = (W - 2 * PAD - (ncols() - 1) * GAP) / (double)ncols();
	sci = s;
	int nw = (int)(2 * PAD + ncols() * bw + (ncols() - 1) * GAP);
	W = nw;
	if (wl) pmwl_resize(wl, W, H); else XResizeWindow(dpy, win, (unsigned)W, (unsigned)H);
	pm_conf_set_int("calc.scientific", sci);
}

static void hit_button(int x, int y, int *r, int *c)
{
	double x0, y0, bw, bh;
	grid(&x0, &y0, &bw, &bh);
	*r = *c = -1;
	if (y < y0 || x < x0) return;
	int cc = (int)((x - x0) / (bw + GAP)), rr = (int)((y - y0) / (bh + GAP));
	if (cc >= ncols() || rr >= 5) return;
	if (x - x0 - cc * (bw + GAP) > bw || y - y0 - rr * (bh + GAP) > bh) return;
	*r = rr; *c = cc;
}

static int hist_at(int y)
{
	double hy = TOP_H, rowh = 58, listh = H - TOP_H - 52;
	if (y < hy + 6 || y > hy + listh) return -1;
	int i = (int)((y - hy - 6) / rowh) + hist_scroll;
	return i < nhist ? nhist - 1 - i : -1;
}

static void show_toast(const char *m)
{
	snprintf(toast, sizeof toast, "%s", m);
	toast_until = pm_now_ms() + 1400;
}

static void copy_result(void)
{
	char r[160] = "";
	if (done) snprintf(r, sizeof r, "%s", res_plain);
	else if (ex[0]) {
		int err;
		long double v = evaluate(ex, deg, &err);
		if (!err) fmt_num(v, r, sizeof r, 0);
	}
	if (!r[0]) return;
	free(clipbuf);
	clipbuf = strdup(r);
	if (wl) pmwl_clip_set(clipbuf); else XSetSelectionOwner(dpy, a_clipboard, win, CurrentTime);
	show_toast(_("已拷貝結果"));
}

static void on_selrequest(XSelectionRequestEvent *e)
{
	XSelectionEvent r = { .type = SelectionNotify, .display = e->display, .requestor = e->requestor,
	                      .selection = e->selection, .target = e->target, .property = None, .time = e->time };
	const char *data = clipbuf ? clipbuf : "";
	if (e->target == a_targets) {
		Atom ts[] = { a_targets, a_utf8, XA_STRING };
		XChangeProperty(dpy, e->requestor, e->property, XA_ATOM, 32, PropModeReplace, (unsigned char *)ts, 3);
		r.property = e->property;
	} else if (e->target == a_utf8 || e->target == XA_STRING) {
		XChangeProperty(dpy, e->requestor, e->property, e->target, 8, PropModeReplace, (const unsigned char *)data, (int)strlen(data));
		r.property = e->property;
	}
	XSendEvent(dpy, e->requestor, False, 0, (XEvent *)&r);
}

/* 貼上：把 × ÷ − 換回來，千分位、空白、貨幣符號拿掉 */
static void paste_text(const char *s, size_t n)
{
	char out[sizeof ex];
	size_t k = 0;
	for (size_t i = 0; i < n && k < sizeof out - 8; ) {
		unsigned char c = (unsigned char)s[i];
		static const struct { const char *u, *a; } map[] = {
			{ "×", "*" }, { "÷", "/" }, { "−", "-" }, { "π", "pi" }, { "√", "sqrt" }, { "∛", "cbrt" },
			{ "（", "(" }, { "）", ")" }, { "＋", "+" }, { "－", "-" }, { "＊", "*" }, { "／", "/" },
		};
		int hit = 0;
		for (unsigned j = 0; j < LEN(map) && !hit; j++) {
			size_t l = strlen(map[j].u);
			if (i + l <= n && !memcmp(s + i, map[j].u, l)) { size_t al = strlen(map[j].a); memcpy(out + k, map[j].a, al); k += al; i += l; hit = 1; }
		}
		if (hit) continue;
		if (c == 'x' || c == 'X') out[k++] = '*';
		else if (c && (isdigit(c) || strchr(".+-*/^()%!E", c) || isalpha(c))) out[k++] = (char)(isalpha(c) && c != 'E' ? tolower(c) : c);
		i++;
	}
	out[k] = 0;
	if (!k) return;
	if (done) continue_from_result(strchr("+-*/^%!", out[0]) != NULL);
	last_err = 0;
	ex_append(out);
}

static void on_selnotify(XSelectionEvent *e)
{
	if (e->property == None) return;
	Atom type;
	int fmt;
	unsigned long n, extra;
	unsigned char *d = NULL;
	if (XGetWindowProperty(dpy, win, a_paste, 0, 4096, True, AnyPropertyType, &type, &fmt, &n, &extra, &d) == Success && d) {
		paste_text((const char *)d, n);
		XFree(d);
	}
}

static void flash(KeySym k)
{
	for (int r = 0; r < 5; r++)
		for (int c = 0; c < ncols(); c++)
			if (btn_at(r, c)->key == k) { flash_r = r; flash_c = c; flash_until = pm_now_ms() + 120; return; }
}

static void keypress(XKeyEvent *e)
{
	char buf[32];
	KeySym ks = NoSymbol;
	KeySym k0;
	int len = pmwl_xkey(e, buf, sizeof buf - 1, &ks, &k0);
	if (len < 0) { len = XLookupString(e, buf, sizeof buf - 1, &ks, NULL); k0 = XLookupKeysym(e, 0); }
	if (len < 0) len = 0;
	buf[len] = 0;
	int ctrl = !!(e->state & (ControlMask | Mod4Mask));
	if (ctrl) {
		switch (k0) {
		case XK_c: copy_result(); return;
		case XK_v:
			if (wl) { char *t = pmwl_clip_get(); if (t) { paste_text(t, strlen(t)); free(t); } }
			else XConvertSelection(dpy, a_clipboard, a_utf8, a_paste, win, CurrentTime);
			return;
		case XK_h: show_hist = !show_hist; hist_scroll = 0; return;
		case XK_1: set_mode(0); return;
		case XK_2: set_mode(1); return;
		case XK_w: case XK_q: exit(0);
		}
		return;
	}
	if (show_hist && ks == XK_Escape) { show_hist = 0; return; }
	switch (ks) {
	case XK_Return: case XK_KP_Enter: case XK_equal: case XK_KP_Equal: flash(XK_Return); equals(); return;
	case XK_BackSpace: flash(XK_BackSpace); backspace(); return;
	case XK_Escape: case XK_Delete: flash(XK_Escape); clear_all(); return;
	case XK_KP_Add: flash(XK_plus); insert("+"); return;
	case XK_KP_Subtract: flash(XK_minus); insert("-"); return;
	case XK_KP_Multiply: flash(XK_asterisk); insert("*"); return;
	case XK_KP_Divide: flash(XK_slash); insert("/"); return;
	case XK_KP_Decimal: case XK_KP_Separator: case XK_comma: flash(XK_period); insert("."); return;
	}
	if (ks >= XK_KP_0 && ks <= XK_KP_9) { char d[2] = { (char)('0' + ks - XK_KP_0), 0 }; flash(XK_0 + (ks - XK_KP_0)); insert(d); return; }
	if (len != 1) return;
	char c = buf[0];
	if (isdigit((unsigned char)c) || strchr(".+-*/^()%!", c)) {
		char s[2] = { c, 0 };
		flash(ks);
		insert(s);
	} else if (c == 'x' || c == 'X') { flash(XK_asterisk); insert("*"); }
	else if (isalpha((unsigned char)c)) {
		/* 直接打函數名稱：sin、sqrt、pi… */
		char s[2] = { (char)tolower((unsigned char)c), 0 };
		continue_from_result(0);
		last_err = 0;
		ex_append(s);
	}
}

static void bpress(XButtonEvent *e)
{
	if (e->button == 4 || e->button == 5) {
		if (show_hist) hist_scroll += e->button == 4 ? -1 : 1;
		return;
	}
	if (e->button != Button1) return;
	if (e->y < TOP_H) {
		if (e->x >= seg_x[0] && e->x < seg_x[2] && e->y >= 6 && e->y < 34) set_mode(e->x >= seg_x[1]);
		else if (e->x >= hist_btn_x && e->x < hist_btn_x + 30) { show_hist = !show_hist; hist_scroll = 0; }
		return;
	}
	if (show_hist) {
		if (nhist && e->y >= H - 42 && e->y < H - 12) {
			nhist = 0;
			hist_save();
			show_hist = 0;
			return;
		}
		int k = hist_at(e->y);
		if (k >= 0) {
			/* 點一筆紀錄：把結果接在算式後面（或取代剛算完的結果） */
			if (done || !ex[0]) { done = 0; snprintf(ex, sizeof ex, "%s", hist[k].res); }
			else if (is_binop(ex[strlen(ex) - 1]) || ex[strlen(ex) - 1] == '(') ex_append(hist[k].res);
			else snprintf(ex, sizeof ex, "%s", hist[k].res);
			last_err = 0;
			show_hist = 0;
		}
		return;
	}
	hit_button(e->x, e->y, &down_r, &down_c);
	hover_r = down_r; hover_c = down_c;
}

static void brelease(XButtonEvent *e)
{
	if (e->button != Button1) return;
	int r, c;
	hit_button(e->x, e->y, &r, &c);
	if (r >= 0 && r == down_r && c == down_c && !show_hist) press(btn_at(r, c));
	down_r = down_c = -1;
}

static void motion(int x, int y)
{
	int r = -1, c = -1;
	if (!show_hist) hit_button(x, y, &r, &c);
	hover_r = r; hover_c = c;
	hover_hist = show_hist ? hist_at(y) : -1;
	hover_top = y < TOP_H ? (x >= seg_x[0] && x < seg_x[1] ? 0 : x >= seg_x[1] && x < seg_x[2] ? 1 : x >= hist_btn_x && x < hist_btn_x + 30 ? 2 : -1) : -1;
}

static cairo_surface_t *icon(int size)
{
	cairo_surface_t *s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, size, size);
	cairo_t *cr = cairo_create(s);
	cairo_scale(cr, size / 128.0, size / 128.0);
	/* 深灰色機身、上面一條顯示幕、下面 4×4 的按鍵（右邊一排是藍色） */
	cairo_pattern_t *g = cairo_pattern_create_linear(0, 8, 0, 120);
	cairo_pattern_add_color_stop_rgb(g, 0, 0.30, 0.31, 0.34);
	cairo_pattern_add_color_stop_rgb(g, 1, 0.17, 0.17, 0.19);
	pm_rrect(cr, 18, 8, 92, 112, 16, 16);
	cairo_set_source(cr, g);
	cairo_fill(cr);
	cairo_pattern_destroy(g);
	pm_rrect(cr, 28, 18, 72, 26, 6, 6);
	cairo_set_source_rgb(cr, 0.80, 0.90, 0.82);
	cairo_fill(cr);
	cairo_set_source_rgb(cr, 0.20, 0.24, 0.22);
	cairo_select_font_face(cr, "sans-serif", CAIRO_FONT_SLANT_NORMAL, CAIRO_FONT_WEIGHT_BOLD);
	cairo_set_font_size(cr, 19);
	cairo_text_extents_t te;
	cairo_text_extents(cr, "123", &te);
	cairo_move_to(cr, 94 - te.x_advance, 38);
	cairo_show_text(cr, "123");
	for (int r = 0; r < 4; r++)
		for (int c = 0; c < 4; c++) {
			double x = 28 + c * 18.5, y = 52 + r * 16.5;
			pm_rrect(cr, x, y, 15, 13, 3.5, 3.5);
			if (c == 3) cairo_set_source_rgb(cr, 0.04, 0.52, 1.0);
			else if (r == 0) cairo_set_source_rgb(cr, 0.62, 0.63, 0.66);
			else cairo_set_source_rgb(cr, 0.88, 0.88, 0.90);
			cairo_fill(cr);
		}
	cairo_destroy(cr);
	return s;
}

/* 一個事件（X 的，或 Wayland 轉出來的）：兩個後端共用 */
static void handle_event(XEvent *evp, int *dirty)
{
	XEvent ev = *evp;
	switch (ev.type) {
	case Expose: if (!ev.xexpose.count) *dirty = 1; break;
	case ConfigureNotify:
		if (ev.xconfigure.width != W || ev.xconfigure.height != H) { W = ev.xconfigure.width; H = ev.xconfigure.height; *dirty = 1; }
		break;
	case KeyPress: keypress(&ev.xkey); *dirty = 1; break;
	case ButtonPress: bpress(&ev.xbutton); *dirty = 1; break;
	case ButtonRelease: brelease(&ev.xbutton); *dirty = 1; break;
	case MotionNotify: {
		int or = hover_r, oc = hover_c, oh = hover_hist, ot = hover_top;
		motion(ev.xmotion.x, ev.xmotion.y);
		if (or != hover_r || oc != hover_c || oh != hover_hist || ot != hover_top) *dirty = 1;
		break;
	}
	case LeaveNotify: hover_r = hover_c = hover_hist = hover_top = -1; *dirty = 1; break;
	case SelectionRequest: on_selrequest(&ev.xselectionrequest); break;
	case SelectionNotify: on_selnotify(&ev.xselection); *dirty = 1; break;
	case ClientMessage: if ((Atom)ev.xclient.data.l[0] == a_delete) exit(0); break;
	case MappingNotify: XRefreshKeyboardMapping(&ev.xmapping); break;
	}
}

int main(int argc, char *argv[])
{
	if (argc > 2 && !strcmp(argv[1], "--icon")) return pm_ui_write_icon(icon, argv[2]);
	if (argc > 1 && (!strcmp(argv[1], "--help") || !strcmp(argv[1], "-h"))) {
		printf("%s: pomelo-calc [--scientific]\n", _("用法"));
		return 0;
	}
	if (argc > 1 && (!strcmp(argv[1], "--eval"))) {   /* 測試用：pomelo-calc --eval 算式 [rad] */
		int err;
		long double v = evaluate(argc > 2 ? argv[2] : "", !(argc > 3 && !strcmp(argv[3], "rad")), &err);
		char o[160];
		fmt_num(v, o, sizeof o, 1);
		printf("%s\n", err ? err_text(err) : o);
		return err ? 1 : 0;
	}
	setlocale(LC_ALL, "");
	setlocale(LC_NUMERIC, "C");   /* 小數點固定用「.」 */
	/* Wayland 工作階段（POMELO_BACKEND=x11 可強制走 X）：原生視窗，不開 X 連線 */
	int native = pmwl_connect();
	if (native) pm_ui_native = 1;
	else if (!(dpy = XOpenDisplay(NULL))) { fprintf(stderr, "pomelo-calc: %s\n", _("無法開啟 X display")); return 1; }
	pm_conf_load();
	pm_init(pm_conf_get("appearance.font", "Noto Sans CJK TC"), pm_conf_num("appearance.font_size", 13),
	        pm_conf_int("appearance.dark", 0), pm_conf_get("appearance.icon_theme", "Yaru"));
	unsigned accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
	pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
	colors();
	sci = pm_conf_int("calc.scientific", 0) || (argc > 1 && !strcmp(argv[1], "--scientific"));
	deg = pm_conf_int("calc.degrees", 1);
	if (sci) W = 620;
	hist_load();

	if (native) {
		a_delete = PMWL_XCLOSE;
		wl = pmwl_window(_("計算機"), "pomelo-calc", W, H, 260, 400, NULL);
		if (!wl) { fprintf(stderr, "pomelo-calc: %s\n", _("無法開啟 Wayland 視窗")); return 1; }
		win = PMWL_XID(wl);
		pmwl_want(wl, 0);
		draw();
		goto loop;
	}
	a_delete = XInternAtom(dpy, "WM_DELETE_WINDOW", False);
	a_utf8 = XInternAtom(dpy, "UTF8_STRING", False);
	a_targets = XInternAtom(dpy, "TARGETS", False);
	a_clipboard = XInternAtom(dpy, "CLIPBOARD", False);
	a_paste = XInternAtom(dpy, "POMELO_CALC_PASTE", False);
	a_netname = XInternAtom(dpy, "_NET_WM_NAME", False);
	XSetWindowAttributes wa = { .background_pixel = col_bg, .bit_gravity = NorthWestGravity, .backing_store = WhenMapped,
	                            .event_mask = ExposureMask | KeyPressMask | ButtonPressMask | ButtonReleaseMask |
	                                          PointerMotionMask | LeaveWindowMask | StructureNotifyMask };
	win = XCreateWindow(dpy, pm_root, 0, 0, W, H, 0, CopyFromParent, InputOutput, CopyFromParent, CWBackPixel | CWBitGravity | CWBackingStore | CWEventMask, &wa);
	XClassHint ch = { "pomelo-calc", "Pomelo-calc" };
	XSizeHints *sz = XAllocSizeHints();
	sz->flags = PMinSize;
	sz->min_width = 260; sz->min_height = 400;
	XWMHints wm = { .flags = InputHint, .input = True };
	XSetWMProperties(dpy, win, NULL, NULL, NULL, 0, sz, &wm, &ch);
	XFree(sz);
	XSetWMProtocols(dpy, win, &a_delete, 1);
	long pid = getpid();
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_PID", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)&pid, 1);
	cairo_surface_t *is = icon(64);
	unsigned long *d = malloc((2 + 64 * 64) * sizeof(unsigned long));
	d[0] = 64; d[1] = 64;
	unsigned *px = (unsigned *)cairo_image_surface_get_data(is);
	for (int i = 0; i < 64 * 64; i++) d[2 + i] = px[i];
	XChangeProperty(dpy, win, XInternAtom(dpy, "_NET_WM_ICON", False), XA_CARDINAL, 32, PropModeReplace, (unsigned char *)d, 2 + 64 * 64);
	free(d);
	cairo_surface_destroy(is);
	set_title();
	pm_conf_watch(dpy);
	XMapWindow(dpy, win);

loop:;
	int xfd = dpy ? ConnectionNumber(dpy) : -1;
	for (;;) {
		int dirty = 0;
		if (wl) {
			/* 事件處理跟 X 版共用（pmwl_to_xevent 轉成 XEvent）；等的時間：按鍵閃一下、「已拷貝」提示到期 */
			long now = pm_now_ms(), wake = 0;
			if (flash_until > now) wake = flash_until;
			if (toast_until > now && (!wake || toast_until < wake)) wake = toast_until;
			PmwEvent pe;
			int got = pmwl_next(&pe, wake ? wake - now + 5 : -1);
			if (!got) { draw(); continue; }
			do {
				if (pe.type == PMW_CONF) {
					accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
					pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
					colors();
					dirty = 1;
					continue;
				}
				XEvent ev;
				if (pmwl_to_xevent(&pe, &ev)) handle_event(&ev, &dirty);
			} while (pmwl_next(&pe, 0));
			if (dirty) draw();
			continue;
		}
		while (XPending(dpy)) {
			XEvent ev;
			XNextEvent(dpy, &ev);
			if (ev.type == PropertyNotify && pm_conf_changed(dpy, &ev)) {
				accent = (unsigned)strtoul(pm_conf_get("appearance.accent", "#0a84ff") + 1, NULL, 16);
				pm_set_theme(pm_conf_int("appearance.dark", 0), accent);
				colors();
				XSetWindowBackground(dpy, win, col_bg);
				dirty = 1;
			} else handle_event(&ev, &dirty);
		}
		if (dirty) draw();
		/* 按鍵閃一下、「已拷貝」提示：時間到再畫一次 */
		long now = pm_now_ms(), wake = 0;
		if (flash_until > now) wake = flash_until;
		if (toast_until > now && (!wake || toast_until < wake)) wake = toast_until;
		fd_set fds;
		FD_ZERO(&fds);
		FD_SET(xfd, &fds);
		struct timeval tv = { 0, 0 };
		if (wake) { long ms = wake - now + 5; tv.tv_sec = ms / 1000; tv.tv_usec = (ms % 1000) * 1000; }
		if (select(xfd + 1, &fds, NULL, NULL, wake ? &tv : NULL) == 0) draw();
	}
}
