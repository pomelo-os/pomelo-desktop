/* formula_funcs.inc — 擴充函式（由 formula.c 在 FUNCS 表之前 #include；用到 formula.c 裡的 static 輔助函式）。
 * 分類：數學與統計、條件統計、文字、邏輯與資訊、查找、日期。 */

#define NEED(k) do { if (n < (k)) return eerr("#VALUE!"); } while (0)
#define NUM(var, i) int e_##var = 0; char *ec_##var = NULL; double var = to_num(wb, &a[i], &e_##var, &ec_##var); \
	if (e_##var) { EVal r_##var = eerr(ec_##var); free(ec_##var); return r_##var; }
#define NUMD(var, i, def) int e_##var = 0; char *ec_##var = NULL; double var = (def); \
	if (n > (i)) { var = to_num(wb, &a[i], &e_##var, &ec_##var); if (e_##var) { EVal r_##var = eerr(ec_##var); free(ec_##var); return r_##var; } }

static EVal evcopy(Workbook *wb, const EVal *v)
{
	if (v->kind == VK_RANGE) return range_to_scalar(wb, v);
	EVal o = *v; o.str = v->str ? strdup(v->str) : NULL; return o;
}
static EVal estr_own(char *s) { EVal v = { VK_STR, 0, s, 0, 0, 0, 0, 0 }; return v; }

static void rng_norm(const EVal *r, int *r1, int *r2, int *c1, int *c2)
{
	*r1 = r->r1 < r->r2 ? r->r1 : r->r2; *r2 = r->r1 < r->r2 ? r->r2 : r->r1;
	*c1 = r->c1 < r->c2 ? r->c1 : r->c2; *c2 = r->c1 < r->c2 ? r->c2 : r->c1;
}
#define IMIN(x, y) ((x) < (y) ? (x) : (y))

/* ---- 數字收集 ---- */

typedef struct { double *v; int n, cap; } NumVec;
static void nv_add(NumVec *nv, double x)
{
	if (nv->n >= nv->cap) { nv->cap = nv->cap ? nv->cap * 2 : 64; nv->v = realloc(nv->v, (size_t)nv->cap * sizeof(double)); }
	nv->v[nv->n++] = x;
}
static void nv_cb(Workbook *wb, Cell *c, void *ctx)
{
	(void)wb;
	if (c && c->type == CELL_NUMBER) nv_add(ctx, c->num);
}
static void collect(Workbook *wb, EVal *a, int n, NumVec *nv)
{
	for (int i = 0; i < n; i++) {
		if (a[i].kind == VK_RANGE) range_foreach(wb, &a[i], nv_cb, nv);
		else if (a[i].kind == VK_NUM || a[i].kind == VK_BOOL) nv_add(nv, a[i].num);
		else if (a[i].kind == VK_STR && a[i].str) { char *e; double d = strtod(a[i].str, &e); if (*a[i].str && !*e) nv_add(nv, d); }
	}
}
static int dcmp(const void *x, const void *y) { double a = *(const double *)x, b = *(const double *)y; return a < b ? -1 : a > b; }

static EVal f_product(Workbook *wb, EVal *a, int n) { NumVec v = { 0 }; collect(wb, a, n, &v); double p = 1; for (int i = 0; i < v.n; i++) p *= v.v[i]; int c = v.n; free(v.v); return enum_(c ? p : 0); }
static EVal f_sumsq(Workbook *wb, EVal *a, int n) { NumVec v = { 0 }; collect(wb, a, n, &v); double p = 0; for (int i = 0; i < v.n; i++) p += v.v[i] * v.v[i]; free(v.v); return enum_(p); }
static EVal f_median(Workbook *wb, EVal *a, int n)
{
	NumVec v = { 0 }; collect(wb, a, n, &v);
	if (!v.n) { free(v.v); return eerr("#NUM!"); }
	qsort(v.v, (size_t)v.n, sizeof(double), dcmp);
	double m = v.n % 2 ? v.v[v.n / 2] : (v.v[v.n / 2 - 1] + v.v[v.n / 2]) / 2;
	free(v.v); return enum_(m);
}
static EVal f_mode(Workbook *wb, EVal *a, int n)
{
	NumVec v = { 0 }; collect(wb, a, n, &v);
	double best = 0; int bc = 1;
	for (int i = 0; i < v.n; i++) { int c = 0; for (int j = 0; j < v.n; j++) if (v.v[j] == v.v[i]) c++; if (c > bc) { bc = c; best = v.v[i]; } }
	free(v.v);
	return bc > 1 ? enum_(best) : eerr("#N/A");
}
static EVal var_common(Workbook *wb, EVal *a, int n, int sample, int root)
{
	NumVec v = { 0 }; collect(wb, a, n, &v);
	int d = v.n - (sample ? 1 : 0);
	if (d <= 0) { free(v.v); return eerr("#DIV/0!"); }
	double m = 0; for (int i = 0; i < v.n; i++) m += v.v[i]; m /= v.n;
	double s = 0; for (int i = 0; i < v.n; i++) s += (v.v[i] - m) * (v.v[i] - m);
	free(v.v);
	s /= d; return enum_(root ? sqrt(s) : s);
}
static EVal f_stdev(Workbook *wb, EVal *a, int n) { return var_common(wb, a, n, 1, 1); }
static EVal f_stdevp(Workbook *wb, EVal *a, int n) { return var_common(wb, a, n, 0, 1); }
static EVal f_var(Workbook *wb, EVal *a, int n) { return var_common(wb, a, n, 1, 0); }
static EVal f_varp(Workbook *wb, EVal *a, int n) { return var_common(wb, a, n, 0, 0); }
static EVal large_small(Workbook *wb, EVal *a, int n, int large)
{
	NEED(2); NUM(k, 1);
	NumVec v = { 0 }; collect(wb, &a[0], 1, &v);
	int ki = (int)k;
	if (ki < 1 || ki > v.n) { free(v.v); return eerr("#NUM!"); }
	qsort(v.v, (size_t)v.n, sizeof(double), dcmp);
	double r = large ? v.v[v.n - ki] : v.v[ki - 1];
	free(v.v); return enum_(r);
}
static EVal f_large(Workbook *wb, EVal *a, int n) { return large_small(wb, a, n, 1); }
static EVal f_small(Workbook *wb, EVal *a, int n) { return large_small(wb, a, n, 0); }
static EVal f_percentile(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(k, 1);
	NumVec v = { 0 }; collect(wb, &a[0], 1, &v);
	if (!v.n || k < 0 || k > 1) { free(v.v); return eerr("#NUM!"); }
	qsort(v.v, (size_t)v.n, sizeof(double), dcmp);
	double pos = k * (v.n - 1); int lo = (int)floor(pos), hi = (int)ceil(pos);
	double r = v.v[lo] + (v.v[hi] - v.v[lo]) * (pos - lo);
	free(v.v); return enum_(r);
}
static EVal f_quartile(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(q, 1);
	EVal b[2] = { a[0], enum_(q / 4) };
	return f_percentile(wb, b, 2);
}
static EVal f_rank(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(x, 0); NUMD(order, 2, 0);
	NumVec v = { 0 }; collect(wb, &a[1], 1, &v);
	int rk = 1, found = 0;
	for (int i = 0; i < v.n; i++) { if (v.v[i] == x) found = 1; if (order ? v.v[i] < x : v.v[i] > x) rk++; }
	free(v.v); return found ? enum_(rk) : eerr("#N/A");
}
static EVal f_sumproduct(Workbook *wb, EVal *a, int n)
{
	NEED(1);
	for (int i = 0; i < n; i++) if (a[i].kind != VK_RANGE) return eerr("#VALUE!");
	int r1, r2, c1, c2; rng_norm(&a[0], &r1, &r2, &c1, &c2);
	double sum = 0;
	for (int r = r1; r <= r2; r++) for (int c = c1; c <= c2; c++) {
		double p = 1;
		for (int i = 0; i < n; i++) {
			Cell *cell = resolve_cell(wb, a[i].sheet, IMIN(a[i].r1, a[i].r2) + (r - r1), IMIN(a[i].c1, a[i].c2) + (c - c1));
			p *= (cell && cell->type == CELL_NUMBER) ? cell->num : 0;
		}
		sum += p;
	}
	return enum_(sum);
}

/* 單參數數學函式 */
#define MATH1(fname, expr) static EVal fname(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return enum_(expr); }
MATH1(f_sign, x > 0 ? 1 : x < 0 ? -1 : 0)
MATH1(f_exp, exp(x))
MATH1(f_sin, sin(x))
MATH1(f_cos, cos(x))
MATH1(f_tan, tan(x))
MATH1(f_atan, atan(x))
MATH1(f_degrees, x * 180.0 / M_PI)
MATH1(f_radians, x * M_PI / 180.0)
MATH1(f_even, (x >= 0 ? 1 : -1) * 2 * ceil(fabs(x) / 2))
MATH1(f_odd, (x >= 0 ? 1 : -1) * (2 * ceil((fabs(x) - 1) / 2) + 1))
static EVal f_asin(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return x < -1 || x > 1 ? eerr("#NUM!") : enum_(asin(x)); }
static EVal f_acos(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return x < -1 || x > 1 ? eerr("#NUM!") : enum_(acos(x)); }
static EVal f_ln(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return x <= 0 ? eerr("#NUM!") : enum_(log(x)); }
static EVal f_log10(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return x <= 0 ? eerr("#NUM!") : enum_(log10(x)); }
static EVal f_log(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); NUMD(b, 1, 10); if (x <= 0 || b <= 0 || b == 1) return eerr("#NUM!"); return enum_(log(x) / log(b)); }
static EVal f_pi(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return enum_(M_PI); }
static EVal f_fact(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); if (x < 0 || x > 170) return eerr("#NUM!"); double r = 1; for (int i = 2; i <= (int)x; i++) r *= i; return enum_(r); }
static double gcd_d(double x, double y) { x = fabs(x); y = fabs(y); while (y) { double t = fmod(x, y); x = y; y = t; } return x; }
static EVal f_gcd(Workbook *wb, EVal *a, int n) { NumVec v = { 0 }; collect(wb, a, n, &v); double g = 0; for (int i = 0; i < v.n; i++) g = gcd_d(g, floor(v.v[i])); free(v.v); return enum_(g); }
static EVal f_lcm(Workbook *wb, EVal *a, int n) { NumVec v = { 0 }; collect(wb, a, n, &v); double l = 1; for (int i = 0; i < v.n; i++) { double x = floor(fabs(v.v[i])); if (x == 0) { l = 0; break; } l = l / gcd_d(l, x) * x; } int c = v.n; free(v.v); return enum_(c ? l : 0); }
static EVal f_rand(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return enum_(rand() / ((double)RAND_MAX + 1)); }
static EVal f_randbetween(Workbook *wb, EVal *a, int n) { NEED(2); NUM(lo, 0); NUM(hi, 1); if (hi < lo) return eerr("#NUM!"); return enum_(floor(lo) + floor(rand() / ((double)RAND_MAX + 1) * (floor(hi) - floor(lo) + 1))); }
static EVal round_dir(Workbook *wb, EVal *a, int n, int dir)   /* dir: 1 無條件進位、-1 無條件捨去 */
{
	NEED(1); NUM(x, 0); NUMD(d, 1, 0);
	double m = pow(10, d), y = x * m;
	y = dir > 0 ? (y < 0 ? floor(y) : ceil(y)) : trunc(y);
	return enum_(y / m);
}
static EVal f_roundup(Workbook *wb, EVal *a, int n) { return round_dir(wb, a, n, 1); }
static EVal f_rounddown(Workbook *wb, EVal *a, int n) { return round_dir(wb, a, n, -1); }
static EVal f_ceiling(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); NUMD(s, 1, 1); if (s == 0) return enum_(0); return enum_(ceil(x / s) * s); }
static EVal f_floor(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); NUMD(s, 1, 1); if (s == 0) return eerr("#DIV/0!"); return enum_(floor(x / s) * s); }
static EVal f_quotient(Workbook *wb, EVal *a, int n) { NEED(2); NUM(x, 0); NUM(y, 1); if (y == 0) return eerr("#DIV/0!"); return enum_(trunc(x / y)); }

