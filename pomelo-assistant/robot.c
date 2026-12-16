/* SPDX-License-Identifier: GPL-3.0-or-later */
/* robot.c — 小柚：Q 版 3D 機器人
 *
 * 純軟體的小型 3D 繪製器：三角形網格 → 透視投影 → 有深度緩衝的掃描線填色，
 * 卡通式三段打光，再用深度差畫出黑色輪廓線。先畫成 2 倍大再縮小，邊緣才平滑。
 * 每個畫面約兩千個三角形，一般電腦不到 2 毫秒，不需要 GPU。
 * 桌面上的小柚每秒要畫 20 格，所以省著算（0.40）：不隨姿勢改變的形狀（身體、頭、四肢）網格算一次就快取起來，
 * 掃描線每一列先算出三角形的左右範圍再逐點判斷，清除、輪廓、縮小都只做有畫到的範圍。
 *
 * 模型座標：Y 向上，腳底在 y=0，身高約 1；面向 +Z（鏡頭在 +Z 這邊）。
 */
#include "robot.h"
#include <math.h>
#include <string.h>
#include <time.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#define SS 2                      /* 超取樣倍數 */
#define CAM_DIST 4.6
#define CAM_PITCH 0.22            /* 鏡頭略微俯視（弧度） */
#define CAM_LOOK_Y 0.56           /* 鏡頭對準的高度 */

#define MIN(a, b) ((a) < (b) ? (a) : (b))
#define MAX(a, b) ((a) > (b) ? (a) : (b))
#define CLAMP(v, lo, hi) MIN(MAX(v, lo), hi)

typedef struct { double x, y, z; } V3;
typedef struct { double m[3][4]; } M34;

