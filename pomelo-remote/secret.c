/* SPDX-License-Identifier: GPL-3.0-or-later */
/* secret.c — 把遠端電腦的密碼存進鑰匙圈（被 pomelo-remote.c #include）
 *
 * 走 freedesktop 的 Secret Service（org.freedesktop.secrets），所以 pomelo-keyring、gnome-keyring、KWallet 都能用。
 * 只用 libdbus，用「plain」工作階段（資料只在本機的 session bus 上走，不經過網路）。
 * 鑰匙圈不在、鎖著或使用者拒絕時安靜地失敗，程式就改成每次都問密碼。
 */
#include <dbus/dbus.h>

#define SS_BUS  "org.freedesktop.secrets"
#define SS_PATH "/org/freedesktop/secrets"
#define SS_SVC  "org.freedesktop.Secret.Service"
#define SS_ITEM "org.freedesktop.Secret.Item"
#define SS_PROMPT "org.freedesktop.Secret.Prompt"
#define SS_APP  "pomelo-remote"

static DBusConnection *ss_bus;
static char ss_session[256];

/* 送出方法呼叫並等回覆；失敗回傳 NULL。m 會被釋放 */
static DBusMessage *ss_call(DBusMessage *m)
{
	if (!m) return NULL;
	DBusError err;
	dbus_error_init(&err);
	const char *member = dbus_message_get_member(m);
	DBusMessage *r = dbus_connection_send_with_reply_and_block(ss_bus, m, 5000, &err);
	dbus_message_unref(m);
	if (!r) {
		if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "keyring: %s: %s: %s\n", member, err.name ? err.name : "?", err.message ? err.message : "");
		dbus_error_free(&err);
		return NULL;
	}
	if (dbus_message_get_type(r) == DBUS_MESSAGE_TYPE_ERROR) {
		if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "keyring: %s: %s\n", member, dbus_message_get_error_name(r));
		dbus_message_unref(r);
		return NULL;
	}
	return r;
}

static int ss_open(void)
{
	if (ss_bus) return 1;
	DBusError err;
	dbus_error_init(&err);
	ss_bus = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
	if (!ss_bus) { dbus_error_free(&err); return 0; }
	dbus_connection_set_exit_on_disconnect(ss_bus, FALSE);
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, SS_PATH, SS_SVC, "OpenSession");
	const char *alg = "plain", *empty = "";
	DBusMessageIter it, v;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_STRING, &alg);
	dbus_message_iter_open_container(&it, DBUS_TYPE_VARIANT, "s", &v);
	dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &empty);
	dbus_message_iter_close_container(&it, &v);
	DBusMessage *r = ss_call(m);
	if (!r) goto fail;
	DBusMessageIter ri;
	if (!dbus_message_iter_init(r, &ri) || !dbus_message_iter_next(&ri) ||
	    dbus_message_iter_get_arg_type(&ri) != DBUS_TYPE_OBJECT_PATH) { dbus_message_unref(r); goto fail; }
	const char *p;
	dbus_message_iter_get_basic(&ri, &p);
	snprintf(ss_session, sizeof ss_session, "%s", p);
	dbus_message_unref(r);
	return 1;
fail:
	dbus_connection_close(ss_bus);
	dbus_connection_unref(ss_bus);
	ss_bus = NULL;
	return 0;
}

/* 鑰匙圈在不在（存密碼的開關要不要顯示） */
static int secret_available(void) { return ss_open(); }

static void ss_append_attrs(DBusMessageIter *it, const char *host, const char *user)
{
	DBusMessageIter a, e;
	const char *k[3] = { "app", "host", "user" }, *v[3] = { SS_APP, host, user ? user : "" };
	dbus_message_iter_open_container(it, DBUS_TYPE_ARRAY, "{ss}", &a);
	for (int i = 0; i < 3; i++) {
		dbus_message_iter_open_container(&a, DBUS_TYPE_DICT_ENTRY, NULL, &e);
		dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k[i]);
		dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &v[i]);
		dbus_message_iter_close_container(&a, &e);
	}
	dbus_message_iter_close_container(it, &a);
}

