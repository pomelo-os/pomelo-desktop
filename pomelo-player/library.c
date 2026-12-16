/* SPDX-License-Identifier: GPL-3.0-or-later */
/* library.c — 影音播放器的音樂庫（被 pomelo-player.c #include，在 engine.c 之後）
 *
 * 在背景掃描「音樂」資料夾（含子資料夾），讀每首歌的歌名、歌手、專輯、第幾首、長度，
 * 結果存在 ~/.cache/pomelo/music-library（檔案的修改時間、大小沒變就不重讀）。
 * 主執行緒拿到整理好的清單後，依歌手、專輯分組給畫面用。這個檔案裡的背景工作不碰 Xlib。
 */

typedef struct {
	char *path;
	char title[160], artist[128], album[128];
	int track;
	double dur;
	long long mtime, size;
} Song;

typedef struct { char name[128]; int first, n, nalbums; } Artist;   /* first：在 songs_by_artist 裡的起點 */
typedef struct {
	char name[128], artist[128], dir[PATH_MAX];
	int first, n;                      /* 在 songs_by_album 裡的起點 */
	cairo_surface_t *cover;
	int cover_tried;
} Album;

static Song *lib;                    /* 主執行緒的音樂庫（依 歌手、專輯、第幾首 排好） */
static int nlib;
static Artist *artists;
static int nartists;
static Album *albums;
static int nalbums;
static int *by_album;                /* 依專輯排好的索引（指向 lib） */

static pthread_mutex_t lm = PTHREAD_MUTEX_INITIALIZER;
static Song *lib_new;                /* 背景執行緒交過來的新清單 */
static int nlib_new, lib_new_ready;
static int lib_scanning, lib_progress;
static char lib_dir[PATH_MAX];

static void song_free_all(Song *s, int n) { for (int i = 0; i < n; i++) free(s[i].path); free(s); }

static void lib_cache_path(char *out, size_t n)
{
	const char *x = getenv("XDG_CACHE_HOME");
	if (x && *x) snprintf(out, n, "%s/pomelo/music-library", x);
	else snprintf(out, n, "%s/.cache/pomelo/music-library", getenv("HOME") ? getenv("HOME") : "/tmp");
}

/* 不分大小寫的自然排序（第 2 首排在第 10 首前面）；空字串排最後 */
static int lcmp(const char *a, const char *b)
{
	if (!*a || !*b) return !*a - !*b;
	char x[256], y[256];
	size_t i;
	for (i = 0; a[i] && i < sizeof x - 1; i++) x[i] = (char)tolower((unsigned char)a[i]);
	x[i] = 0;
	for (i = 0; b[i] && i < sizeof y - 1; i++) y[i] = (char)tolower((unsigned char)b[i]);
	y[i] = 0;
	return strverscmp(x, y);
}

static int cmp_song(const void *pa, const void *pb)
{
	const Song *a = pa, *b = pb;
	int r;
	if ((r = lcmp(a->artist, b->artist))) return r;
	if ((r = lcmp(a->album, b->album))) return r;
	if (a->track != b->track) return (a->track ? a->track : 9999) - (b->track ? b->track : 9999);
	return lcmp(a->path, b->path);
}

static const Song *cmp_base;
static int cmp_album_idx(const void *pa, const void *pb)
{
	const Song *a = &cmp_base[*(const int *)pa], *b = &cmp_base[*(const int *)pb];
	int r;
	if ((r = lcmp(a->album, b->album))) return r;
	/* 同名的專輯：不同資料夾就是不同張 */
	char da[PATH_MAX], db[PATH_MAX];
	snprintf(da, sizeof da, "%s", a->path);
	snprintf(db, sizeof db, "%s", b->path);
	char *sa = strrchr(da, '/'), *sb = strrchr(db, '/');
	if (sa) *sa = 0;
	if (sb) *sb = 0;
	if ((r = strcmp(da, db))) return r;
	if (a->track != b->track) return (a->track ? a->track : 9999) - (b->track ? b->track : 9999);
	return lcmp(a->path, b->path);
}