static V3 v3(double x, double y, double z) { return (V3){ x, y, z }; }
static V3 vsub(V3 a, V3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static V3 vcross(V3 a, V3 b) { return v3(a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x); }
static double vdot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 vnorm(V3 a) { double l = sqrt(vdot(a, a)); return l > 1e-12 ? v3(a.x / l, a.y / l, a.z / l) : a; }

static M34 m_ident(void) { M34 r = { { { 1, 0, 0, 0 }, { 0, 1, 0, 0 }, { 0, 0, 1, 0 } } }; return r; }
static M34 m_trans(double x, double y, double z) { M34 r = m_ident(); r.m[0][3] = x; r.m[1][3] = y; r.m[2][3] = z; return r; }
static M34 m_rotx(double a) { M34 r = m_ident(); double c = cos(a), s = sin(a); r.m[1][1] = c; r.m[1][2] = -s; r.m[2][1] = s; r.m[2][2] = c; return r; }
static M34 m_roty(double a) { M34 r = m_ident(); double c = cos(a), s = sin(a); r.m[0][0] = c; r.m[0][2] = s; r.m[2][0] = -s; r.m[2][2] = c; return r; }
static M34 m_rotz(double a) { M34 r = m_ident(); double c = cos(a), s = sin(a); r.m[0][0] = c; r.m[0][1] = -s; r.m[1][0] = s; r.m[1][1] = c; return r; }
/* a ∘ b：先套 b 再套 a */
static M34 m_mul(M34 a, M34 b)
{
	M34 r;
	for (int i = 0; i < 3; i++)
		for (int j = 0; j < 4; j++)
			r.m[i][j] = a.m[i][0] * b.m[0][j] + a.m[i][1] * b.m[1][j] + a.m[i][2] * b.m[2][j] + (j == 3 ? a.m[i][3] : 0);
	return r;
}
static V3 m_apply(const M34 *m, V3 v)
{
	return v3(m->m[0][0] * v.x + m->m[0][1] * v.y + m->m[0][2] * v.z + m->m[0][3],
	          m->m[1][0] * v.x + m->m[1][1] * v.y + m->m[1][2] * v.z + m->m[1][3],
	          m->m[2][0] * v.x + m->m[2][1] * v.y + m->m[2][2] * v.z + m->m[2][3]);
}

/* ------------------------------------------------------------------ */
/* 三角形清單                                                          */
/* ------------------------------------------------------------------ */

typedef struct { V3 a, b, c; unsigned color; unsigned char id, emissive; } Tri;
static Tri *tris;
static int ntris, tcap;
static M34 cur;                 /* 目前的模型轉換 */
static unsigned cur_color;
static int cur_id, cur_emissive;

/* 網格快取：同一組形狀參數算出來的三角形（模型座標）都一樣，第一次算的時候順便錄下來，之後直接拿來轉換。
 * 會跟著表情、眨眼一直變的（眼睛、嘴巴）也進快取，但很快就被擠掉；擠掉的是最久沒用的 */
#define CACHE_N 48
typedef struct { double key[14]; V3 *v; int n; unsigned long used; } Mesh;
static Mesh cache[CACHE_N];
static unsigned long cache_clock;
static int recording;           /* tri() 同時把模型座標錄進 recbuf */
static V3 *recbuf;
static int nrec, rec_cap;

static void tri(V3 a, V3 b, V3 c)
{
	if (recording) {
		if (nrec + 3 > rec_cap) { rec_cap = rec_cap ? rec_cap * 2 : 1024; recbuf = realloc(recbuf, (size_t)rec_cap * sizeof *recbuf); }
		recbuf[nrec++] = a; recbuf[nrec++] = b; recbuf[nrec++] = c;
	}
	if (ntris == tcap) { tcap = tcap ? tcap * 2 : 4096; tris = realloc(tris, (size_t)tcap * sizeof *tris); }
	Tri *t = &tris[ntris++];
	t->a = m_apply(&cur, a); t->b = m_apply(&cur, b); t->c = m_apply(&cur, c);
	t->color = cur_color; t->id = (unsigned char)cur_id; t->emissive = (unsigned char)cur_emissive;
}

/* 有快取：直接放進三角形清單，回傳 1。沒有：開始錄，回傳 0（呼叫端照常算，算完呼叫 mesh_end） */
static int mesh_begin(const double key[14])
{
	for (int i = 0; i < CACHE_N; i++) {
		Mesh *m = &cache[i];
		if (!m->v || memcmp(m->key, key, sizeof m->key)) continue;
		m->used = ++cache_clock;
		for (int k = 0; k < m->n; k += 3) tri(m->v[k], m->v[k + 1], m->v[k + 2]);
		return 1;
	}
	recording = 1;
	nrec = 0;
	return 0;
}

static void mesh_end(const double key[14])
{
	recording = 0;
	int victim = 0;
	for (int i = 0; i < CACHE_N; i++) {
		if (!cache[i].v) { victim = i; break; }
		if (cache[i].used < cache[victim].used) victim = i;
	}
	Mesh *m = &cache[victim];
	V3 *v = realloc(m->v, (size_t)(nrec ? nrec : 1) * sizeof *v);
	if (!v) return;
	memcpy(v, recbuf, (size_t)nrec * sizeof *v);
	m->v = v;
	m->n = nrec;
	memcpy(m->key, key, sizeof m->key);
	m->used = ++cache_clock;
}

static void material(unsigned color, int id, int emissive) { cur_color = color; cur_id = id; cur_emissive = emissive; }

static double spow(double x, double e) { return x < 0 ? -pow(-x, e) : pow(x, e); }

/* 超橢球：e=1 是球，e 越小越像圓角方塊。u 緯度 -π/2..π/2（-Y..+Y），v 經度 */
static V3 se_point(double rx, double ry, double rz, double e1, double e2, double u, double v)
{
	double cu = cos(u), su = sin(u), cv = cos(v), sv = sin(v);
	return v3(rx * spow(cu, e1) * spow(cv, e2), ry * spow(su, e1), rz * spow(cu, e1) * spow(sv, e2));
}

static void superellipsoid_gen(double rx, double ry, double rz, double e1, double e2, int nu, int nv)
{
	for (int i = 0; i < nu; i++) {
		double u0 = -M_PI / 2 + M_PI * i / nu, u1 = -M_PI / 2 + M_PI * (i + 1) / nu;
		for (int j = 0; j < nv; j++) {
			double v0 = -M_PI + 2 * M_PI * j / nv, v1 = -M_PI + 2 * M_PI * (j + 1) / nv;
			V3 p00 = se_point(rx, ry, rz, e1, e2, u0, v0), p01 = se_point(rx, ry, rz, e1, e2, u0, v1);
			V3 p10 = se_point(rx, ry, rz, e1, e2, u1, v0), p11 = se_point(rx, ry, rz, e1, e2, u1, v1);
			if (i > 0) tri(p00, p10, p11);
			if (i < nu - 1) tri(p00, p11, p01);
		}
	}
}

/* 超橢球表面上的一塊「貼片」（螢幕、眼睛、嘴巴）：參數空間裡的超橢圓，
 * 用扇形三角形貼在表面上，半徑放大 lift 倍讓它浮在表面上方 */
static void se_patch_gen(double rx, double ry, double rz, double e1, double e2, double lift,
                         double uc, double vc, double du, double dv, double ee, int n)
{
	/* 同心環切成小三角形，才能貼著弧面（一大片扇形的弦會陷進表面裡） */
	int rings = (int)ceil(MAX(du, dv) / 0.12);
	rings = CLAMP(rings, 1, 8);
	for (int j = 0; j < rings; j++) {
		double f0 = (double)j / rings, f1 = (double)(j + 1) / rings;
		for (int k = 0; k < n; k++) {
			double t0 = 2 * M_PI * k / n, t1 = 2 * M_PI * (k + 1) / n;
			double a0 = spow(cos(t0), ee), b0 = spow(sin(t0), ee), a1 = spow(cos(t1), ee), b1 = spow(sin(t1), ee);
			V3 q0 = se_point(rx * lift, ry * lift, rz * lift, e1, e2, uc + f0 * du * a0, vc + f0 * dv * b0);
			V3 q1 = se_point(rx * lift, ry * lift, rz * lift, e1, e2, uc + f0 * du * a1, vc + f0 * dv * b1);
			V3 p0 = se_point(rx * lift, ry * lift, rz * lift, e1, e2, uc + f1 * du * a0, vc + f1 * dv * b0);
			V3 p1 = se_point(rx * lift, ry * lift, rz * lift, e1, e2, uc + f1 * du * a1, vc + f1 * dv * b1);
			tri(q0, p0, p1);
			if (j > 0) tri(q0, p1, q1);
		}
	}
}

/* 膠囊：沿 +Y 從 0 到 len，兩端半球 */
static void capsule_gen(double r, double len, int nu, int nv)
{
	for (int i = 0; i < nu; i++) {
		double u0 = -M_PI / 2 + M_PI * i / nu, u1 = -M_PI / 2 + M_PI * (i + 1) / nu;
		double o0 = u0 >= -1e-9 ? len : 0, o1 = u1 >= -1e-9 ? len : 0;
		for (int j = 0; j < nv; j++) {
			double v0 = -M_PI + 2 * M_PI * j / nv, v1 = -M_PI + 2 * M_PI * (j + 1) / nv;
			V3 p00 = se_point(r, r, r, 1, 1, u0, v0), p01 = se_point(r, r, r, 1, 1, u0, v1);
			V3 p10 = se_point(r, r, r, 1, 1, u1, v0), p11 = se_point(r, r, r, 1, 1, u1, v1);
			p00.y += o0; p01.y += o0; p10.y += o1; p11.y += o1;
			if (i > 0) tri(p00, p10, p11);
			if (i < nu - 1) tri(p00, p11, p01);
		}
	}
}

/* 圓柱：沿 +Y 從 0 到 len，含兩端圓盤 */
static void cylinder_gen(double r, double len, int n)
{
	for (int j = 0; j < n; j++) {
		double a0 = 2 * M_PI * j / n, a1 = 2 * M_PI * (j + 1) / n;
		V3 b0 = v3(r * cos(a0), 0, r * sin(a0)), b1 = v3(r * cos(a1), 0, r * sin(a1));
		V3 t0 = v3(b0.x, len, b0.z), t1 = v3(b1.x, len, b1.z);
		tri(b0, t0, t1);
		tri(b0, t1, b1);
		tri(v3(0, len, 0), t1, t0);
		tri(v3(0, 0, 0), b0, b1);
	}
}

/* ------------------------------------------------------------------ */
/* 組裝機器人                                                          */
/* ------------------------------------------------------------------ */

enum { ID_BODY = 1, ID_HEAD, ID_SCREEN, ID_EYE, ID_EAR, ID_ANT, ID_ARM, ID_HAND, ID_LEG, ID_FOOT, ID_MOUTH, ID_CHEEK, ID_CHEST };

/* 上面四種形狀都經過快取（key 的第一個數字分辨是哪一種） */
static void superellipsoid(double rx, double ry, double rz, double e1, double e2, int nu, int nv)
{
	double key[14] = { 1, rx, ry, rz, e1, e2, nu, nv };
	if (mesh_begin(key)) return;
	superellipsoid_gen(rx, ry, rz, e1, e2, nu, nv);
	mesh_end(key);
}

static void se_patch(double rx, double ry, double rz, double e1, double e2, double lift,
                     double uc, double vc, double du, double dv, double ee, int n)
{
	double key[14] = { 2, rx, ry, rz, e1, e2, lift, uc, vc, du, dv, ee, n };
	if (mesh_begin(key)) return;
	se_patch_gen(rx, ry, rz, e1, e2, lift, uc, vc, du, dv, ee, n);
	mesh_end(key);
}

static void capsule(double r, double len, int nu, int nv)
{
	double key[14] = { 3, r, len, nu, nv };
	if (mesh_begin(key)) return;
	capsule_gen(r, len, nu, nv);
	mesh_end(key);
}

static void cylinder(double r, double len, int n)
{
	double key[14] = { 4, r, len, n };
	if (mesh_begin(key)) return;
	cylinder_gen(r, len, n);
	mesh_end(key);
}

static const RobotSkin skins[ROBOT_SKINS][2] = {
	/*  淺色：身體     手腳      腳        螢幕      臉頰      輪廓     深色 */
	{ { 0xf4f1ea, 0xdfe2e8, 0x8e94a2, 0x1f242f, 0xf5a7b3, 0x2a2e37 }, { 0x6a6f7c, 0x585c68, 0x3a3d45, 0x0b0d12, 0xc9808e, 0x0e0f12 } },  /* 經典白 */
	{ { 0xfdf0b4, 0xf2d98c, 0xb98a3e, 0x2b2618, 0xf5a08c, 0x3a3020 }, { 0x937f3e, 0x77672f, 0x4a3f1d, 0x0d0b06, 0xc98070, 0x0e0c07 } },  /* 柚子黃 */
	{ { 0xd8f3e6, 0xb9e4d0, 0x5e9c84, 0x1a2a25, 0xf5a7b3, 0x24352f }, { 0x4f7466, 0x405f53, 0x263a33, 0x070d0b, 0xc9808e, 0x0a1210 } },  /* 薄荷綠 */
	{ { 0xfde4ea, 0xf7c9d5, 0xc27a90, 0x2a1d23, 0xff8fa8, 0x3a2830 }, { 0x8a5a6b, 0x734a59, 0x4a2e39, 0x0e080b, 0xd9788f, 0x120a0e } },  /* 櫻花粉 */
	{ { 0xdcecff, 0xc2dcfa, 0x6a8fbf, 0x18202e, 0xf5a7b3, 0x232d3d }, { 0x4f6688, 0x41566f, 0x27354a, 0x070a10, 0xc9808e, 0x0a0e15 } },  /* 天空藍 */
	{ { 0x4b4f58, 0x3b3e45, 0x25272c, 0x0b0c0f, 0xd9909e, 0x15161a }, { 0x44474f, 0x35383e, 0x1f2024, 0x050607, 0xb87382, 0x060708 } },  /* 太空黑 */
};

void robot_skin(int style, int dark, RobotSkin *out)
{
	if (style < 0 || style >= ROBOT_SKINS) style = 0;
	*out = skins[style][dark ? 1 : 0];
}

/* 目前這一次 build() 用的配色 */
static unsigned C_BODY, C_LIMB, C_FOOT, C_SCREEN, C_CHEEK, C_OUTLINE;

static unsigned mix(unsigned a, unsigned b, double t)
{
	int r = (int)(((a >> 16) & 255) * (1 - t) + ((b >> 16) & 255) * t);
	int g = (int)(((a >> 8) & 255) * (1 - t) + ((b >> 8) & 255) * t);
	int bl = (int)((a & 255) * (1 - t) + (b & 255) * t);
	return (unsigned)(r << 16 | g << 8 | bl);
}

/* 頭的形狀（所有貼在頭上的東西都用同一組參數） */
#define HEAD_RX 0.30
#define HEAD_RY 0.255
#define HEAD_RZ 0.27
#define HEAD_E 0.62

static void build(const RobotPose *p)
{
	ntris = 0;
	RobotSkin sk = p->skin;
	if (!sk.body) robot_skin(0, 0, &sk);
	C_BODY = sk.body; C_LIMB = sk.limb; C_FOOT = sk.foot; C_SCREEN = sk.screen; C_CHEEK = sk.cheek; C_OUTLINE = sk.outline;
	unsigned accent = p->accent ? p->accent : 0x0a84ff;
	unsigned eye = mix(accent, 0xffffff, 0.35);
	double carried = CLAMP(p->carried, 0, 1);
	double amt = CLAMP(p->walk_amt, 0, 1) * (1 - carried);
	double swing = sin(p->walk) * amt;
	double body_lift = carried * 0.06;

	M34 root = m_mul(m_trans(0, p->bob + body_lift, 0), m_roty(p->yaw));

	/* 身體 */
	cur = m_mul(root, m_mul(m_trans(0, 0.31, 0), m_rotx(p->lean)));
	material(C_BODY, ID_BODY, 0);
	superellipsoid(0.195, 0.17, 0.165, 0.75, 0.75, 12, 18);
	material(mix(accent, 0xffffff, 0.15), ID_CHEST, 1);
	se_patch(0.195, 0.17, 0.165, 0.75, 0.75, 1.012, 0.12, M_PI / 2, 0.22, 0.24, 1, 20);
	/* 脖子：把頭和身體接起來（不然側面會有縫，點下去會穿透） */
	cur = m_mul(root, m_trans(0, 0.40, 0));
	material(C_LIMB, ID_BODY, 0);
	cylinder(0.095, 0.12, 14);

	/* 頭（以脖子為軸轉動） */
	M34 head = m_mul(root, m_mul(m_trans(0, 0.48, 0),
	                 m_mul(m_roty(p->head_yaw), m_mul(m_rotx(-p->head_pitch), m_mul(m_rotz(p->head_roll), m_trans(0, 0.235, 0))))));
	cur = head;
	material(C_BODY, ID_HEAD, 0);
	superellipsoid(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 14, 22);
	/* 臉上的螢幕 */
	material(C_SCREEN, ID_SCREEN, 1);
	se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.012, -0.04, M_PI / 2, 0.70, 0.92, 0.55, 40);
	/* 眼睛 */
	double eo = CLAMP(p->eye_open, 0.08, 1);
	int sleepy = p->expr == 3;
	if (sleepy) eo = 0.08;
	double ex = p->eye_dx * -0.09, ey = p->eye_dy * 0.10;
	for (int s = -1; s <= 1; s += 2) {
		double uc = 0.02 + ey, vc = M_PI / 2 + s * 0.31 + ex;
		material(eye, ID_EYE, 1);
		if (p->expr == 1 && !sleepy) {   /* 開心：彎彎的眼睛 ◠ */
			se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.02, uc, vc, 0.14, 0.13, 1, 20);
			material(C_SCREEN, ID_SCREEN, 1);
			se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.03, uc - 0.09, vc, 0.14, 0.16, 1, 20);
		} else {
			double du = 0.15 * eo, dv = 0.11;
			if (p->expr == 2) { uc += 0.11; vc -= 0.11; du *= s < 0 ? 0.75 : 1.0; }   /* 想事情：眼睛往上看、一眼微瞇 */
			se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.02, uc, vc, du, dv, 0.8, 20);
			if (eo > 0.5) {   /* 眼睛的反光 */
				material(0xffffff, ID_EYE, 1);
				se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.03, uc + 0.06, vc - s * 0.035, 0.035, 0.03, 1, 10);
			}
		}
		/* 臉頰 */
		material(C_CHEEK, ID_CHEEK, 1);
		se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.014, -0.24, M_PI / 2 + s * 0.62, 0.07, 0.07, 1, 14);
	}
	/* 嘴巴 */
	material(mix(accent, 0xffffff, 0.1), ID_MOUTH, 1);
	if (p->expr == 1) {   /* 微笑 ◡ */
		se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.02, -0.30, M_PI / 2, 0.11, 0.17, 1, 20);
		material(C_SCREEN, ID_SCREEN, 1);
		se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.03, -0.30 + 0.07, M_PI / 2, 0.11, 0.19, 1, 20);
	} else if (!sleepy) {
		double m = CLAMP(p->mouth, 0, 1);
		se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.02, -0.32, M_PI / 2, 0.025 + 0.09 * m, 0.10 + 0.03 * m, 0.7, 16);
	} else {
		se_patch(HEAD_RX, HEAD_RY, HEAD_RZ, HEAD_E, HEAD_E, 1.02, -0.32, M_PI / 2, 0.04, 0.05, 1, 12);
	}
	/* 耳機 */
	for (int s = -1; s <= 1; s += 2) {
		cur = m_mul(head, m_mul(m_trans(s * 0.285, -0.01, 0), m_rotz(-s * M_PI / 2)));
		material(accent, ID_EAR, 0);
		cylinder(0.08, 0.05, 16);
		cur = m_mul(head, m_mul(m_trans(s * 0.335, -0.01, 0), m_rotz(-s * M_PI / 2)));
		material(mix(accent, 0xffffff, 0.3), ID_EAR, 0);
		cylinder(0.045, 0.012, 12);
	}
	/* 天線 */
	cur = m_mul(head, m_trans(0, 0.235, -0.02));
	material(C_FOOT, ID_ANT, 0);
	cylinder(0.02, 0.13, 10);
	cur = m_mul(head, m_trans(0, 0.235 + 0.13 + 0.04, -0.02));
	double glow = CLAMP(p->glow, 0, 1);
	material(mix(mix(accent, 0x7a7f8a, 0.55), mix(accent, 0xffffff, 0.45), glow), ID_ANT, glow > 0.15);
	superellipsoid(0.052 + 0.01 * glow, 0.052 + 0.01 * glow, 0.052 + 0.01 * glow, 1, 1, 8, 12);

	/* 手臂：肩膀為軸前後擺 */
	for (int s = -1; s <= 1; s += 2) {
		double sw = -swing * s * 0.6 + (s < 0 ? p->arm_l : p->arm_r) + carried * 0.5;
		cur = m_mul(root, m_trans(s * 0.215, 0.405, 0));
		material(C_LIMB, ID_ARM, 0);
		superellipsoid(0.062, 0.062, 0.062, 1, 1, 6, 10);   /* 肩關節：側面看手臂才不會像浮在半空 */
		/* 被抓起來：兩手往兩側上方張開（正面看得清楚） */
		cur = m_mul(root, m_mul(m_trans(s * 0.215, 0.405, 0), m_mul(m_rotz(s * (0.26 + carried * 1.6)), m_mul(m_rotx(-sw), m_rotz(M_PI)))));
		capsule(0.05, 0.13, 6, 10);
		cur = m_mul(cur, m_trans(0, 0.13 + 0.05 + 0.03, 0));
		material(C_BODY, ID_HAND, 0);
		superellipsoid(0.07, 0.065, 0.07, 1, 1, 8, 12);
	}
	/* 腿與腳 */
	for (int s = -1; s <= 1; s += 2) {
		double lw = swing * s * 0.75;
		if (carried > 0) lw = sin(p->walk * 2.5) * s * 0.35 * carried + (1 - carried) * lw;
		cur = m_mul(root, m_mul(m_trans(s * 0.09, 0.155, 0), m_mul(m_rotx(-lw), m_rotz(M_PI))));
		material(C_LIMB, ID_LEG, 0);
		capsule(0.055, 0.06, 6, 10);
		cur = m_mul(cur, m_mul(m_trans(0, 0.06 + 0.06, 0), m_mul(m_rotz(M_PI), m_rotx(lw * 0.6))));
		material(C_FOOT, ID_FOOT, 0);
		cur = m_mul(cur, m_trans(0, 0, 0.025));
		superellipsoid(0.085, 0.048, 0.115, 0.6, 0.6, 8, 12);
	}
}