/* ---- 條件統計：SUMIFS／COUNTIFS／AVERAGEIF／AVERAGEIFS ---- */

#define MAXCRIT 8
/* 第 first 個參數起，每兩個一組（範圍、條件）。回傳組數，不合法回傳 -1 */
static int crit_setup(Workbook *wb, EVal *a, int n, int first, struct crit_ctx *cx)
{
	int np = (n - first) / 2;
	if (np < 1 || np > MAXCRIT || (n - first) % 2) return -1;
	for (int i = 0; i < np; i++) {
		if (a[first + 2 * i].kind != VK_RANGE) return -1;
		char *s = to_str(wb, &a[first + 2 * i + 1]);
		memset(&cx[i], 0, sizeof cx[i]);
		cx[i].wb = wb; strcpy(cx[i].op, "=");
		parse_criteria(s, &cx[i]);
		free(s);
	}
	return np;
}
static void crit_free(struct crit_ctx *cx, int np) { for (int i = 0; i < np; i++) free(cx[i].str); }

/* mode：0 = 加總（a[0] 是加總範圍）、1 = 計數、2 = 平均（a[0] 是平均範圍）；條件組從 first 開始 */
static EVal ifs_common(Workbook *wb, EVal *a, int n, int mode, int first)
{
	struct crit_ctx cx[MAXCRIT];
	int np = crit_setup(wb, a, n, first, cx);
	if (np < 0) return eerr("#VALUE!");
	int r1, r2, c1, c2; rng_norm(&a[first], &r1, &r2, &c1, &c2);
	double sum = 0; int cnt = 0;
	for (int r = r1; r <= r2; r++) for (int c = c1; c <= c2; c++) {
		int ok = 1;
		for (int i = 0; i < np && ok; i++) {
			EVal *g = &a[first + 2 * i];
			Cell *cell = resolve_cell(wb, g->sheet, IMIN(g->r1, g->r2) + (r - r1), IMIN(g->c1, g->c2) + (c - c1));
			ok = match_criteria(cell, &cx[i]);
		}
		if (!ok) continue;
		cnt++;
		if (mode != 1 && a[0].kind == VK_RANGE) {
			Cell *cell = resolve_cell(wb, a[0].sheet, IMIN(a[0].r1, a[0].r2) + (r - r1), IMIN(a[0].c1, a[0].c2) + (c - c1));
			if (cell && cell->type == CELL_NUMBER) sum += cell->num; else if (mode == 2) cnt--;
		}
	}
	crit_free(cx, np);
	if (mode == 1) return enum_(cnt);
	if (mode == 2) return cnt ? enum_(sum / cnt) : eerr("#DIV/0!");
	return enum_(sum);
}
static EVal f_sumifs(Workbook *wb, EVal *a, int n) { return n >= 3 ? ifs_common(wb, a, n, 0, 1) : eerr("#VALUE!"); }
static EVal f_countifs(Workbook *wb, EVal *a, int n) { return ifs_common(wb, a, n, 1, 0); }
static EVal f_averageifs(Workbook *wb, EVal *a, int n) { return n >= 3 ? ifs_common(wb, a, n, 2, 1) : eerr("#VALUE!"); }
static EVal f_averageif(Workbook *wb, EVal *a, int n)
{
	if (n < 2 || a[0].kind != VK_RANGE) return eerr("#VALUE!");
	EVal b[3] = { n >= 3 ? a[2] : a[0], a[0], a[1] };
	return ifs_common(wb, b, 3, 2, 1);
}
static EVal f_countblank(Workbook *wb, EVal *a, int n)
{
	NEED(1);
	if (a[0].kind != VK_RANGE) return enum_(0);
	int r1, r2, c1, c2; rng_norm(&a[0], &r1, &r2, &c1, &c2);
	int cnt = 0;
	for (int r = r1; r <= r2; r++) for (int c = c1; c <= c2; c++) {
		Cell *cell = resolve_cell(wb, a[0].sheet, r, c);
		if (!cell || cell->type == CELL_EMPTY || (cell->type == CELL_TEXT && (!cell->text || !cell->text[0]))) cnt++;
	}
	return enum_(cnt);
}