static const char *album_name(const Album *a)
{
	if (a->name[0]) return a->name;
	const char *b = strrchr(a->dir, '/');
	return b ? b + 1 : a->dir;
}

static int cmp_album(const void *pa, const void *pb)
{
	const Album *a = pa, *b = pb;
	int r = lcmp(album_name(a), album_name(b));
	return r ? r : lcmp(a->artist, b->artist);
}

static void song_dir(const Song *s, char *out, size_t n)
{
	snprintf(out, n, "%s", s->path);
	char *sl = strrchr(out, '/');
	if (sl) *sl = 0;
}

/* 主執行緒：換上新的音樂庫，重新分組 */
static void lib_rebuild(Song *s, int n)
{
	for (int i = 0; i < nalbums; i++) if (albums[i].cover) cairo_surface_destroy(albums[i].cover);
	free(artists); free(albums); free(by_album);
	song_free_all(lib, nlib);
	lib = s; nlib = n;
	qsort(lib, (size_t)nlib, sizeof *lib, cmp_song);
	/* 歌手 */
	artists = calloc((size_t)MAX(1, nlib), sizeof *artists);
	nartists = 0;
	for (int i = 0; i < nlib; i++) {
		if (!nartists || strcmp(artists[nartists - 1].name, lib[i].artist)) {
			Artist *a = &artists[nartists++];
			snprintf(a->name, sizeof a->name, "%s", lib[i].artist);
			a->first = i;
		}
		artists[nartists - 1].n++;
	}
	for (int k = 0; k < nartists; k++) {
		Artist *a = &artists[k];
		for (int i = a->first; i < a->first + a->n; i++)
			if (i == a->first || strcmp(lib[i].album, lib[i - 1].album)) a->nalbums++;
	}
	/* 專輯（專輯名稱＋資料夾；沒有專輯標籤的用資料夾名稱） */
	by_album = malloc((size_t)MAX(1, nlib) * sizeof *by_album);
	for (int i = 0; i < nlib; i++) by_album[i] = i;
	cmp_base = lib;
	qsort(by_album, (size_t)nlib, sizeof *by_album, cmp_album_idx);
	albums = calloc((size_t)MAX(1, nlib), sizeof *albums);
	nalbums = 0;
	for (int k = 0; k < nlib; k++) {
		const Song *s0 = &lib[by_album[k]];
		char d[PATH_MAX];
		song_dir(s0, d, sizeof d);
		if (!nalbums || strcmp(albums[nalbums - 1].dir, d) || lcmp(albums[nalbums - 1].name, s0->album)) {
			Album *al = &albums[nalbums++];
			snprintf(al->name, sizeof al->name, "%s", s0->album);
			snprintf(al->artist, sizeof al->artist, "%s", s0->artist);
			snprintf(al->dir, sizeof al->dir, "%s", d);
			al->first = k;
		} else if (strcmp(albums[nalbums - 1].artist, s0->artist)) {
			snprintf(albums[nalbums - 1].artist, sizeof albums[0].artist, "%s", "\001");   /* 多位歌手（畫面上再翻譯） */
		}
		albums[nalbums - 1].n++;
	}
	/* 專輯依名稱排序（沒有名稱的用資料夾名稱） */
	qsort(albums, (size_t)nalbums, sizeof *albums, cmp_album);
}

/* ---------------- 背景掃描 ---------------- */

typedef struct { char *path; long long mtime, size; double dur; int track; char title[160], artist[128], album[128]; } CacheEnt;

static int cmp_cache(const void *a, const void *b) { return strcmp(((const CacheEnt *)a)->path, ((const CacheEnt *)b)->path); }