/* ------------------------------------------------------------------ */
/* 投影、著色、掃描線                                                  */
/* ------------------------------------------------------------------ */

static int W2, H2;
static float *zbuf;
static uint32_t *cbuf;
static unsigned char *idbuf, *cov, *edge;
static int bufcap;

static M34 view;
static double focal, cx, cy;
static int bx0, by0, bx1, by1;   /* 這一格畫到的範圍（超取樣座標，含）；bx1 < bx0 = 沒畫到 */

static void setup_camera(double scale, int w, int h)
{
	view = m_mul(m_trans(0, 0, -CAM_DIST), m_mul(m_rotx(CAM_PITCH), m_trans(0, -CAM_LOOK_Y, 0)));
	focal = scale * CAM_DIST * SS;
	cx = w * SS / 2.0;
	cy = h * SS * 0.5;
}

static void project(V3 v, double *sx, double *sy)
{
	double d = -v.z;
	if (d < 0.1) d = 0.1;
	*sx = cx + focal * v.x / d;
	*sy = cy - focal * v.y / d;
}

static unsigned shade(unsigned c, double k)
{
	int r = (int)(((c >> 16) & 255) * k), g = (int)(((c >> 8) & 255) * k), b = (int)((c & 255) * k);
	return (unsigned)(MIN(r, 255) << 16 | MIN(g, 255) << 8 | MIN(b, 255));
}