/* ---- 文字（以字元為單位，中文一個字算一個） ---- */

static size_t u8len(const char *s) { size_t n = 0; for (; *s; s++) if (((unsigned char)*s & 0xC0) != 0x80) n++; return n; }
/* 第 k 個字元（0 起算）的位置；超過就指到結尾 */
static const char *u8at(const char *s, size_t k)
{
	while (*s && k) { s++; while (((unsigned char)*s & 0xC0) == 0x80) s++; k--; }
	return s;
}
static char *u8sub(const char *s, size_t from, size_t cnt)
{
	const char *p = u8at(s, from), *q = u8at(p, cnt);
	char *o = malloc((size_t)(q - p) + 1); memcpy(o, p, (size_t)(q - p)); o[q - p] = 0; return o;
}

static EVal f_len2(Workbook *wb, EVal *a, int n) { NEED(1); char *s = to_str(wb, &a[0]); double l = (double)u8len(s); free(s); return enum_(l); }
static EVal f_left(Workbook *wb, EVal *a, int n) { NEED(1); NUMD(k, 1, 1); if (k < 0) return eerr("#VALUE!"); char *s = to_str(wb, &a[0]); char *o = u8sub(s, 0, (size_t)k); free(s); return estr_own(o); }
static EVal f_right(Workbook *wb, EVal *a, int n)
{
	NEED(1); NUMD(k, 1, 1); if (k < 0) return eerr("#VALUE!");
	char *s = to_str(wb, &a[0]); size_t l = u8len(s); size_t kk = (size_t)k > l ? l : (size_t)k;
	char *o = u8sub(s, l - kk, kk); free(s); return estr_own(o);
}
static EVal f_mid(Workbook *wb, EVal *a, int n)
{
	NEED(3); NUM(st, 1); NUM(k, 2); if (st < 1 || k < 0) return eerr("#VALUE!");
	char *s = to_str(wb, &a[0]); char *o = u8sub(s, (size_t)st - 1, (size_t)k); free(s); return estr_own(o);
}
static EVal find_common(Workbook *wb, EVal *a, int n, int nocase)
{
	NEED(2); NUMD(st, 2, 1); if (st < 1) return eerr("#VALUE!");
	char *needle = to_str(wb, &a[0]), *hay = to_str(wb, &a[1]);
	const char *from = u8at(hay, (size_t)st - 1);
	const char *hit = nocase ? strcasestr(from, needle) : strstr(from, needle);
	EVal r = hit ? enum_((double)u8len(hay) - (double)u8len(hit) + 1) : eerr("#VALUE!");
	free(needle); free(hay); return r;
}
static EVal f_find(Workbook *wb, EVal *a, int n) { return find_common(wb, a, n, 0); }
static EVal f_search(Workbook *wb, EVal *a, int n) { return find_common(wb, a, n, 1); }
static EVal f_substitute(Workbook *wb, EVal *a, int n)
{
	NEED(3);
	char *s = to_str(wb, &a[0]), *from = to_str(wb, &a[1]), *to = to_str(wb, &a[2]);
	int which = 0; if (n > 3) { int e = 0; char *ec = NULL; which = (int)to_num(wb, &a[3], &e, &ec); free(ec); }
	size_t fl = strlen(from), tl = strlen(to), sl = strlen(s);
	char *out = malloc(sl * (tl > fl && fl ? tl / fl + 1 : 1) + tl + 2); size_t o = 0; int seen = 0;
	for (const char *p = s; *p;) {
		if (fl && !strncmp(p, from, fl) && (++seen, !which || seen == which)) { memcpy(out + o, to, tl); o += tl; p += fl; }
		else out[o++] = *p++;
	}
	out[o] = 0; free(s); free(from); free(to); return estr_own(out);
}
static EVal f_replace(Workbook *wb, EVal *a, int n)
{
	NEED(4); NUM(st, 1); NUM(k, 2); if (st < 1 || k < 0) return eerr("#VALUE!");
	char *s = to_str(wb, &a[0]), *t = to_str(wb, &a[3]);
	const char *p = u8at(s, (size_t)st - 1), *q = u8at(p, (size_t)k);
	size_t cap = strlen(s) + strlen(t) + 1;
	char *out = malloc(cap);
	snprintf(out, cap, "%.*s%s%s", (int)(p - s), s, t, q);
	free(s); free(t); return estr_own(out);
}
static EVal f_rept(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(k, 1); if (k < 0 || k > 10000) return eerr("#VALUE!");
	char *s = to_str(wb, &a[0]); size_t l = strlen(s); char *o = malloc(l * (size_t)k + 1);
	for (int i = 0; i < (int)k; i++) memcpy(o + (size_t)i * l, s, l);
	o[l * (size_t)k] = 0; free(s); return estr_own(o);
}
static EVal f_proper(Workbook *wb, EVal *a, int n)
{
	NEED(1); char *s = to_str(wb, &a[0]); int start = 1;
	for (char *p = s; *p; p++) {
		if (isalpha((unsigned char)*p)) { *p = (char)(start ? toupper((unsigned char)*p) : tolower((unsigned char)*p)); start = 0; }
		else start = !((unsigned char)*p >= 0x80 || isdigit((unsigned char)*p));
	}
	return estr_own(s);
}
static EVal f_exact(Workbook *wb, EVal *a, int n) { NEED(2); char *x = to_str(wb, &a[0]), *y = to_str(wb, &a[1]); int eq = !strcmp(x, y); free(x); free(y); return ebool(eq); }
static EVal f_value(Workbook *wb, EVal *a, int n)
{
	NEED(1); char *s = to_str(wb, &a[0]); char *e; double d = strtod(s, &e);
	int ok = *s && !*e;
	if (!ok && *e == '%' && !e[1] && e != s) { d /= 100; ok = 1; }
	free(s); return ok ? enum_(d) : eerr("#VALUE!");
}
static EVal f_textjoin(Workbook *wb, EVal *a, int n)
{
	NEED(3);
	char *delim = to_str(wb, &a[0]); int skip = eval_truthy(wb, &a[1]);
	size_t cap = 256, len = 0; char *out = malloc(cap); out[0] = 0; int first = 1;
	for (int i = 2; i < n; i++) {
		int r1 = 0, r2 = 0, c1 = 0, c2 = 0, cells = 1;
		if (a[i].kind == VK_RANGE) { rng_norm(&a[i], &r1, &r2, &c1, &c2); cells = (r2 - r1 + 1) * (c2 - c1 + 1); }
		for (int k = 0; k < cells; k++) {
			char *s;
			if (a[i].kind == VK_RANGE) {
				int w = c2 - c1 + 1; Cell *cell = resolve_cell(wb, a[i].sheet, r1 + k / w, c1 + k % w);
				s = cell && cell->type != CELL_EMPTY ? cell_display_text(cell) : strdup("");
			} else s = to_str(wb, &a[i]);
			if (skip && !*s) { free(s); continue; }
			size_t need = len + strlen(delim) + strlen(s) + 1;
			if (need > cap) { cap = need * 2; out = realloc(out, cap); }
			if (!first) { strcpy(out + len, delim); len += strlen(delim); }
			strcpy(out + len, s); len += strlen(s); first = 0; free(s);
		}
	}
	free(delim); return estr_own(out);
}
static EVal f_concat(Workbook *wb, EVal *a, int n)
{
	EVal args[66]; int m = 0;
	args[m++] = estr(""); args[m++] = ebool(0);
	for (int i = 0; i < n && m < 66; i++) args[m++] = a[i];
	EVal r = f_textjoin(wb, args, m);
	free(args[0].str);
	return r;
}
static EVal f_char(Workbook *wb, EVal *a, int n)
{
	NEED(1); NUM(x, 0); if (x < 1 || x > 1114111) return eerr("#VALUE!");
	char b[8] = { 0 }; unsigned cp = (unsigned)x;
	if (cp < 0x80) b[0] = (char)cp;
	else if (cp < 0x800) { b[0] = (char)(0xC0 | cp >> 6); b[1] = (char)(0x80 | (cp & 63)); }
	else if (cp < 0x10000) { b[0] = (char)(0xE0 | cp >> 12); b[1] = (char)(0x80 | ((cp >> 6) & 63)); b[2] = (char)(0x80 | (cp & 63)); }
	else { b[0] = (char)(0xF0 | cp >> 18); b[1] = (char)(0x80 | ((cp >> 12) & 63)); b[2] = (char)(0x80 | ((cp >> 6) & 63)); b[3] = (char)(0x80 | (cp & 63)); }
	return estr(b);
}
static EVal f_code(Workbook *wb, EVal *a, int n)
{
	NEED(1); char *s = to_str(wb, &a[0]); const unsigned char *p = (const unsigned char *)s; unsigned cp = p[0];
	if (!cp) { free(s); return eerr("#VALUE!"); }
	if (cp >= 0xF0) cp = ((cp & 7) << 18) | ((p[1] & 63) << 12) | ((p[2] & 63) << 6) | (p[3] & 63);
	else if (cp >= 0xE0) cp = ((cp & 15) << 12) | ((p[1] & 63) << 6) | (p[2] & 63);
	else if (cp >= 0xC0) cp = ((cp & 31) << 6) | (p[1] & 63);
	free(s); return enum_(cp);
}

