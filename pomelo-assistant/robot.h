/* SPDX-License-Identifier: GPL-3.0-or-later */
/* robot.h — 小柚：Q 版 3D 機器人，純軟體繪製（不需要 OpenGL） */
#ifndef POMELO_ROBOT_H
#define POMELO_ROBOT_H
#include <cairo.h>

/* 配色：身體、手腳、腳、臉上的螢幕、臉頰、輪廓線（0xRRGGBB） */
typedef struct { unsigned body, limb, foot, screen, cheek, outline; } RobotSkin;

#define ROBOT_SKINS 6   /* 經典白、柚子黃、薄荷綠、櫻花粉、天空藍、太空黑 */
#define ROBOT_STYLES 10 /* 上面六種機器人配色，加上 6＝小柚（會長大）、7＝固定柚子果、8＝固定小女孩、9＝固定成年 */
#define ROBOT_GROW_AT 20   /* 對話累積到這麼多次，柚子果長成小女孩 */
#define ROBOT_GROW_AT2 50  /* 累積到這麼多次，再長成成年 */
/* 小柚（樣式 6）現在的階段：1 柚子果、2 小女孩、3 成年 */
#define ROBOT_STAGE(chats) ((chats) >= ROBOT_GROW_AT2 ? 3 : (chats) >= ROBOT_GROW_AT ? 2 : 1)

typedef struct {
	double yaw;                 /* 面向（弧度）：0 = 面對使用者，π = 背對 */
	double walk;                /* 走路相位（弧度，一直加） */
	double walk_amt;            /* 手腳擺動幅度 0..1（0 = 站著） */
	double bob;                 /* 整個身體上下（模型單位，約 0.01） */
	double lean;                /* 身體前傾（弧度） */
	double head_yaw, head_pitch, head_roll;
	double eye_open;            /* 0 閉 .. 1 全開 */
	double eye_dx, eye_dy;      /* 眼睛看的方向 -1..1 */
	double mouth;               /* 嘴巴張開 0..1 */
	double glow;                /* 天線亮度 0..1 */
	int    expr;                /* 0 普通、1 開心、2 想事情、3 睡著 */
	double arm_l, arm_r;        /* 手臂額外抬起（弧度，正 = 往前抬） */
	double carried;             /* 被抓起來 0..1 */
	unsigned accent;            /* 強調色 0xRRGGBB */
	RobotSkin skin;             /* 全 0 = 經典白 */
	int mascot;                 /* 0 = 3D 機器人；1 = 柚子果；2 = 小女孩；3 = 成年（要放在最後面：pet.c 用 offsetof 數前面的 double） */
	int mascot_from;            /* 過渡中：從哪一階段變過來（1..3）；沒有過渡時 = mascot */
	double mascot_grow;         /* 0..1：從 mascot_from 變成 mascot 的過渡（1 = 完全是 mascot） */
	int posture, posture_from;  /* 姿勢：0 站、1 坐、2 躺著睡（該階段沒有那張圖就沿用站姿）；posture_from 是過渡前的姿勢 */
	double posture_mix;         /* 0..1：從 posture_from 變成 posture 的過渡 */
	double facing;              /* 人物圖朝哪邊：1 原本的方向、-1 左右翻過來（走路時朝前進的那一側）；0 = 當成 1 */
} RobotPose;

/* 第 style 種配色（dark = 深色版本） */
void robot_skin(int style, int dark, RobotSkin *out);

/* 視窗大小與模型比例：scale = 模型 1 單位（約機器人身高）對應的像素 */
#define ROBOT_W(scale) ((int)((scale) * 1.25 + 0.5))
#define ROBOT_H(scale) ((int)((scale) * 1.45 + 0.5))

/* 把機器人（含腳下陰影）畫進 dst（ARGB32，大小 ROBOT_W×ROBOT_H，會先清空） */
void robot_render(cairo_surface_t *dst, double scale, const RobotPose *p);
/* 腳下的陰影（預設有）。桌面上的小柚沒有合成器、做不出半透明，陰影只會變成一塊閃動的深色，所以關掉 */
extern int robot_shadow;
/* 目前畫的是人物圖（robot_ground 要知道腳在哪裡；robot_render 會依 pose 設定，桌面上的小柚啟動時先設） */
extern int robot_mascot;
/* 兩個階段的圖不一樣嗎（缺圖時前後階段可能用同一張，就不用做過渡） */
int robot_stage_changes(int from, int to);
/* 這個階段（1..3）有沒有這個姿勢（1 坐、2 睡）的圖 */
int robot_has_posture(int stage, int posture);
/* 這個階段有沒有逐格的走路圖（有的話走路時一格一格播放，腿真的會邁步） */
int robot_has_walk(int stage);
#define ROBOT_WALK_FRAMES 8
/* 這個階段有沒有「慢慢坐下去」的逐格圖（有的話站↔坐會一格一格播放，坐著時停在最後一格；格數同 ROBOT_WALK_FRAMES） */
int robot_has_sitseq(int stage);
/* 這個階段有沒有「坐著→躺下睡著」的逐格圖（第一格是坐著、最後一格是睡著；格數同 ROBOT_WALK_FRAMES，格子比較寬） */
int robot_has_sleepseq(int stage);
enum { POSTURE_STAND, POSTURE_SIT, POSTURE_SLEEP };

/* 腳底在 dst 裡的位置（讓視窗知道「站在哪裡」） */
void robot_ground(double scale, double *x, double *y);

#endif