static void raster(double x0, double y0, double z0, double x1, double y1, double z1, double x2, double y2, double z2,
                   unsigned color, unsigned char id)
{
	double area = (x1 - x0) * (y2 - y0) - (x2 - x0) * (y1 - y0);
	if (fabs(area) < 1e-9) return;
	int minx = (int)floor(MIN(x0, MIN(x1, x2))), maxx = (int)ceil(MAX(x0, MAX(x1, x2)));
	int miny = (int)floor(MIN(y0, MIN(y1, y2))), maxy = (int)ceil(MAX(y0, MAX(y1, y2)));
	minx = MAX(minx, 0); miny = MAX(miny, 0); maxx = MIN(maxx, W2 - 1); maxy = MIN(maxy, H2 - 1);
	if (minx > maxx || miny > maxy) return;
	double inv = 1 / area;
	/* 每一列的重心座標是 x 的一次函數：w = a·px + b。先解出三個都 ≥ 0 的 px 範圍，只在範圍內（前後各多一點）
	 * 用原本的公式逐點判斷——結果跟逐點掃整個外框完全一樣，只是不再白跑三角形外面的點 */
	double a0 = (y1 - y2) * inv, a1 = (y2 - y0) * inv;
	for (int y = miny; y <= maxy; y++) {
		double py = y + 0.5;
		double b0 = ((x1 - 0) * (y2 - py) - (x2 - 0) * (y1 - py)) * inv;   /* px = 0 時的值 */
		double b1 = ((x2 - 0) * (y0 - py) - (x0 - 0) * (y2 - py)) * inv;
		double lo = -1e30, hi = 1e30;
		const double av[3] = { a0, a1, -(a0 + a1) }, bv[3] = { b0, b1, 1 - b0 - b1 };
		for (int k = 0; k < 3; k++) {
			if (av[k] > 1e-12) lo = MAX(lo, -bv[k] / av[k]);
			else if (av[k] < -1e-12) hi = MIN(hi, -bv[k] / av[k]);
			else if (bv[k] < -1e-9) { lo = 1; hi = 0; }
		}
		if (lo > hi) continue;
		int xa = MAX(minx, (int)floor(lo - 0.5) - 1), xb = MIN(maxx, (int)ceil(hi - 0.5) + 1);
		/* 沿著這一列逐點累加（重心座標與深度都是 x 的一次函數） */
		double w0 = a0 * (xa + 0.5) + b0, w1 = a1 * (xa + 0.5) + b1;
		double zx = a0 * (z0 - z2) + a1 * (z1 - z2), zz = w0 * z0 + w1 * z1 + (1 - w0 - w1) * z2;
		for (int x = xa; x <= xb; x++, w0 += a0, w1 += a1, zz += zx) {
			if (w0 < 0 || w1 < 0 || 1 - w0 - w1 < 0) continue;
			float z = (float)zz;
			int i = y * W2 + x;
			if (z >= zbuf[i]) continue;
			zbuf[i] = z; cbuf[i] = color; idbuf[i] = id; cov[i] = 1;
			if (x < bx0) bx0 = x;
			if (x > bx1) bx1 = x;
			if (y < by0) by0 = y;
			if (y > by1) by1 = y;
		}
	}
}