/* 日期序號：跟 Excel 相同（1970-01-01 = 25569） */
static void serial_to_ymd(double serial, int *y, int *m, int *d)
{
	long z = (long)floor(serial) - 25569 + 719468;
	long era = (z >= 0 ? z : z - 146096) / 146097, doe = z - era * 146097;
	long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365, yy = yoe + era * 400;
	long doy = doe - (365 * yoe + yoe / 4 - yoe / 100), mp = (5 * doy + 2) / 153;
	*d = (int)(doy - (153 * mp + 2) / 5 + 1); *m = (int)(mp < 10 ? mp + 3 : mp - 9); *y = (int)(yy + (*m <= 2));
}
static double ymd_to_serial(int y, int m, int d)
{
	y += (m - 1) / 12; m = (m - 1) % 12 + 1; if (m < 1) { m += 12; y--; }
	long yy = y - (m <= 2), era = (yy >= 0 ? yy : yy - 399) / 400, yoe = yy - era * 400;
	long doy = (153 * (m + (m > 2 ? -3 : 9)) + 2) / 5 + d - 1, doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
	return (double)(era * 146097 + doe - 719468 + 25569);
}

/* TEXT(值, 格式)：支援 0 / 0.00 / #,##0 / 0% / yyyy-mm-dd / hh:mm:ss 這類常用格式 */
static EVal f_text(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(x, 0); char *fmt = to_str(wb, &a[1]); char out[256] = "";
	if (strpbrk(fmt, "yYdDhHsS")) {
		int y, mo, d; serial_to_ymd(x, &y, &mo, &d);
		double fr = x - floor(x); int secs = (int)lround(fr * 86400), hh = secs / 3600 % 24, mi = secs / 60 % 60, ss = secs % 60;
		size_t o = 0;
		for (const char *p = fmt; *p && o < sizeof out - 12;) {
			if (!strncasecmp(p, "yyyy", 4)) { o += (size_t)snprintf(out + o, 12, "%04d", y); p += 4; }
			else if (!strncasecmp(p, "yy", 2)) { o += (size_t)snprintf(out + o, 12, "%02d", y % 100); p += 2; }
			else if (!strncasecmp(p, "mm", 2)) { int after_h = o > 0 && out[o - 1] == ':'; o += (size_t)snprintf(out + o, 12, "%02d", after_h ? mi : mo); p += 2; }
			else if (*p == 'm' || *p == 'M') { o += (size_t)snprintf(out + o, 12, "%d", mo); p++; }
			else if (!strncasecmp(p, "dd", 2)) { o += (size_t)snprintf(out + o, 12, "%02d", d); p += 2; }
			else if (*p == 'd' || *p == 'D') { o += (size_t)snprintf(out + o, 12, "%d", d); p++; }
			else if (!strncasecmp(p, "hh", 2)) { o += (size_t)snprintf(out + o, 12, "%02d", hh); p += 2; }
			else if (!strncasecmp(p, "ss", 2)) { o += (size_t)snprintf(out + o, 12, "%02d", ss); p += 2; }
			else out[o++] = *p++;
		}
		out[o] = 0;
	} else {
		int pct = strchr(fmt, '%') != NULL, comma = strchr(fmt, ',') != NULL, dec = 0;
		const char *dot = strchr(fmt, '.');
		if (dot) for (const char *p = dot + 1; *p == '0' || *p == '#'; p++) dec++;
		double v = pct ? x * 100 : x; char num[128];
		snprintf(num, sizeof num, "%.*f", dec, v);
		if (comma) {   /* 加千分位 */
			char *pt = strchr(num, '.'); size_t il = pt ? (size_t)(pt - num) : strlen(num); int neg = num[0] == '-';
			char tmp[160]; size_t o = 0;
			for (size_t i = 0; i < il; i++) { tmp[o++] = num[i]; size_t left = il - i - 1; if (left && left % 3 == 0 && !(neg && i == 0)) tmp[o++] = ','; }
			tmp[o] = 0; char frac[64]; snprintf(frac, sizeof frac, "%s", pt ? pt : ""); snprintf(num, sizeof num, "%s%s", tmp, frac);
		}
		snprintf(out, sizeof out, "%s%s", num, pct ? "%" : "");
	}
	free(fmt); return estr(out);
}