static CacheEnt *cache_load(int *n)
{
	*n = 0;
	char p[PATH_MAX];
	lib_cache_path(p, sizeof p);
	FILE *f = fopen(p, "r");
	if (!f) return NULL;
	char line[PATH_MAX + 1024];
	int cap = 0;
	CacheEnt *v = NULL;
	if (!fgets(line, sizeof line, f) || strncmp(line, "pomelo-music 1", 14)) { fclose(f); return NULL; }
	while (fgets(line, sizeof line, f)) {
		line[strcspn(line, "\n")] = 0;
		char *fld[8];
		int k = 0;
		fld[k++] = line;
		for (char *q = line; *q && k < 8; q++) if (*q == '\t') { *q = 0; fld[k++] = q + 1; }
		if (k != 8 || fld[7][0] != '/') continue;
		if (*n == cap) { cap = MAX(256, cap * 2); v = realloc(v, (size_t)cap * sizeof *v); }
		CacheEnt *e = &v[(*n)++];
		e->mtime = atoll(fld[0]); e->size = atoll(fld[1]); e->dur = atof(fld[2]); e->track = atoi(fld[3]);
		snprintf(e->title, sizeof e->title, "%s", fld[4]);
		snprintf(e->artist, sizeof e->artist, "%s", fld[5]);
		snprintf(e->album, sizeof e->album, "%s", fld[6]);
		e->path = strdup(fld[7]);
	}
	fclose(f);
	qsort(v, (size_t)*n, sizeof *v, cmp_cache);
	return v;
}

static void cache_save(const Song *s, int n)
{
	char p[PATH_MAX], tmp[PATH_MAX + 8], dir[PATH_MAX];
	lib_cache_path(p, sizeof p);
	snprintf(dir, sizeof dir, "%s", p);
	*strrchr(dir, '/') = 0;
	for (char *q = dir + 1; *q; q++) if (*q == '/') { *q = 0; mkdir(dir, 0755); *q = '/'; }
	mkdir(dir, 0755);
	snprintf(tmp, sizeof tmp, "%s.tmp", p);
	FILE *f = fopen(tmp, "w");
	if (!f) return;
	fprintf(f, "pomelo-music 1\n");
	for (int i = 0; i < n; i++) {
		/* 標籤裡的 Tab 換成空白，免得把欄位弄亂 */
		char t[160], a[128], al[128];
		snprintf(t, sizeof t, "%s", s[i].title); snprintf(a, sizeof a, "%s", s[i].artist); snprintf(al, sizeof al, "%s", s[i].album);
		for (char *q = t; *q; q++) if (*q == '\t') *q = ' ';
		for (char *q = a; *q; q++) if (*q == '\t') *q = ' ';
		for (char *q = al; *q; q++) if (*q == '\t') *q = ' ';
		if (strchr(s[i].path, '\n') || strchr(s[i].path, '\t')) continue;
		fprintf(f, "%lld\t%lld\t%.2f\t%d\t%s\t%s\t%s\t%s\n", s[i].mtime, s[i].size, s[i].dur, s[i].track, t, a, al, s[i].path);
	}
	if (fclose(f) == 0) rename(tmp, p); else unlink(tmp);
}

static void lib_collect(const char *dir, char ***v, int *n, int *cap, int depth)
{
	if (depth > 8 || *n >= 50000) return;
	DIR *d = opendir(dir);
	if (!d) return;
	struct dirent *e;
	while ((e = readdir(d)) && *n < 50000) {
		if (e->d_name[0] == '.') continue;
		char p[PATH_MAX];
		snprintf(p, sizeof p, "%s/%s", dir, e->d_name);
		struct stat st;
		if (stat(p, &st)) continue;
		if (S_ISDIR(st.st_mode)) { lib_collect(p, v, n, cap, depth + 1); continue; }
		if (!S_ISREG(st.st_mode) || !is_audio_name(p)) continue;
		if (*n == *cap) { *cap = MAX(256, *cap * 2); *v = realloc(*v, (size_t)*cap * sizeof **v); }
		(*v)[(*n)++] = strdup(p);
	}
	closedir(d);
}

/* 把目前做好的部分交給主執行緒（複製一份，主執行緒會重新排序、擁有它） */
static void lib_hand_over(const Song *s, int n, int final)
{
	Song *c = malloc((size_t)MAX(1, n) * sizeof *c);
	for (int i = 0; i < n; i++) { c[i] = s[i]; c[i].path = strdup(s[i].path); }
	pthread_mutex_lock(&lm);
	if (lib_new) song_free_all(lib_new, nlib_new);
	lib_new = c;
	nlib_new = n;
	lib_new_ready = 1;
	lib_progress = n;
	if (final) lib_scanning = 0;
	pthread_mutex_unlock(&lm);
	notify_main();
}