int robot_mascot;
/* 人物圖的資料只有小幫手會連進來；瀏覽器、開機畫面也編 robot.c 但不要這些圖，所以是弱符號 */
extern const unsigned char mascot_png[] __attribute__((weak));
extern const unsigned int mascot_png_len __attribute__((weak));
extern const unsigned char mascot_girl_png[] __attribute__((weak)), mascot_woman_png[] __attribute__((weak));
extern const unsigned int mascot_girl_png_len __attribute__((weak)), mascot_woman_png_len __attribute__((weak));
extern const unsigned char mascot_woman_sit_png[] __attribute__((weak)), mascot_woman_sleep_png[] __attribute__((weak)), mascot_girl_sleep_png[] __attribute__((weak));
extern const unsigned int mascot_girl_sleep_png_len __attribute__((weak));
extern const unsigned char mascot_walk_girl_png[] __attribute__((weak));
extern const unsigned int mascot_walk_girl_png_len __attribute__((weak));
extern const unsigned char mascot_sitdown_girl_png[] __attribute__((weak));
extern const unsigned int mascot_sitdown_girl_png_len __attribute__((weak));
extern const unsigned char mascot_sleepdown_girl_png[] __attribute__((weak));
extern const unsigned int mascot_sleepdown_girl_png_len __attribute__((weak));
extern const unsigned int mascot_woman_sit_png_len __attribute__((weak)), mascot_woman_sleep_png_len __attribute__((weak));

void robot_ground(double scale, double *x, double *y)
{
	int w = ROBOT_W(scale), h = ROBOT_H(scale);
	if (robot_mascot) { *x = w / 2.0; *y = h * 0.94; return; }
	setup_camera(scale, w, h);
	V3 g = m_apply(&view, v3(0, 0, 0));
	double sx, sy;
	project(g, &sx, &sy);
	*x = sx / SS; *y = sy / SS;
}

int robot_shadow = 1;

/* ---- 小柚人物（一張圖，用姿勢做動作） ---- */
typedef struct { const unsigned char *d; size_t n, at; } PngSrc;
static cairo_status_t png_read(void *c, unsigned char *out, unsigned len)
{
	PngSrc *s = c;
	if (s->at + len > s->n) return CAIRO_STATUS_READ_ERROR;
	memcpy(out, s->d + s->at, len);
	s->at += len;
	return CAIRO_STATUS_SUCCESS;
}

static cairo_surface_t *load_png(const unsigned char *d, unsigned n)
{
	if (!n) return NULL;
	PngSrc src = { d, n, 0 };
	cairo_surface_t *im = cairo_image_surface_create_from_png_stream(png_read, &src);
	if (cairo_surface_status(im) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(im); return NULL; }
	return im;
}

/* 畫一張圖：腳底在 (gx, gy)，依姿勢做動作；fruit = 1 時才畫眨眼的眼皮（眼睛位置是柚子果圖上量出來的比例） */
static void draw_sprite(cairo_t *cr, cairo_surface_t *img, double scale, const RobotPose *p, double gx, double gy, double alpha_mul, int fruit, int posture)
{
	double carried = CLAMP(p->carried, 0, 1);
	double iw = cairo_image_surface_get_width(img), ih = cairo_image_surface_get_height(img);
	double sh = 1.22 * scale, k = MIN(sh / ih, 1.18 * scale / iw);   /* 橫的圖（躺著）以寬度為準 */
	double amt = CLAMP(p->walk_amt, 0, 1) * (1 - carried);
	if (posture) amt = 0;
	double step = fabs(sin(p->walk));
	double hop = step * 0.03 * scale * amt;                       /* 走路時一蹬一蹬（落地時略微壓扁） */
	double sway = sin(p->walk) * 0.035 * amt + (posture ? 0 : p->lean * 0.5 + p->head_roll * 0.5);
	/* 左右朝向：只翻面，不壓扁成細長（以前依走的方向縮放，上下走時會背對翻轉，很怪）；翻過去的那一瞬間才窄一下 */
	double face = posture ? 1 : (p->facing == 0 ? 1 : p->facing);
	double sx = face >= 0 ? MAX(face, 0.3) : -MAX(-face, 0.3);
	double lift = p->bob * scale + hop + carried * 0.07 * scale;
	double blink = 1 - 0.05 * (1 - CLAMP(p->eye_open, 0, 1)) - 0.015 * (1 - step) * amt;
	if (posture == POSTURE_SLEEP) { struct timespec ts; clock_gettime(CLOCK_MONOTONIC, &ts); blink = 1 + 0.012 * sin((ts.tv_sec + ts.tv_nsec / 1e9) * 1.7); }   /* 睡覺：輕輕起伏 */
	double talk = 1 + 0.02 * CLAMP(p->mouth, 0, 1);
	double alpha = alpha_mul;
	if (p->expr == 3 && !posture) { sway += 0.14; alpha *= 0.88; }
	if (p->expr == 1) lift += 0.012 * scale * (1 + sin(p->walk * 2));
	sway += carried * sin(p->walk * 3) * 0.10;
	cairo_save(cr);
	cairo_translate(cr, gx, gy - lift);
	cairo_rotate(cr, sway);
	cairo_scale(cr, k * sx, k * blink * talk);
	cairo_set_source_surface(cr, img, -iw / 2, -ih);
	cairo_paint_with_alpha(cr, alpha);
	double lid = p->expr == 3 ? 1 : 1 - CLAMP(p->eye_open, 0, 1);
	if (fruit && lid > 0.45) {
		static const double eyes[2][2] = { { 0.271, 0.391 }, { 0.569, 0.372 } };
		cairo_translate(cr, -iw / 2, -ih);
		for (int e = 0; e < 2; e++) {
			double ex = eyes[e][0] * iw, ey = eyes[e][1] * ih, er = iw * 0.082;
			cairo_pattern_t *g = cairo_pattern_create_radial(ex, ey, er * 0.2, ex, ey, er * 1.2);
			cairo_pattern_add_color_stop_rgba(g, 0, 0.80, 0.83, 0.31, alpha);
			cairo_pattern_add_color_stop_rgba(g, 0.6, 0.80, 0.83, 0.31, alpha);
			cairo_pattern_add_color_stop_rgba(g, 1, 0.80, 0.83, 0.31, 0);
			cairo_set_source(cr, g);
			cairo_arc(cr, ex, ey, er * 1.2, 0, 2 * M_PI);
			cairo_fill(cr);
			cairo_pattern_destroy(g);
			cairo_set_source_rgba(cr, 0.24, 0.17, 0.08, alpha);
			cairo_set_line_width(cr, iw * 0.014);
			cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
			cairo_arc(cr, ex, ey - er * 0.45, er * 0.8, 0.2 * M_PI, 0.8 * M_PI);
			cairo_stroke(cr);
		}
	}
	cairo_restore(cr);
}

/* 某個階段（1..3）、某個姿勢實際用的圖：沒有那張圖就沿用站姿，站姿沒有就沿用前一階段的 */
static cairo_surface_t *stage_img_p(int stage, int posture)
{
	static cairo_surface_t *img[4], *sit[4], *sleep[4];
	static int loaded;
	if (!loaded) {
		loaded = 1;
		if (&mascot_png_len && mascot_png) img[1] = load_png(mascot_png, mascot_png_len);
		if (&mascot_girl_png_len && mascot_girl_png) img[2] = load_png(mascot_girl_png, mascot_girl_png_len);
		if (&mascot_woman_png_len && mascot_woman_png) img[3] = load_png(mascot_woman_png, mascot_woman_png_len);
		if (&mascot_woman_sit_png_len && mascot_woman_sit_png) sit[3] = load_png(mascot_woman_sit_png, mascot_woman_sit_png_len);
		if (&mascot_woman_sleep_png_len && mascot_woman_sleep_png) sleep[3] = load_png(mascot_woman_sleep_png, mascot_woman_sleep_png_len);
		if (&mascot_girl_sleep_png_len && mascot_girl_sleep_png) sleep[2] = load_png(mascot_girl_sleep_png, mascot_girl_sleep_png_len);
	}
	if (stage < 1) stage = 1;
	if (stage > 3) stage = 3;
	if (posture == POSTURE_SIT && sit[stage]) return sit[stage];
	if (posture == POSTURE_SLEEP && sleep[stage]) return sleep[stage];
	for (int s = stage; s >= 1; s--) if (img[s]) return img[s];
	return NULL;
}
static cairo_surface_t *stage_img(int stage) { return stage_img_p(stage, POSTURE_STAND); }
int robot_has_sitseq(int stage);
int robot_has_sleepseq(int stage);
int robot_has_posture(int stage, int posture) { return stage_img_p(stage, posture) != stage_img_p(stage, POSTURE_STAND) || (posture == POSTURE_SIT && robot_has_sitseq(stage)) || (posture == POSTURE_SLEEP && robot_has_sleepseq(stage)); }