/* ---- 邏輯與資訊 ---- */

static EVal f_ifs(Workbook *wb, EVal *a, int n)
{
	for (int i = 0; i + 1 < n; i += 2) if (eval_truthy(wb, &a[i])) return evcopy(wb, &a[i + 1]);
	return eerr("#N/A");
}
static int val_equal(Workbook *wb, EVal *x, EVal *y)
{
	if (x->kind == VK_RANGE) { EVal xs = evcopy(wb, x); int r = val_equal(wb, &xs, y); efree(&xs); return r; }
	if (y->kind == VK_RANGE) { EVal ys = evcopy(wb, y); int r = val_equal(wb, x, &ys); efree(&ys); return r; }
	if ((x->kind == VK_STR) != (y->kind == VK_STR)) return 0;
	if (x->kind == VK_STR) return !strcasecmp(x->str ? x->str : "", y->str ? y->str : "");
	return x->num == y->num;
}
static EVal f_switch(Workbook *wb, EVal *a, int n)
{
	NEED(3);
	for (int i = 1; i + 1 < n; i += 2) if (val_equal(wb, &a[0], &a[i])) return evcopy(wb, &a[i + 1]);
	return n % 2 == 0 ? evcopy(wb, &a[n - 1]) : eerr("#N/A");
}
static EVal f_choose(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(k, 0); int i = (int)k;
	if (i < 1 || i >= n) return eerr("#VALUE!");
	return evcopy(wb, &a[i]);
}
static EVal f_xor(Workbook *wb, EVal *a, int n) { int c = 0; for (int i = 0; i < n; i++) c += eval_truthy(wb, &a[i]); return ebool(c % 2); }
static EVal f_ifna(Workbook *wb, EVal *a, int n)
{
	NEED(2);
	if (a[0].kind == VK_ERR && a[0].str && !strcmp(a[0].str, "#N/A")) return evcopy(wb, &a[1]);
	return evcopy(wb, &a[0]);
}
static EVal f_na(Workbook *wb, EVal *a, int n) { (void)wb; (void)a; (void)n; return eerr("#N/A"); }
static EVal f_isnumber(Workbook *wb, EVal *a, int n) { NEED(1); EVal v = evcopy(wb, &a[0]); int r = v.kind == VK_NUM; efree(&v); return ebool(r); }
static EVal f_istext(Workbook *wb, EVal *a, int n) { NEED(1); EVal v = evcopy(wb, &a[0]); int r = v.kind == VK_STR; efree(&v); return ebool(r); }
static EVal f_iserror(Workbook *wb, EVal *a, int n) { NEED(1); EVal v = evcopy(wb, &a[0]); int r = v.kind == VK_ERR; efree(&v); return ebool(r); }
static EVal f_isna(Workbook *wb, EVal *a, int n) { NEED(1); EVal v = evcopy(wb, &a[0]); int r = v.kind == VK_ERR && v.str && !strcmp(v.str, "#N/A"); efree(&v); return ebool(r); }
static EVal f_isblank(Workbook *wb, EVal *a, int n)
{
	NEED(1);
	if (a[0].kind != VK_RANGE) return ebool(0);
	Cell *c = resolve_cell(wb, a[0].sheet, a[0].r1, a[0].c1);
	return ebool(!c || c->type == CELL_EMPTY);
}
static EVal f_iseven(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return ebool(fmod(floor(fabs(x)), 2) == 0); }
static EVal f_isodd(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return ebool(fmod(floor(fabs(x)), 2) == 1); }

