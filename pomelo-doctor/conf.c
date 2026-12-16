/* SPDX-License-Identifier: GPL-3.0-or-later */
/* conf.c — 設定（~/.config/pomelo/settings.conf 的 doctor.* 鍵；跟其他 Pomelo 程式一樣由 pm_conf 讀寫） */
#include "doctor.h"
#include <pomelo.h>

void dr_conf_load(DrConf *c)
{
	dr_conf_default(c);
	pm_conf_load();
	c->interval = CLAMP(pm_conf_int("doctor.interval", c->interval), 0, 2);
	c->keep_days = CLAMP(pm_conf_int("doctor.keep_days", c->keep_days), 7, 3650);
	c->max_kb = CLAMP(pm_conf_int("doctor.max_kb", c->max_kb), 256, 262144);
	c->notify = pm_conf_int("doctor.notify", c->notify) ? 1 : 0;
	c->names = pm_conf_int("doctor.names", c->names) ? 1 : 0;
	c->check_days = CLAMP(pm_conf_int("doctor.check_days", c->check_days), 0, 90);
}

void dr_conf_save(const DrConf *c)
{
	pm_conf_set_int("doctor.interval", c->interval);
	pm_conf_set_int("doctor.keep_days", c->keep_days);
	pm_conf_set_int("doctor.max_kb", c->max_kb);
	pm_conf_set_int("doctor.notify", c->notify);
	pm_conf_set_int("doctor.names", c->names);
	pm_conf_set_int("doctor.check_days", c->check_days);
}