/* 逐格的走路圖：橫排 ROBOT_WALK_FRAMES 格，朝右走，每格等寬、人物的身體中心在格子正中間、腳底貼著格子下緣 */
static cairo_surface_t *stage_walk(int stage)
{
	static cairo_surface_t *walk[4];
	static int loaded;
	if (!loaded) {
		loaded = 1;
		if (&mascot_walk_girl_png_len && mascot_walk_girl_png) walk[2] = load_png(mascot_walk_girl_png, mascot_walk_girl_png_len);
	}
	return stage >= 1 && stage <= 3 ? walk[stage] : NULL;
}
int robot_has_walk(int stage) { return stage == 2 && &mascot_walk_girl_png_len && mascot_walk_girl_png_len > 0; }   /* 只看資料有沒有，不解碼（解碼要等真的用到） */

/* 慢慢坐下去：橫排 ROBOT_WALK_FRAMES 格，第一格接近走路的姿勢、最後一格是坐著，格式同走路圖 */
static cairo_surface_t *stage_sitseq(int stage)
{
	static cairo_surface_t *sq[4];
	static int loaded;
	if (!loaded) {
		loaded = 1;
		if (&mascot_sitdown_girl_png_len && mascot_sitdown_girl_png) sq[2] = load_png(mascot_sitdown_girl_png, mascot_sitdown_girl_png_len);
	}
	return stage >= 1 && stage <= 3 ? sq[stage] : NULL;
}
int robot_has_sitseq(int stage) { return stage == 2 && &mascot_sitdown_girl_png_len && mascot_sitdown_girl_png_len > 0; }

/* 坐著→躺下睡著：格式同坐下分鏡，只是格子比較寬；人物大小跟坐下分鏡一致（同樣的高度基準 560） */
static cairo_surface_t *stage_sleepseq(int stage)
{
	static cairo_surface_t *ss[4];
	static int loaded;
	if (!loaded) {
		loaded = 1;
		if (&mascot_sleepdown_girl_png_len && mascot_sleepdown_girl_png) ss[2] = load_png(mascot_sleepdown_girl_png, mascot_sleepdown_girl_png_len);
	}
	return stage >= 1 && stage <= 3 ? ss[stage] : NULL;
}
int robot_has_sleepseq(int stage) { return stage == 2 && &mascot_sleepdown_girl_png_len && mascot_sleepdown_girl_png_len > 0; }

/* 縮好的格子快取：大圖每一格都縮小重畫很花時間，同一個大小、同一格、同一個朝向只縮一次，之後原樣貼上 */
typedef struct { cairo_surface_t *sheet; int frame, kq, flip; cairo_surface_t *img; double ox, oy; } CellCache;
static CellCache cell_cache[48];
static int cell_next;

static cairo_surface_t *cell_scaled(cairo_surface_t *sheet, int frame, double k, int flip, double *ox, double *oy)
{
	int kq = (int)lround(k * 500);   /* 縮放量化到 0.2%，走動時小幅變化不用重做 */
	if (kq < 1) kq = 1;
	for (int i = 0; i < 48; i++) {
		CellCache *c = &cell_cache[i];
		if (c->img && c->sheet == sheet && c->frame == frame && c->kq == kq && c->flip == flip) { *ox = c->ox; *oy = c->oy; return c->img; }
	}
	double kk = kq / 500.0;
	double ww = cairo_image_surface_get_width(sheet), wh = cairo_image_surface_get_height(sheet), cw = ww / ROBOT_WALK_FRAMES;
	int w = (int)ceil(cw * kk) + 2, h = (int)ceil(wh * kk) + 2;
	cairo_surface_t *im = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
	cairo_t *c2 = cairo_create(im);
	/* 原點放在腳底中間：(w/2, h-1) */
	cairo_translate(c2, w / 2.0, h - 1);
	cairo_scale(c2, kk * (flip ? -1 : 1), kk);
	cairo_rectangle(c2, -cw / 2, -wh, cw, wh);
	cairo_clip(c2);
	cairo_set_source_surface(c2, sheet, -cw / 2 - frame * cw, -wh);
	cairo_paint(c2);
	cairo_destroy(c2);
	cairo_surface_flush(im);
	CellCache *c = &cell_cache[cell_next];
	cell_next = (cell_next + 1) % 48;
	if (c->img) cairo_surface_destroy(c->img);
	*c = (CellCache){ sheet, frame, kq, flip, im, w / 2.0, h - 1.0 };
	*ox = c->ox; *oy = c->oy;
	return im;
}

/* 畫橫排圖的某一格（腳底在 gx、gy；face：1 朝右、-1 朝左） */
static void draw_cell(cairo_t *cr, cairo_surface_t *sheet, int frame, double scale, double gx, double gy, double alpha, double face)
{
	double wh = cairo_image_surface_get_height(sheet), k = 1.22 * scale / wh;
	double sx = face >= 0 ? MAX(face, 0.3) : -MAX(-face, 0.3);
	if (fabs(sx) >= 0.999) {   /* 一般情況：貼縮好的格子 */
		double ox, oy;
		cairo_surface_t *im = cell_scaled(sheet, frame, k, sx < 0, &ox, &oy);
		cairo_set_source_surface(cr, im, round(gx - ox), round(gy - oy));
		cairo_paint_with_alpha(cr, alpha);
		return;
	}
	double ww = cairo_image_surface_get_width(sheet), cw = ww / ROBOT_WALK_FRAMES;   /* 轉身的瞬間才用即時縮放 */
	cairo_save(cr);
	cairo_translate(cr, gx, gy);
	cairo_scale(cr, k * sx, k);
	cairo_rectangle(cr, -cw / 2, -wh, cw, wh);
	cairo_clip(cr);
	cairo_set_source_surface(cr, sheet, -cw / 2 - frame * cw, -wh);
	cairo_paint_with_alpha(cr, alpha);
	cairo_restore(cr);
}

int robot_stage_changes(int from, int to) { return stage_img(from) != stage_img(to); }