/* 鑰匙圈要使用者確認（解鎖）時：叫出它的提示視窗，等結果 */
static int ss_prompt(const char *path)
{
	if (!path || !strcmp(path, "/")) return 1;
	dbus_bus_add_match(ss_bus, "type='signal',interface='" SS_PROMPT "',member='Completed'", NULL);
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, path, SS_PROMPT, "Prompt");
	const char *wid = "";
	dbus_message_append_args(m, DBUS_TYPE_STRING, &wid, DBUS_TYPE_INVALID);
	DBusMessage *r = ss_call(m);
	if (!r) return 0;
	dbus_message_unref(r);
	int ok = 0;
	long until = pm_now_ms() + 120000;
	while (pm_now_ms() < until) {
		if (!dbus_connection_read_write(ss_bus, 200)) break;
		DBusMessage *s;
		while ((s = dbus_connection_pop_message(ss_bus))) {
			if (dbus_message_is_signal(s, SS_PROMPT, "Completed") && !strcmp(dbus_message_get_path(s), path)) {
				dbus_bool_t dismissed = TRUE;
				DBusMessageIter it;
				if (dbus_message_iter_init(s, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_BOOLEAN)
					dbus_message_iter_get_basic(&it, &dismissed);
				ok = !dismissed;
				dbus_message_unref(s);
				goto done;
			}
			dbus_message_unref(s);
		}
	}
done:
	dbus_bus_remove_match(ss_bus, "type='signal',interface='" SS_PROMPT "',member='Completed'", NULL);
	return ok;
}

/* 讀出 ao 陣列的第一個路徑 */
static int ss_first_path(DBusMessageIter *it, char *out, size_t n)
{
	if (dbus_message_iter_get_arg_type(it) != DBUS_TYPE_ARRAY) return 0;
	DBusMessageIter a;
	dbus_message_iter_recurse(it, &a);
	if (dbus_message_iter_get_arg_type(&a) != DBUS_TYPE_OBJECT_PATH) return 0;
	const char *p;
	dbus_message_iter_get_basic(&a, &p);
	snprintf(out, n, "%s", p);
	return 1;
}

/* 解鎖一個物件（收藏或項目）；要的話會跳出鑰匙圈的提示視窗。成功回傳 1 */
static int ss_unlock(const char *path)
{
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, SS_PATH, SS_SVC, "Unlock");
	DBusMessageIter it, a;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "o", &a);
	dbus_message_iter_append_basic(&a, DBUS_TYPE_OBJECT_PATH, &path);
	dbus_message_iter_close_container(&it, &a);
	DBusMessage *r = ss_call(m);
	if (!r) return 0;
	char unlocked[256] = "", prompt[256] = "/";
	DBusMessageIter ri;
	if (dbus_message_iter_init(r, &ri)) {
		ss_first_path(&ri, unlocked, sizeof unlocked);
		if (dbus_message_iter_next(&ri) && dbus_message_iter_get_arg_type(&ri) == DBUS_TYPE_OBJECT_PATH) {
			const char *p;
			dbus_message_iter_get_basic(&ri, &p);
			snprintf(prompt, sizeof prompt, "%s", p);
		}
	}
	dbus_message_unref(r);
	if (unlocked[0]) return 1;
	return ss_prompt(prompt);
}