static void *lib_thread(void *arg)
{
	(void)arg;
	char dir[PATH_MAX];
	pthread_mutex_lock(&lm);
	snprintf(dir, sizeof dir, "%s", lib_dir);
	pthread_mutex_unlock(&lm);
	int nc;
	CacheEnt *cache = cache_load(&nc);
	char **files = NULL;
	int nf = 0, cap = 0;
	lib_collect(dir, &files, &nf, &cap, 0);
	Song *s = calloc((size_t)MAX(1, nf), sizeof *s);
	int n = 0, changed = 0;
	long long last = 0;
	for (int i = 0; i < nf; i++) {
		struct stat st;
		if (stat(files[i], &st)) { free(files[i]); continue; }
		Song *g = &s[n];
		g->path = files[i];
		g->mtime = (long long)st.st_mtime;
		g->size = (long long)st.st_size;
		CacheEnt key = { .path = files[i] }, *hit = nc ? bsearch(&key, cache, (size_t)nc, sizeof *cache, cmp_cache) : NULL;
		if (hit && hit->mtime == g->mtime && hit->size == g->size) {
			snprintf(g->title, sizeof g->title, "%s", hit->title);
			snprintf(g->artist, sizeof g->artist, "%s", hit->artist);
			snprintf(g->album, sizeof g->album, "%s", hit->album);
			g->track = hit->track;
			g->dur = hit->dur;
		} else {
			Info in;
			probe(files[i], &in, 0);
			free(in.cover);
			if (!in.ok && !in.need_ffmpeg) { free(files[i]); continue; }   /* 壞掉的檔案不列 */
			snprintf(g->title, sizeof g->title, "%s", in.title);
			snprintf(g->artist, sizeof g->artist, "%s", in.artist);
			snprintf(g->album, sizeof g->album, "%s", in.album);
			g->track = in.track;
			g->dur = in.duration;
			changed = 1;
		}
		n++;
		/* 沒有標籤：歌名用檔名 */
		if (!g->title[0]) {
			snprintf(g->title, sizeof g->title, "%s", strrchr(g->path, '/') + 1);
			char *dot = strrchr(g->title, '.');
			if (dot && dot != g->title) *dot = 0;
		}
		pthread_mutex_lock(&lm);
		lib_progress = n;
		pthread_mutex_unlock(&lm);
		/* 第一次掃很多首時，每 1.5 秒先給畫面看一次 */
		long long now = now_us();
		if (!last) last = now;
		if (now - last > 1500000) { lib_hand_over(s, n, 0); last = now; }
	}
	free(files);
	if (changed || n != nc) cache_save(s, n);
	lib_hand_over(s, n, 1);
	for (int i = 0; i < n; i++) free(s[i].path);
	free(s);
	for (int i = 0; i < nc; i++) free(cache[i].path);
	free(cache);
	return NULL;
}

static void lib_scan(const char *dir)
{
	pthread_mutex_lock(&lm);
	if (lib_scanning) { pthread_mutex_unlock(&lm); return; }
	lib_scanning = 1;
	lib_progress = 0;
	snprintf(lib_dir, sizeof lib_dir, "%s", dir);
	pthread_mutex_unlock(&lm);
	pthread_t t;
	if (pthread_create(&t, NULL, lib_thread, NULL)) { pthread_mutex_lock(&lm); lib_scanning = 0; pthread_mutex_unlock(&lm); return; }
	pthread_detach(t);
}

/* 主迴圈：背景掃好了就換上；回傳 1 = 畫面要重畫 */
static int lib_poll(void)
{
	pthread_mutex_lock(&lm);
	Song *s = NULL;
	int n = 0;
	if (lib_new_ready) { s = lib_new; n = nlib_new; lib_new = NULL; lib_new_ready = 0; }
	pthread_mutex_unlock(&lm);
	if (!s) return 0;
	lib_rebuild(s, n);
	return 1;
}