static void render_mascot(cairo_surface_t *dst, double scale, const RobotPose *p)
{
	int w = ROBOT_W(scale), h = ROBOT_H(scale);
	cairo_t *cr = cairo_create(dst);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	double gx = w / 2.0, gy = h * 0.94, carried = CLAMP(p->carried, 0, 1);
	if (robot_shadow) {
		double rx = scale * (0.30 - 0.08 * carried), ry = rx * 0.32;
		cairo_pattern_t *g = cairo_pattern_create_radial(gx, gy, 0, gx, gy, 1);
		cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, 0.30 - 0.15 * carried);
		cairo_pattern_add_color_stop_rgba(g, 0.6, 0, 0, 0, 0.16 - 0.08 * carried);
		cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 0);
		cairo_save(cr);
		cairo_translate(cr, gx, gy);
		cairo_scale(cr, rx, ry);
		cairo_set_source(cr, g);
		cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
		cairo_fill(cr);
		cairo_restore(cr);
		cairo_pattern_destroy(g);
	}
	cairo_surface_t *ssq = (p->posture == POSTURE_SLEEP || p->posture_from == POSTURE_SLEEP) ? stage_sleepseq(p->mascot) : NULL;
	if (ssq && p->mascot_grow >= 1 && (p->posture == POSTURE_SLEEP || p->posture_from == POSTURE_SLEEP) && p->carried < 0.3) {
		double face = p->facing == 0 ? 1 : -p->facing, m = CLAMP(p->posture_mix, 0, 1);
		int last = ROBOT_WALK_FRAMES - 1;
		if (p->posture == POSTURE_SLEEP && (m >= 1 || p->posture_from != POSTURE_SIT)) draw_cell(cr, ssq, last, scale, gx, gy, 1, face);   /* 睡著 */
		else {   /* 坐→躺下：第 0 格→最後一格；起來：反過來 */
			double pos = (p->posture == POSTURE_SLEEP ? m : 1 - m) * last;
			int f0 = (int)pos, f1 = f0 < last ? f0 + 1 : last;
			double t = 0;   /* 直接切格 */
			draw_cell(cr, ssq, f0, scale, gx, gy, 1, face);
			if (t > 0.02) draw_cell(cr, ssq, f1, scale, gx, gy, t, face);
		}
		cairo_destroy(cr);
		cairo_surface_flush(dst);
		cairo_surface_mark_dirty(dst);
		return;
	}
	cairo_surface_t *sq = (p->posture == POSTURE_SIT || p->posture_from == POSTURE_SIT) ? stage_sitseq(p->mascot) : NULL;
	if (sq && p->mascot_grow >= 1 && (p->posture == POSTURE_SIT || p->posture_from == POSTURE_SIT) && p->carried < 0.3) {
		double face = p->facing == 0 ? 1 : -p->facing, m = CLAMP(p->posture_mix, 0, 1);
		int last = ROBOT_WALK_FRAMES - 1;
		if (p->posture == POSTURE_SIT && m >= 1) draw_cell(cr, sq, last, scale, gx, gy, 1, face);   /* 坐著 */
		else if (p->posture == POSTURE_SIT || p->posture == POSTURE_STAND) {
			/* 坐下：第 0 格→最後一格；站起來：反過來。開頭先從站姿淡入第一格 */
			double pos = (p->posture == POSTURE_SIT ? m : 1 - m) * last;
			int f0 = (int)pos, f1 = f0 < last ? f0 + 1 : last;
			double t = 0;   /* 直接切格，不疊影 */
			cairo_surface_t *st = stage_img(p->mascot);
			double lead = 1;
			if (st && lead < 1) {
				double sw = cairo_image_surface_get_width(st), sh = cairo_image_surface_get_height(st), kk = MIN(1.22 * scale / sh, 1.18 * scale / sw);
				cairo_save(cr); cairo_translate(cr, gx, gy); cairo_scale(cr, kk * (face >= 0 ? -1 : 1), kk); cairo_set_source_surface(cr, st, -sw / 2, -sh); cairo_paint_with_alpha(cr, 1 - lead); cairo_restore(cr);
			}
			draw_cell(cr, sq, f0, scale, gx, gy, lead < 1 ? lead : 1, face);
			if (t > 0.02) draw_cell(cr, sq, f1, scale, gx, gy, t, face);
		} else {   /* 坐著→睡（單張睡姿）：直接換 */
			cairo_surface_t *sl = stage_img_p(p->mascot, p->posture);
			if (m < 0.5) draw_cell(cr, sq, last, scale, gx, gy, 1, face);
			else if (sl) { double sw = cairo_image_surface_get_width(sl), sh = cairo_image_surface_get_height(sl), kk = MIN(1.22 * scale / sh, 1.18 * scale / sw); cairo_save(cr); cairo_translate(cr, gx, gy); cairo_scale(cr, kk, kk); cairo_set_source_surface(cr, sl, -sw / 2, -sh); cairo_paint_with_alpha(cr, 1); cairo_restore(cr); }
		}
		cairo_destroy(cr);
		cairo_surface_flush(dst);
		cairo_surface_mark_dirty(dst);
		return;
	}
	cairo_surface_t *wk = (p->posture == POSTURE_STAND && p->walk_amt > 0.25) ? stage_walk(p->mascot) : NULL;
	if (wk && p->posture == POSTURE_STAND && p->walk_amt > 0.25 && p->carried < 0.3 && (p->mascot_from == 0 || p->mascot_from == p->mascot || p->mascot_grow >= 1)) {
		/* 走路：依走過的距離播放這一輪的格子，相鄰兩格交叉淡入（不然每秒只有五六格會一跳一跳）；朝前進的那一側 */
		double ww = cairo_image_surface_get_width(wk), cw = ww / ROBOT_WALK_FRAMES;
		double ph = p->walk / (2 * M_PI) * ROBOT_WALK_FRAMES;       /* walk 相位已經是「走過的距離 ÷ 步幅」（pet.c 算的），一輪 = 2π */
		ph -= floor(ph / ROBOT_WALK_FRAMES) * ROBOT_WALK_FRAMES;
		int f0 = (int)ph % ROBOT_WALK_FRAMES, f1 = (f0 + 1) % ROBOT_WALK_FRAMES;
		double t = ph - floor(ph);
		t = 0;                                                         /* 直接切格：淡入會看到兩雙腿疊在一起（像殘影） */
		double face = p->facing == 0 ? 1 : -p->facing;               /* facing：站姿圖的朝向；走路的圖朝右，所以相反 */
		double sx = face >= 0 ? MAX(face, 0.3) : -MAX(-face, 0.3);
		double hop = fabs(sin(p->walk / 3)) * 0.01 * scale;
		(void)f1; (void)t; (void)cw; (void)ww; (void)sx;
		draw_cell(cr, wk, f0, scale, gx, gy - p->bob * scale - hop, 1, face);
		cairo_destroy(cr);
		cairo_surface_flush(dst);
		cairo_surface_mark_dirty(dst);
		return;
	}
	cairo_surface_t *to_img = stage_img_p(p->mascot, p->posture), *from_img = stage_img(p->mascot_from ? p->mascot_from : p->mascot);
	if (stage_img(p->mascot) != from_img && p->mascot_grow < 1) {
		/* 長大的過渡：前一階段漸漸淡出、新的漸漸出現，中間輕輕彈一下 */
		cairo_surface_t *new_img = stage_img(p->mascot);
		double g = CLAMP(p->mascot_grow, 0, 1), pop = 1 + 0.10 * sin(g * M_PI);
		cairo_save(cr);
		cairo_translate(cr, gx, gy);
		cairo_scale(cr, pop, pop);
		cairo_translate(cr, -gx, -gy);
		draw_sprite(cr, from_img, scale, p, gx, gy, 1 - g, from_img == stage_img(1), 0);
		draw_sprite(cr, new_img, scale, p, gx, gy, g, new_img == stage_img(1), 0);
		cairo_restore(cr);
	} else if (to_img) {
		cairo_surface_t *pre = stage_img_p(p->mascot, p->posture_from);
		double m = CLAMP(p->posture_mix, 0, 1);
		if (pre && pre != to_img && m < 1) {   /* 站↔坐↔躺：交叉淡入淡出 */
			draw_sprite(cr, pre, scale, p, gx, gy, 1 - m, pre == stage_img(1), p->posture_from);
			draw_sprite(cr, to_img, scale, p, gx, gy, m, to_img == stage_img(1), p->posture);
		} else draw_sprite(cr, to_img, scale, p, gx, gy, 1, to_img == stage_img(1), p->posture);
	}
	cairo_destroy(cr);
	cairo_surface_flush(dst);
	cairo_surface_mark_dirty(dst);
}