/* 找這台電腦＋使用者的密碼項目；鎖著的話先請鑰匙圈解鎖 */
static int ss_find(const char *host, const char *user, char *item, size_t n)
{
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, SS_PATH, SS_SVC, "SearchItems");
	DBusMessageIter it;
	dbus_message_iter_init_append(m, &it);
	ss_append_attrs(&it, host, user);
	DBusMessage *r = ss_call(m);
	if (!r) return 0;
	DBusMessageIter ri;
	char locked[256] = "";
	int found = 0;
	if (dbus_message_iter_init(r, &ri)) {
		found = ss_first_path(&ri, item, n);
		if (!found && dbus_message_iter_next(&ri)) found = ss_first_path(&ri, locked, sizeof locked) ? -1 : 0;
	}
	dbus_message_unref(r);
	if (found >= 0) return found;
	if (!ss_unlock(locked)) return 0;
	snprintf(item, n, "%s", locked);
	return 1;
}

/* 取回密碼；呼叫者要 free()。沒有就回傳 NULL */
static char *secret_lookup(const char *host, const char *user)
{
	if (!host || !*host || !ss_open()) return NULL;
	char item[256];
	if (!ss_find(host, user, item, sizeof item)) return NULL;
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, SS_PATH, SS_SVC, "GetSecrets");
	DBusMessageIter it, a;
	const char *ip = item, *sp = ss_session;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "o", &a);
	dbus_message_iter_append_basic(&a, DBUS_TYPE_OBJECT_PATH, &ip);
	dbus_message_iter_close_container(&it, &a);
	dbus_message_iter_append_basic(&it, DBUS_TYPE_OBJECT_PATH, &sp);
	DBusMessage *r = ss_call(m);
	if (!r) return NULL;
	/* a{o(oayays)}：取第一個項目的 value（第三個欄位） */
	char *out = NULL;
	DBusMessageIter ri, d, e, s, v;
	if (dbus_message_iter_init(r, &ri) && dbus_message_iter_get_arg_type(&ri) == DBUS_TYPE_ARRAY) {
		dbus_message_iter_recurse(&ri, &d);
		if (dbus_message_iter_get_arg_type(&d) == DBUS_TYPE_DICT_ENTRY) {
			dbus_message_iter_recurse(&d, &e);
			if (dbus_message_iter_next(&e) && dbus_message_iter_get_arg_type(&e) == DBUS_TYPE_STRUCT) {
				dbus_message_iter_recurse(&e, &s);
				if (dbus_message_iter_next(&s) && dbus_message_iter_next(&s) && dbus_message_iter_get_arg_type(&s) == DBUS_TYPE_ARRAY) {
					dbus_message_iter_recurse(&s, &v);
					const unsigned char *bytes = NULL;
					int len = 0;
					dbus_message_iter_get_fixed_array(&v, &bytes, &len);
					if (bytes && len >= 0) {
						out = malloc((size_t)len + 1);
						memcpy(out, bytes, (size_t)len);
						out[len] = 0;
					}
				}
			}
		}
	}
	dbus_message_unref(r);
	return out;
}