/* ---- 查找 ---- */

static EVal f_row(Workbook *wb, EVal *a, int n) { (void)wb; return n >= 1 && a[0].kind == VK_RANGE ? enum_(IMIN(a[0].r1, a[0].r2) + 1) : eerr("#VALUE!"); }
static EVal f_column(Workbook *wb, EVal *a, int n) { (void)wb; return n >= 1 && a[0].kind == VK_RANGE ? enum_(IMIN(a[0].c1, a[0].c2) + 1) : eerr("#VALUE!"); }
static EVal f_rows(Workbook *wb, EVal *a, int n) { (void)wb; return n >= 1 && a[0].kind == VK_RANGE ? enum_(abs(a[0].r2 - a[0].r1) + 1) : enum_(1); }
static EVal f_columns(Workbook *wb, EVal *a, int n) { (void)wb; return n >= 1 && a[0].kind == VK_RANGE ? enum_(abs(a[0].c2 - a[0].c1) + 1) : enum_(1); }
static EVal f_index(Workbook *wb, EVal *a, int n)
{
	NEED(2); if (a[0].kind != VK_RANGE) return eerr("#VALUE!");
	NUM(ri, 1); NUMD(ci, 2, 0);
	int r1, r2, c1, c2; rng_norm(&a[0], &r1, &r2, &c1, &c2);
	int rr = (int)ri, cc = (int)ci;
	if (r1 == r2 && n == 2) { cc = rr; rr = 1; }   /* 單列時 INDEX(範圍, k) 取第 k 欄 */
	if (cc == 0) cc = 1;
	if (rr < 1 || cc < 1 || rr > r2 - r1 + 1 || cc > c2 - c1 + 1) return eerr("#REF!");
	return cell_to_eval(wb, a[0].sheet, r1 + rr - 1, c1 + cc - 1);
}
static EVal f_match(Workbook *wb, EVal *a, int n)
{
	NEED(2); if (a[1].kind != VK_RANGE) return eerr("#VALUE!");
	NUMD(mt, 2, 1);
	int r1, r2, c1, c2; rng_norm(&a[1], &r1, &r2, &c1, &c2);
	int cells = (r2 - r1 + 1) * (c2 - c1 + 1), w = c2 - c1 + 1, best = -1;
	EVal key = evcopy(wb, &a[0]);
	for (int k = 0; k < cells; k++) {
		EVal cv = cell_to_eval(wb, a[1].sheet, r1 + k / w, c1 + k % w);
		if (mt == 0) { if (val_equal(wb, &key, &cv)) { best = k; efree(&cv); break; } }
		else if (key.kind == VK_NUM && cv.kind == VK_NUM) {
			if (mt > 0 ? cv.num <= key.num : cv.num >= key.num) best = k; else { efree(&cv); break; }
		}
		efree(&cv);
	}
	efree(&key);
	return best < 0 ? eerr("#N/A") : enum_(best + 1);
}
static EVal f_hlookup(Workbook *wb, EVal *a, int n)
{
	if (n < 3 || a[1].kind != VK_RANGE) return eerr("#VALUE!");
	NUM(rowi, 2);
	int r1, r2, c1, c2; rng_norm(&a[1], &r1, &r2, &c1, &c2);
	int ri = (int)rowi; if (ri < 1 || r1 + ri - 1 > r2) return eerr("#REF!");
	EVal key = evcopy(wb, &a[0]);
	for (int c = c1; c <= c2; c++) {
		EVal cv = cell_to_eval(wb, a[1].sheet, r1, c);
		int eq = val_equal(wb, &key, &cv); efree(&cv);
		if (eq) { efree(&key); return cell_to_eval(wb, a[1].sheet, r1 + ri - 1, c); }
	}
	efree(&key); return eerr("#N/A");
}
static EVal f_xlookup(Workbook *wb, EVal *a, int n)   /* XLOOKUP(值, 查找範圍, 結果範圍, [找不到時]) */
{
	if (n < 3 || a[1].kind != VK_RANGE || a[2].kind != VK_RANGE) return eerr("#VALUE!");
	int r1, r2, c1, c2; rng_norm(&a[1], &r1, &r2, &c1, &c2);
	int w = c2 - c1 + 1, cells = (r2 - r1 + 1) * w;
	int rr1, rr2, cc1, cc2; rng_norm(&a[2], &rr1, &rr2, &cc1, &cc2);
	EVal key = evcopy(wb, &a[0]);
	for (int k = 0; k < cells; k++) {
		EVal cv = cell_to_eval(wb, a[1].sheet, r1 + k / w, c1 + k % w);
		int eq = val_equal(wb, &key, &cv); efree(&cv);
		if (eq) {
			efree(&key);
			return cell_to_eval(wb, a[2].sheet, c1 == c2 ? rr1 + k : rr1, c1 == c2 ? cc1 : cc1 + k);
		}
	}
	efree(&key);
	return n >= 4 ? evcopy(wb, &a[3]) : eerr("#N/A");
}