void robot_render(cairo_surface_t *dst, double scale, const RobotPose *p)
{
	robot_mascot = p->mascot;
	if (p->mascot) { render_mascot(dst, scale, p); return; }
	int w = ROBOT_W(scale), h = ROBOT_H(scale);
	W2 = w * SS; H2 = h * SS;
	int n = W2 * H2;
	static int lastW2 = -1, lastH2 = -1;
	if (n > bufcap) {
		bufcap = n;
		zbuf = realloc(zbuf, (size_t)n * sizeof *zbuf);
		cbuf = realloc(cbuf, (size_t)n * sizeof *cbuf);
		idbuf = realloc(idbuf, (size_t)n);
		cov = realloc(cov, (size_t)n);
		edge = realloc(edge, (size_t)n);
	}
	if (W2 != lastW2 || H2 != lastH2) {   /* 大小變了：整個清掉 */
		for (int i = 0; i < n; i++) zbuf[i] = 1e9f;
		memset(cov, 0, (size_t)n);
		memset(edge, 0, (size_t)n);
		lastW2 = W2; lastH2 = H2;
	} else if (bx1 >= bx0) {             /* 只清上一格畫到的範圍（其他地方本來就是空的） */
		for (int y = by0; y <= by1; y++) {
			int i = y * W2 + bx0, len = bx1 - bx0 + 1;
			for (int k = 0; k < len; k++) zbuf[i + k] = 1e9f;
			memset(cov + i, 0, (size_t)len);
			memset(edge + i, 0, (size_t)len);
		}
	}
	bx0 = W2; by0 = H2; bx1 = -1; by1 = -1;

	setup_camera(scale, w, h);
	build(p);

	V3 light = vnorm(v3(-0.35, 0.8, 0.65));
	for (int t = 0; t < ntris; t++) {
		Tri *T = &tris[t];
		V3 a = m_apply(&view, T->a), b = m_apply(&view, T->b), c = m_apply(&view, T->c);
		V3 nrm = vnorm(vcross(vsub(b, a), vsub(c, a)));
		if (nrm.z <= 0) continue;   /* 背面 */
		unsigned col = T->color;
		if (!T->emissive) {
			double d = vdot(nrm, light);
			double k = d > 0.42 ? 1.0 : d > -0.05 ? 0.84 : 0.66;
			col = shade(col, k);
		} else if (T->id == ID_SCREEN) {
			col = shade(col, 1.0);
		}
		double x0, y0, x1, y1, x2, y2;
		project(a, &x0, &y0); project(b, &x1, &y1); project(c, &x2, &y2);
		raster(x0, y0, -a.z, x1, y1, -b.z, x2, y2, -c.z, col, T->id);
	}

	/* 輪廓線：輪廓邊、深度跳變、不同部位相鄰（只看畫到的範圍） */
	for (int y = by0; y <= by1; y++)
		for (int x = bx0; x <= bx1; x++) {
			int i = y * W2 + x;
			if (!cov[i]) continue;
			static const int dx[4] = { 1, -1, 0, 0 }, dy[4] = { 0, 0, 1, -1 };
			for (int k = 0; k < 4; k++) {
				int nx = x + dx[k], ny = y + dy[k];
				if (nx < 0 || ny < 0 || nx >= W2 || ny >= H2) { edge[i] = 1; break; }
				int j = ny * W2 + nx;
				if (!cov[j]) { edge[i] = 1; break; }
				if (zbuf[j] - zbuf[i] > 0.05f) { edge[i] = 1; break; }
				/* 臉上的東西之間不畫線（眼睛、嘴巴就是平貼的圖案） */
				int fi = idbuf[i] >= ID_SCREEN && idbuf[i] <= ID_EYE, fj = idbuf[j] >= ID_SCREEN && idbuf[j] <= ID_EYE;
				int face_i = fi || idbuf[i] == ID_MOUTH || idbuf[i] == ID_CHEEK, face_j = fj || idbuf[j] == ID_MOUTH || idbuf[j] == ID_CHEEK;
				if (face_i && face_j) continue;
				if (idbuf[j] != idbuf[i] && zbuf[i] <= zbuf[j] && !(face_i && idbuf[j] == ID_HEAD) && !(idbuf[i] == ID_CHEST && idbuf[j] == ID_BODY)) { edge[i] = 1; break; }
			}
		}

	/* 畫陰影，然後把超取樣結果縮小疊上去 */
	cairo_t *cr = cairo_create(dst);
	cairo_set_operator(cr, CAIRO_OPERATOR_CLEAR);
	cairo_paint(cr);
	cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
	if (robot_shadow) {
		double gx, gy;
		robot_ground(scale, &gx, &gy);
		double carried = CLAMP(p->carried, 0, 1);
		double rx = scale * (0.30 - 0.08 * carried), ry = rx * 0.32;
		cairo_pattern_t *g = cairo_pattern_create_radial(gx, gy, 0, gx, gy, 1);
		cairo_pattern_add_color_stop_rgba(g, 0, 0, 0, 0, 0.30 - 0.15 * carried);
		cairo_pattern_add_color_stop_rgba(g, 0.6, 0, 0, 0, 0.16 - 0.08 * carried);
		cairo_pattern_add_color_stop_rgba(g, 1, 0, 0, 0, 0);
		cairo_save(cr);
		cairo_translate(cr, gx, gy);
		cairo_scale(cr, rx, ry);
		cairo_set_source(cr, g);
		cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
		cairo_fill(cr);
		cairo_restore(cr);
		cairo_pattern_destroy(g);
	}
	cairo_destroy(cr);
	cairo_surface_flush(dst);

	uint32_t *px = (uint32_t *)cairo_image_surface_get_data(dst);
	int stride = cairo_image_surface_get_stride(dst) / 4;
	for (int y = MAX(by0 / SS, 0); y <= MIN(by1 / SS, h - 1); y++)
		for (int x = MAX(bx0 / SS, 0); x <= MIN(bx1 / SS, w - 1); x++) {
			int r = 0, g = 0, b = 0, a = 0;
			for (int sy = 0; sy < SS; sy++)
				for (int sx = 0; sx < SS; sx++) {
					int i = (y * SS + sy) * W2 + x * SS + sx;
					if (!cov[i]) continue;
					unsigned c = edge[i] ? C_OUTLINE : cbuf[i];
					r += (c >> 16) & 255; g += (c >> 8) & 255; b += c & 255; a++;
				}
			if (!a) continue;
			/* 預乘：平均後再疊到陰影上 */
			int A = a * 255 / (SS * SS);
			r /= SS * SS; g /= SS * SS; b /= SS * SS;
			uint32_t d = px[y * stride + x];
			int da = (int)(d >> 24), dr = (int)((d >> 16) & 255), dg = (int)((d >> 8) & 255), db = (int)(d & 255);
			int oa = A + da * (255 - A) / 255;
			int or_ = r + dr * (255 - A) / 255, og = g + dg * (255 - A) / 255, ob = b + db * (255 - A) / 255;
			px[y * stride + x] = (uint32_t)oa << 24 | (uint32_t)MIN(or_, 255) << 16 | (uint32_t)MIN(og, 255) << 8 | (uint32_t)MIN(ob, 255);
		}
	cairo_surface_mark_dirty(dst);
}