/* 存（或更新）密碼；成功回傳 1 */
static int secret_store(const char *host, const char *user, const char *password)
{
	if (!host || !*host || !password || !ss_open()) return 0;
	/* 預設的收藏（collection） */
	DBusMessage *m = dbus_message_new_method_call(SS_BUS, SS_PATH, SS_SVC, "ReadAlias");
	const char *alias = "default";
	dbus_message_append_args(m, DBUS_TYPE_STRING, &alias, DBUS_TYPE_INVALID);
	DBusMessage *r = ss_call(m);
	if (!r) return 0;
	char coll[256] = "/";
	DBusMessageIter ri;
	if (dbus_message_iter_init(r, &ri) && dbus_message_iter_get_arg_type(&ri) == DBUS_TYPE_OBJECT_PATH) {
		const char *p;
		dbus_message_iter_get_basic(&ri, &p);
		snprintf(coll, sizeof coll, "%s", p);
	}
	dbus_message_unref(r);
	if (getenv("POMELO_REMOTE_DEBUG")) fprintf(stderr, "keyring: default collection %s\n", coll);
	if (!strcmp(coll, "/")) return 0;
	if (!ss_unlock(coll)) return 0;   /* 收藏鎖著：先請鑰匙圈解鎖（會跳它的視窗） */

	char label[256];
	snprintf(label, sizeof label, "%s %s (%s)", _("遠端桌面"), host, user && *user ? user : "-");
	m = dbus_message_new_method_call(SS_BUS, coll, "org.freedesktop.Secret.Collection", "CreateItem");
	DBusMessageIter it, props, e, v, sec, arr;
	dbus_message_iter_init_append(m, &it);
	dbus_message_iter_open_container(&it, DBUS_TYPE_ARRAY, "{sv}", &props);
	const char *k1 = SS_ITEM ".Label", *k2 = SS_ITEM ".Attributes", *lp = label;
	dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, NULL, &e);
	dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k1);
	dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "s", &v);
	dbus_message_iter_append_basic(&v, DBUS_TYPE_STRING, &lp);
	dbus_message_iter_close_container(&e, &v);
	dbus_message_iter_close_container(&props, &e);
	dbus_message_iter_open_container(&props, DBUS_TYPE_DICT_ENTRY, NULL, &e);
	dbus_message_iter_append_basic(&e, DBUS_TYPE_STRING, &k2);
	dbus_message_iter_open_container(&e, DBUS_TYPE_VARIANT, "a{ss}", &v);
	ss_append_attrs(&v, host, user);
	dbus_message_iter_close_container(&e, &v);
	dbus_message_iter_close_container(&props, &e);
	dbus_message_iter_close_container(&it, &props);
	/* (oayays) secret */
	const char *sp = ss_session, *ct = "text/plain";
	dbus_message_iter_open_container(&it, DBUS_TYPE_STRUCT, NULL, &sec);
	dbus_message_iter_append_basic(&sec, DBUS_TYPE_OBJECT_PATH, &sp);
	dbus_message_iter_open_container(&sec, DBUS_TYPE_ARRAY, "y", &arr);
	dbus_message_iter_close_container(&sec, &arr);
	dbus_message_iter_open_container(&sec, DBUS_TYPE_ARRAY, "y", &arr);
	const unsigned char *pw = (const unsigned char *)password;
	dbus_message_iter_append_fixed_array(&arr, DBUS_TYPE_BYTE, &pw, (int)strlen(password));
	dbus_message_iter_close_container(&sec, &arr);
	dbus_message_iter_append_basic(&sec, DBUS_TYPE_STRING, &ct);
	dbus_message_iter_close_container(&it, &sec);
	dbus_bool_t replace = TRUE;
	dbus_message_iter_append_basic(&it, DBUS_TYPE_BOOLEAN, &replace);
	r = ss_call(m);
	if (!r) return 0;
	/* (o item, o prompt)：item 是 "/" 代表要先跳提示（例如收藏鎖著） */
	char item[256] = "/", prompt[256] = "/";
	if (dbus_message_iter_init(r, &ri) && dbus_message_iter_get_arg_type(&ri) == DBUS_TYPE_OBJECT_PATH) {
		const char *p;
		dbus_message_iter_get_basic(&ri, &p);
		snprintf(item, sizeof item, "%s", p);
		if (dbus_message_iter_next(&ri) && dbus_message_iter_get_arg_type(&ri) == DBUS_TYPE_OBJECT_PATH) {
			dbus_message_iter_get_basic(&ri, &p);
			snprintf(prompt, sizeof prompt, "%s", p);
		}
	}
	dbus_message_unref(r);
	if (!strcmp(item, "/")) return ss_prompt(prompt);
	return 1;
}

/* 刪掉存的密碼 */
static void secret_forget(const char *host, const char *user)
{
	if (!host || !*host || !ss_open()) return;
	char item[256];
	if (!ss_find(host, user, item, sizeof item)) return;
	DBusMessage *r = ss_call(dbus_message_new_method_call(SS_BUS, item, SS_ITEM, "Delete"));
	if (r) dbus_message_unref(r);
}