/* ---- 日期 ---- */

static EVal f_date(Workbook *wb, EVal *a, int n) { NEED(3); NUM(y, 0); NUM(m, 1); NUM(d, 2); return enum_(ymd_to_serial((int)y, (int)m, 1) + d - 1); }
static EVal f_year(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); int y, m, d; serial_to_ymd(x, &y, &m, &d); return enum_(y); }
static EVal f_month(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); int y, m, d; serial_to_ymd(x, &y, &m, &d); return enum_(m); }
static EVal f_day(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); int y, m, d; serial_to_ymd(x, &y, &m, &d); return enum_(d); }
static EVal f_weekday(Workbook *wb, EVal *a, int n)
{
	NEED(1); NUM(x, 0); NUMD(type, 1, 1);
	int wd = (int)fmod(floor(x) - 1, 7); if (wd < 0) wd += 7;   /* 0 = 星期日 */
	if (type == 2) return enum_(wd == 0 ? 7 : wd);
	if (type == 3) return enum_((wd + 6) % 7);
	return enum_(wd + 1);
}
static EVal f_hour(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return enum_(((int)lround((x - floor(x)) * 86400)) / 3600 % 24); }
static EVal f_minute(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return enum_(((int)lround((x - floor(x)) * 86400)) / 60 % 60); }
static EVal f_second(Workbook *wb, EVal *a, int n) { NEED(1); NUM(x, 0); return enum_(((int)lround((x - floor(x)) * 86400)) % 60); }
static EVal f_days(Workbook *wb, EVal *a, int n) { NEED(2); NUM(e, 0); NUM(s, 1); return enum_(floor(e) - floor(s)); }
static EVal f_edate(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(x, 0); NUM(k, 1); int y, m, d; serial_to_ymd(x, &y, &m, &d);
	int tot = y * 12 + (m - 1) + (int)k; y = tot / 12; m = tot % 12 + 1;
	double first = ymd_to_serial(y, m, 1), next = ymd_to_serial(m == 12 ? y + 1 : y, m == 12 ? 1 : m + 1, 1);
	int dim = (int)(next - first);
	return enum_(first + (d < dim ? d : dim) - 1);
}
static EVal f_eomonth(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(x, 0); NUM(k, 1); int y, m, d; serial_to_ymd(x, &y, &m, &d);
	int tot = y * 12 + (m - 1) + (int)k + 1; y = tot / 12; m = tot % 12 + 1;
	return enum_(ymd_to_serial(y, m, 1) - 1);
}
static EVal f_datedif(Workbook *wb, EVal *a, int n)
{
	NEED(3); NUM(s, 0); NUM(e, 1); char *u = to_str(wb, &a[2]);
	int y1, m1, d1, y2, m2, d2; serial_to_ymd(s, &y1, &m1, &d1); serial_to_ymd(e, &y2, &m2, &d2);
	double r;
	if (e < s) { free(u); return eerr("#NUM!"); }
	int months = (y2 - y1) * 12 + (m2 - m1) - (d2 < d1);
	if (!strcasecmp(u, "D")) r = floor(e) - floor(s);
	else if (!strcasecmp(u, "M")) r = months;
	else if (!strcasecmp(u, "Y")) r = months / 12;
	else { free(u); return eerr("#NUM!"); }
	free(u); return enum_(r);
}
static EVal f_networkdays(Workbook *wb, EVal *a, int n)
{
	NEED(2); NUM(s, 0); NUM(e, 1);
	double lo = floor(s < e ? s : e), hi = floor(s < e ? e : s); int cnt = 0;
	for (double d = lo; d <= hi; d++) { int wd = (int)fmod(d - 1, 7); if (wd < 0) wd += 7; if (wd != 0 && wd != 6) cnt++; }
	return enum_(s <= e ? cnt : -cnt);
}
