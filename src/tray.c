/* tray.c — 系统托盘：StatusNotifierItem + DBusMenu（IO 层）
 *
 * 传输层用 dlopen("libsystemd.so.0") 的 sd-bus —— 编译期零依赖。
 * 序列化由 sd-bus 按签名串完成（本机 libdbus-1.16 的迭代器对
 * 「变体内结构体」等嵌套形态有写入缺陷，因此不采用 libdbus）。
 *
 *   /StatusNotifierItem  org.kde.StatusNotifierItem：图标三态、悬停提示、左键=设置
 *   /MenuBar             com.canonical.dbusmenu：右键菜单（7 项）
 * deepin 的 dde-dock 侧由 org.kde.StatusNotifierWatcher 接收注册。
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include "icons_gen.h"

#include <dlfcn.h>
#include <errno.h>
#include <stdarg.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

typedef struct sd_bus sd_bus;
typedef struct sd_bus_message sd_bus_message;
typedef struct sd_bus_slot sd_bus_slot;
typedef struct sd_bus sd_bus_error;      /* 仅占位：始终传 NULL */
typedef struct sd_bus sd_bus_creds;

/* 名称替换已存在（与 DBUS_NAME_FLAG_REPLACE_EXISTING 同值） */
#define MKC_NAME_REPLACE_EXISTING 1u

#define S(ret, name, args) ret (*name) args;
typedef struct sdbus_api {
#include "systemd_syms.inc"
} sdbus_api;
#undef S

static sdbus_api sb;
static bool sb_ok;

static bool sdbus_syms_load(void)
{
	if (sb_ok) return true;
	void *h = dlopen("libsystemd.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (!h) h = dlopen("libsystemd.so", RTLD_LAZY | RTLD_LOCAL);
	if (!h) return false;
#define S(ret, name, args) \
	if (!(sb.name = dlsym(h, #name))) { mkc_log("libsystemd 缺符号：%s", #name); return false; }
#include "systemd_syms.inc"
#undef S
	sb_ok = true;
	return true;
}

/* ---------- 托盘状态 ---------- */

typedef struct menu_item_def {
	int  id;
	const char *label;      /* NULL = 分隔线 */
	bool toggle;
	bool checked;
} menu_item_def;

struct mkc_tray {
	sd_bus *bus;
	int  fd;
	char bus_name[80];
	bool registered;
	long next_register_ms;

	char icon[80];
	char tip_title[160];
	char tip_body[256];
	bool passive;                 /* Status=Passive：dock 隐藏图标 */
	uint32_t layout_rev;
	menu_item_def menu[MKC_MENU_ITEMS];

	mkc_tray_cbs cbs;
};

static void menu_defaults(mkc_tray *t)
{
	static const menu_item_def def[MKC_MENU_ITEMS] = {
		{ MKC_MENU_ENABLE, "启用鼠标控制",              true,  true  },
		{ MKC_MENU_IGNORE, "忽略 Num Lock（强制控制）",  true,  false },
		{ MKC_MENU_SEP1,   NULL,                        false, false },
		{ MKC_MENU_SETUP,  "设置…",                     false, false },
		{ MKC_MENU_HELP,   "使用说明",                  false, false },
		{ MKC_MENU_SEP2,   NULL,                        false, false },
		{ MKC_MENU_ABOUT,  "关于…",                     false, false },
		{ MKC_MENU_QUIT,   "退出",                      false, false },
	};
	memcpy(t->menu, def, sizeof(def));
	t->layout_rev++;
}

/* ---------- 属性 ---------- */

static const char *const SNI_PROPS[] = {
	"Id", "Category", "Title", "Status", "WindowId", "IconName",
	"IconPixmap", "OverlayIconName", "OverlayIconPixmap",
	"AttentionIconName", "AttentionIconPixmap", "ToolTip", "Menu",
	"ItemIsMenu",
};
static const char *const MENU_PROPS[] = {
	"Version", "TextDirection", "Status", "IconThemePath",
};

/* 当前状态对应的内嵌像素（图标名后缀 → 数组） */
static const unsigned char *current_pixmap(const mkc_tray *t, size_t *len)
{
	if (strstr(t->icon, "-pressed"))  { *len = sizeof(MKC_ICON_PRESSED_PIXMAP);  return MKC_ICON_PRESSED_PIXMAP; }
	if (strstr(t->icon, "-disabled")) { *len = sizeof(MKC_ICON_DISABLED_PIXMAP); return MKC_ICON_DISABLED_PIXMAP; }
	*len = sizeof(MKC_ICON_NORMAL_PIXMAP);
	return MKC_ICON_NORMAL_PIXMAP;
}

/* 把一个属性的「值」写入当前位置，返回其类型串；未知属性返回 NULL。
 * 全部用字面量类型串直接 append，由 sd-bus 负责序列化正确性。 */
static const char *prop_value(sd_bus_message *r, mkc_tray *t,
                              const char *prop, bool menu_object)
{
	if (menu_object) {
		if (!strcmp(prop, "Version")) {
			sb.sd_bus_message_append(r, "i", 3);
			return "i";
		}
		if (!strcmp(prop, "TextDirection")) {
			sb.sd_bus_message_append(r, "s", "ltr");
			return "s";
		}
		if (!strcmp(prop, "Status")) {
			sb.sd_bus_message_append(r, "s", "normal");
			return "s";
		}
		if (!strcmp(prop, "IconThemePath")) {
			sb.sd_bus_message_append(r, "as", 0u);
			return "as";
		}
		return NULL;
	}

	if (!strcmp(prop, "Id")) {
		sb.sd_bus_message_append(r, "s", "mousekeycontrol");
		return "s";
	}
	if (!strcmp(prop, "Category")) {
		sb.sd_bus_message_append(r, "s", "Hardware");
		return "s";
	}
	if (!strcmp(prop, "Title")) {
		sb.sd_bus_message_append(r, "s", "鼠标键");
		return "s";
	}
	if (!strcmp(prop, "Status")) {
		sb.sd_bus_message_append(r, "s", "Active");
		return "s";
	}
	if (!strcmp(prop, "WindowId")) {
		sb.sd_bus_message_append(r, "i", 0);
		return "i";
	}
	if (!strcmp(prop, "IconName")) {
		sb.sd_bus_message_append(r, "s", t->icon);
		return "s";
	}
	if (!strcmp(prop, "IconPixmap")) {
		/* 直接内嵌像素：dock 主题缓存可能解析不到新装的图标名
		 * （Qt 按进程启动时的目录快照缓存），像素数据保证显示正确 */
		size_t len = 0;
		const unsigned char *px = current_pixmap(t, &len);
		int rr = sb.sd_bus_message_open_container(r, 'a', "(iiay)");
		if (rr >= 0)
			rr = sb.sd_bus_message_open_container(r, 'r', "iiay");  /* sd-bus 结构体用 'r' */
		if (rr >= 0) {
			int w = 64, h = 64;
			rr = sb.sd_bus_message_append(r, "ii", w, h);
		}
		if (rr >= 0)
			rr = sb.sd_bus_message_open_container(r, 'a', "y");
		if (rr >= 0) {
			/* append_array 不能用于已打开的容器：逐字节写入 */
			for (size_t q = 0; rr >= 0 && q < len; q++) {
				unsigned char byte = px[q];
				rr = sb.sd_bus_message_append_basic(r, 'y', &byte);
			}
		}
		if (rr >= 0) rr = sb.sd_bus_message_close_container(r);  /* ay */
		if (rr >= 0) rr = sb.sd_bus_message_close_container(r);  /* struct */
		if (rr >= 0) rr = sb.sd_bus_message_close_container(r);  /* a(iiay) */
		return rr < 0 ? NULL : "a(iiay)";
	}
	if (!strcmp(prop, "OverlayIconName")) {
		sb.sd_bus_message_append(r, "s", "");
		return "s";
	}
	if (!strcmp(prop, "OverlayIconPixmap")) {
		sb.sd_bus_message_append(r, "a(iiay)", 0u);
		return "a(iiay)";
	}
	if (!strcmp(prop, "AttentionIconName")) {
		sb.sd_bus_message_append(r, "s", "");
		return "s";
	}
	if (!strcmp(prop, "AttentionIconPixmap")) {
		sb.sd_bus_message_append(r, "a(iiay)", 0u);
		return "a(iiay)";
	}
	if (!strcmp(prop, "ToolTip")) {
		sb.sd_bus_message_append(r, "(sa(iiay)ss)",
		                         "", 0u, t->tip_title, t->tip_body);
		return "(sa(iiay)ss)";
	}
	if (!strcmp(prop, "Menu")) {
		sb.sd_bus_message_append(r, "o", "/MenuBar");
		return "o";
	}
	if (!strcmp(prop, "ItemIsMenu")) {
		sb.sd_bus_message_append(r, "b", 1);
		return "b";
	}
	return NULL;
}

/* 向已打开的 a{sv} 追加一个 {key: variant(值)} 条目。
 * sd-bus 的字典条目只能经变参 "{sv}" 隐式写入（显式 open '{' 会 -EINVAL）。 */
static int append_prop(sd_bus_message *r, mkc_tray *t, const char *prop,
                       bool menu_object)
{
	const char *key = NULL;
	const char *type = NULL;

	if (menu_object) {
		if (!strcmp(prop, "Version")) {
			return sb.sd_bus_message_append(r, "{sv}", "Version",
			                                "i", 3);
		}
		if (!strcmp(prop, "TextDirection")) {
			return sb.sd_bus_message_append(r, "{sv}", "TextDirection",
			                                "s", "ltr");
		}
		if (!strcmp(prop, "Status")) {
			return sb.sd_bus_message_append(r, "{sv}", "Status",
			                                "s", "normal");
		}
		if (!strcmp(prop, "IconThemePath")) {
			return sb.sd_bus_message_append(r, "{sv}", "IconThemePath",
			                                "as", 0u);
		}
		return -ENOENT;
	}

	if (!strcmp(prop, "Id")) {
		key = "Id";  type = "s";
		return sb.sd_bus_message_append(r, "{sv}", key, type,
		                                "mousekeycontrol");
	}
	if (!strcmp(prop, "Category")) {
		return sb.sd_bus_message_append(r, "{sv}", "Category",
		                                "s", "Hardware");
	}
	if (!strcmp(prop, "Title")) {
		return sb.sd_bus_message_append(r, "{sv}", "Title",
		                                "s", "MouseKeyControl");
	}
	if (!strcmp(prop, "Status")) {
		return sb.sd_bus_message_append(r, "{sv}", "Status",
		                                "s", "Active");
	}
	if (!strcmp(prop, "WindowId")) {
		return sb.sd_bus_message_append(r, "{sv}", "WindowId", "i", 0);
	}
	if (!strcmp(prop, "IconName")) {
		return sb.sd_bus_message_append(r, "{sv}", "IconName",
		                                "s", t->icon);
	}
	if (!strcmp(prop, "IconPixmap")) {
		return sb.sd_bus_message_append(r, "{sv}", "IconPixmap",
		                                "a(iiay)", 0u);
	}
	if (!strcmp(prop, "OverlayIconName")) {
		return sb.sd_bus_message_append(r, "{sv}", "OverlayIconName",
		                                "s", "");
	}
	if (!strcmp(prop, "OverlayIconPixmap")) {
		return sb.sd_bus_message_append(r, "{sv}", "OverlayIconPixmap",
		                                "a(iiay)", 0u);
	}
	if (!strcmp(prop, "AttentionIconName")) {
		return sb.sd_bus_message_append(r, "{sv}", "AttentionIconName",
		                                "s", "");
	}
	if (!strcmp(prop, "AttentionIconPixmap")) {
		return sb.sd_bus_message_append(r, "{sv}", "AttentionIconPixmap",
		                                "a(iiay)", 0u);
	}
	if (!strcmp(prop, "ToolTip")) {
		return sb.sd_bus_message_append(r, "{sv}", "ToolTip",
		                                "(sa(iiay)ss)",
		                                "", 0u, t->tip_title, t->tip_body);
	}
	if (!strcmp(prop, "Menu")) {
		return sb.sd_bus_message_append(r, "{sv}", "Menu",
		                                "o", "/MenuBar");
	}
	if (!strcmp(prop, "ItemIsMenu")) {
		return sb.sd_bus_message_append(r, "{sv}", "ItemIsMenu", "b", 1);
	}
	(void)type;
	return -ENOENT;
}

static int reply_properties_getall(mkc_tray *t, sd_bus_message *call,
                                   bool menu_object)
{
	sd_bus_message *r = NULL;
	int rr = sb.sd_bus_message_new_method_return(call, &r);
	if (rr < 0) return rr;
	const char *const *props = menu_object ? MENU_PROPS : SNI_PROPS;
	int n = menu_object ? (int)(sizeof(MENU_PROPS) / sizeof(*MENU_PROPS))
	                    : (int)(sizeof(SNI_PROPS) / sizeof(*SNI_PROPS));

	rr = sb.sd_bus_message_open_container(r, 'a', "{sv}");
	for (int i = 0; rr >= 0 && i < n; i++) {
		rr = append_prop(r, t, props[i], menu_object);
		if (rr < 0)
			mkc_log("属性 %s 构建失败：%d", props[i], rr);
	}
	if (rr >= 0) rr = sb.sd_bus_message_close_container(r);
	if (rr >= 0) rr = sb.sd_bus_send(t->bus, r, NULL);
	sb.sd_bus_message_unref(r);
	return rr;
}

static int reply_properties_get(mkc_tray *t, sd_bus_message *call,
                                const char *prop, bool menu_object)
{
	/* 先探类型：未知属性直接回 UnknownProperty 错误 */
	sd_bus_message *probe = NULL;
	if (sb.sd_bus_message_new_method_return(call, &probe) >= 0)
		sb.sd_bus_message_unref(probe);
	/* 重新构建：打开 variant 后写值 */
	sd_bus_message *r = NULL;
	int rr = sb.sd_bus_message_new_method_return(call, &r);
	if (rr < 0) return rr;

	/* 类型探测借用一个可丢弃的消息不优雅，改为先按已知表取类型 */
	static const char *const SNI_TYPES[] = {
		"s", "s", "s", "s", "i", "s", "a(iiay)", "s", "a(iiay)",
		"s", "a(iiay)", "(sa(iiay)ss)", "o", "b",
	};
	const char *type = NULL;
	if (menu_object) {
		type = !strcmp(prop, "Version")       ? "i"
		     : !strcmp(prop, "TextDirection") ? "s"
		     : !strcmp(prop, "Status")        ? "s"
		     : !strcmp(prop, "IconThemePath") ? "as" : NULL;
	} else {
		for (size_t i = 0; i < sizeof(SNI_TYPES) / sizeof(*SNI_TYPES); i++)
			if (!strcmp(prop, SNI_PROPS[i])) type = SNI_TYPES[i];
	}
	if (!type) {
		sb.sd_bus_message_unref(r);
		rr = sb.sd_bus_message_new_method_errorf(call, &r,
			"org.freedesktop.DBus.Error.UnknownProperty",
			"no such property: %s", prop);
		if (rr >= 0) rr = sb.sd_bus_send(t->bus, r, NULL);
		sb.sd_bus_message_unref(r);
		return rr;
	}

	rr = sb.sd_bus_message_open_container(r, 'v', type);
	if (rr >= 0) {
		const char *got = prop_value(r, t, prop, menu_object);
		if (!got) rr = -1;
	}
	if (rr >= 0) rr = sb.sd_bus_message_close_container(r);
	if (rr >= 0) rr = sb.sd_bus_send(t->bus, r, NULL);
	if (rr < 0) mkc_log("Get(%s) 回复失败：%d", prop, rr);
	sb.sd_bus_message_unref(r);
	return rr;
}

/* ---------- DBusMenu ---------- */

/* 一个菜单项的变参片段：类型串 + id + 属性数 + 条目... + 空的子项数组。
 * 用法：MKC_ITEM(id, 属性数, 属性条目...)（在 sd_bus_message_append 变参内展开） */
#define MKC_ITEM(id_, nprops_, ...) \
	"(ia{sv}av)", (int)(id_), (unsigned)(nprops_), __VA_ARGS__, (unsigned)0

static void reply_get_layout(mkc_tray *t, sd_bus_message *call)
{
	sd_bus_message *r = NULL;
	if (sb.sd_bus_message_new_method_return(call, &r) < 0) return;

	int rr = sb.sd_bus_message_append(r, "u(ia{sv}av)",
		t->layout_rev,
		0,                                   /* 根项 id */
		1u, "children-display", "s", "submenu",
		8u,                                  /* 子项数（顺序即显示顺序） */
		MKC_ITEM(MKC_MENU_ENABLE, 5, "label", "s", "启用鼠标控制",
		         "enabled", "b", 1, "visible", "b", 1,
		         "toggle-type", "s", "checkmark",
		         "toggle-state", "i", t->menu[0].checked ? 1 : 0),
		MKC_ITEM(MKC_MENU_IGNORE, 5, "label", "s", "忽略 Num Lock（强制控制）",
		         "enabled", "b", 1, "visible", "b", 1,
		         "toggle-type", "s", "checkmark",
		         "toggle-state", "i", t->menu[1].checked ? 1 : 0),
		MKC_ITEM(MKC_MENU_SEP1,   2, "type", "s", "separator", "visible", "b", 1),
		MKC_ITEM(MKC_MENU_SETUP,  3, "label", "s", "设置…",
		         "enabled", "b", 1, "visible", "b", 1),
		MKC_ITEM(MKC_MENU_HELP,   3, "label", "s", "使用说明",
		         "enabled", "b", 1, "visible", "b", 1),
		MKC_ITEM(MKC_MENU_SEP2,   2, "type", "s", "separator", "visible", "b", 1),
		MKC_ITEM(MKC_MENU_ABOUT,  3, "label", "s", "关于…",
		         "enabled", "b", 1, "visible", "b", 1),
		MKC_ITEM(MKC_MENU_QUIT,   3, "label", "s", "退出",
		         "enabled", "b", 1, "visible", "b", 1));
	if (rr < 0)
		mkc_log("GetLayout 回复构建失败：%d", rr);
	else
		rr = sb.sd_bus_send(t->bus, r, NULL);
	sb.sd_bus_message_unref(r);
}

/* GetGroupProperties 的项片段（无子项数组） */
#define MKC_GITEM(id_, nprops_, ...) (int)(id_), (unsigned)(nprops_), __VA_ARGS__

static void reply_get_group_props(mkc_tray *t, sd_bus_message *call)
{
	sd_bus_message *r = NULL;
	if (sb.sd_bus_message_new_method_return(call, &r) < 0) return;

	int rr = sb.sd_bus_message_append(r, "a(ia{sv})", 8u,
		MKC_GITEM(MKC_MENU_SEP1,   2, "type", "s", "separator", "visible", "b", 1),
		MKC_GITEM(MKC_MENU_ENABLE, 5, "label", "s", "启用鼠标控制",
		          "enabled", "b", 1, "visible", "b", 1,
		          "toggle-type", "s", "checkmark",
		          "toggle-state", "i", t->menu[0].checked ? 1 : 0),
		MKC_GITEM(MKC_MENU_IGNORE, 5, "label", "s", "忽略 Num Lock（强制控制）",
		          "enabled", "b", 1, "visible", "b", 1,
		          "toggle-type", "s", "checkmark",
		          "toggle-state", "i", t->menu[1].checked ? 1 : 0),
		MKC_GITEM(MKC_MENU_SEP2,   2, "type", "s", "separator", "visible", "b", 1),
		MKC_GITEM(MKC_MENU_SETUP,  3, "label", "s", "设置…",
		          "enabled", "b", 1, "visible", "b", 1),
		MKC_GITEM(MKC_MENU_HELP,   3, "label", "s", "使用说明",
		          "enabled", "b", 1, "visible", "b", 1),
		MKC_GITEM(MKC_MENU_ABOUT,  3, "label", "s", "关于…",
		          "enabled", "b", 1, "visible", "b", 1),
		MKC_GITEM(MKC_MENU_QUIT,   3, "label", "s", "退出",
		          "enabled", "b", 1, "visible", "b", 1));
	if (rr < 0)
		mkc_log("GetGroupProperties 回复构建失败：%d", rr);
	else
		rr = sb.sd_bus_send(t->bus, r, NULL);
	sb.sd_bus_message_unref(r);
}

static void send_empty_reply(mkc_tray *t, sd_bus_message *call)
{
	sd_bus_message *r = NULL;
	if (sb.sd_bus_message_new_method_return(call, &r) >= 0) {
		sb.sd_bus_send(t->bus, r, NULL);
		sb.sd_bus_message_unref(r);
	}
}

/* ---------- 方法分发 ---------- */

static int object_handler(sd_bus_message *m, void *ud, sd_bus_error *err)
{
	(void)err;
	mkc_tray *t = ud;
	const char *iface = sb.sd_bus_message_get_interface(m);
	const char *member = sb.sd_bus_message_get_member(m);
	if (!iface || !member) return 0;

	if (!strcmp(iface, "org.freedesktop.DBus.Properties")) {
		bool on_menu = !strcmp(sb.sd_bus_message_get_path(m), "/MenuBar");
		if (!strcmp(member, "GetAll")) {
			reply_properties_getall(t, m, on_menu);
			return 1;
		}
		if (!strcmp(member, "Get")) {
			const char *iface_arg = NULL, *prop = NULL;
			sb.sd_bus_message_read(m, "ss", &iface_arg, &prop);
			if (prop)
				reply_properties_get(t, m, prop, on_menu);
			else
				send_empty_reply(t, m);
			return 1;
		}
		if (!strcmp(member, "Set")) {
			send_empty_reply(t, m);   /* 只读 */
			return 1;
		}
		return 0;
	}

	if (!strcmp(iface, "org.kde.StatusNotifierItem")) {
		if (!strcmp(member, "Activate")) {
			send_empty_reply(t, m);
			if (t->cbs.on_activate) t->cbs.on_activate(t->cbs.ud);
			return 1;
		}
		if (!strcmp(member, "SecondaryActivate") ||
		    !strcmp(member, "Scroll")) {
			send_empty_reply(t, m);
			return 1;
		}
		return 0;
	}

	if (!strcmp(iface, "com.canonical.dbusmenu")) {
		if (!strcmp(member, "GetLayout")) {
			reply_get_layout(t, m);
			return 1;
		}
		if (!strcmp(member, "GetGroupProperties")) {
			reply_get_group_props(t, m);
			return 1;
		}
		if (!strcmp(member, "AboutToShow")) {
			sd_bus_message *r = NULL;
			if (sb.sd_bus_message_new_method_return(m, &r) >= 0) {
				sb.sd_bus_message_append(r, "b", 0);
				sb.sd_bus_send(t->bus, r, NULL);
				sb.sd_bus_message_unref(r);
			}
			return 1;
		}
		if (!strcmp(member, "Event")) {
			int id = 0;
			const char *event = NULL;
			sb.sd_bus_message_read(m, "i", &id);
			sb.sd_bus_message_read(m, "s", &event);
			send_empty_reply(t, m);
			if (event && !strcmp(event, "clicked") && t->cbs.on_menu) {
				bool ok = false;
				for (int j = 0; j < MKC_MENU_ITEMS; j++)
					if (t->menu[j].id == id && t->menu[j].label)
						ok = true;
				if (ok) t->cbs.on_menu(id, t->cbs.ud);
			}
			return 1;
		}
		return 0;
	}
	return 0;
}

static int watcher_owner_changed(sd_bus_message *m, void *ud,
                                 sd_bus_error *err)
{
	(void)err;
	mkc_tray *t = ud;
	const char *name = NULL, *old = NULL, *new = NULL;
	if (sb.sd_bus_message_read(m, "sss", &name, &old, &new) < 0) return 0;
	if (name && !strcmp(name, "org.kde.StatusNotifierWatcher") &&
	    new && new[0]) {
		mkc_log("StatusNotifierWatcher 重新出现，重试注册");
		t->registered = false;
		t->next_register_ms = mkc_monotonic_ms() + 500;
	}
	return 0;
}

/* ---------- 注册 ---------- */

static bool tray_try_register(mkc_tray *t, long now)
{
	sd_bus_message *reply = NULL;
	int r = sb.sd_bus_call_method(t->bus,
		"org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher",
		"org.kde.StatusNotifierWatcher", "RegisterStatusNotifierItem",
		NULL, &reply, "s", "/StatusNotifierItem");
	if (reply) sb.sd_bus_message_unref(reply);
	t->next_register_ms = now + 10000;
	if (r >= 0 && !t->registered) {
		t->registered = true;
		mkc_log("托盘已注册到 StatusNotifierWatcher");
		sb.sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
		                      "org.kde.StatusNotifierItem", "NewIcon", "");
		sb.sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
		                      "org.kde.StatusNotifierItem", "NewToolTip", "");
		sb.sd_bus_flush(t->bus);
	}
	return r >= 0;
}

void mkc_tray_dispatch(mkc_tray *t)
{
	if (!t || !t->bus) return;
	for (;;) {
		sd_bus_message *m = NULL;
		int r = sb.sd_bus_process(t->bus, &m);
		if (m) sb.sd_bus_message_unref(m);
		if (r < 0) {
			mkc_log("DBus 处理错误：%d", r);
			return;
		}
		if (r == 0) break;            /* 暂无更多待处理工作 */
	}
	if (!t->registered && mkc_monotonic_ms() >= t->next_register_ms)
		tray_try_register(t, mkc_monotonic_ms());
	/* 发送队列由 sd_bus_process 自动排空；此处同步 flush 会在 dock 忙时
	 * 卡住主循环，故不调用 */
}

/* ---------- 公开 API ---------- */

mkc_tray *mkc_tray_init(const mkc_tray_cbs *cbs)
{
	if (!sdbus_syms_load()) {
		mkc_log("libsystemd sd-bus 不可用，托盘功能停用");
		return NULL;
	}
	sd_bus *bus = NULL;
	int r = sb.sd_bus_default_user(&bus);
	if (r < 0) {
		mkc_log("无法连接会话总线：%d", r);
		return NULL;
	}

	mkc_tray *t = calloc(1, sizeof(*t));
	if (!t) return NULL;
	t->bus = bus;
	t->fd = -1;
	t->cbs = *cbs;
	t->next_register_ms = 0;
	snprintf(t->bus_name, sizeof(t->bus_name),
	         "org.kde.StatusNotifierItem-mkc-%d", (int)getpid());
	snprintf(t->icon, sizeof(t->icon), "%s", "mousekeycontrol-normal");
	snprintf(t->tip_title, sizeof(t->tip_title), "鼠标键：启动中");
	snprintf(t->tip_body, sizeof(t->tip_body), "%s", "");
	menu_defaults(t);

	r = sb.sd_bus_request_name(bus, t->bus_name,
	                           MKC_NAME_REPLACE_EXISTING);
	if (r < 0) {
		mkc_log("注册总线名失败：%d", r);
		sb.sd_bus_unref(bus);
		free(t);
		return NULL;
	}

	sb.sd_bus_add_object(bus, NULL, "/StatusNotifierItem", object_handler, t);
	sb.sd_bus_add_object(bus, NULL, "/MenuBar", object_handler, t);
	sb.sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus",
	                       "/org/freedesktop/DBus", "org.freedesktop.DBus",
	                       "NameOwnerChanged", watcher_owner_changed, t);

	int fd = sb.sd_bus_get_fd(bus);
	t->fd = fd > 0 ? fd : -1;

	tray_try_register(t, mkc_monotonic_ms());
	return t;
}

int mkc_tray_poll_fd(mkc_tray *t)
{
	return t ? t->fd : -1;
}

void mkc_tray_set_state(mkc_tray *t, const char *icon_suffix,
                        const char *tip_title, const char *tip_body)
{
	if (!t) return;
	char icon[80];
	snprintf(icon, sizeof(icon), "mousekeycontrol-%s", icon_suffix);
	bool icon_changed = strcmp(icon, t->icon) != 0;
	/* tip_title = NULL：保留现有悬停提示（闪烁帧用它，避免 tooltip
	 * 反复重绘——悬停在图标上触发双击时会被看成图标多闪） */
	bool tip_changed = false;
	if (tip_title) {
		tip_changed = strcmp(tip_title, t->tip_title) != 0 ||
		              strcmp(tip_body ? tip_body : "", t->tip_body) != 0;
		snprintf(t->tip_title, sizeof(t->tip_title), "%s", tip_title);
		snprintf(t->tip_body, sizeof(t->tip_body), "%s", tip_body ? tip_body : "");
	}
	snprintf(t->icon, sizeof(t->icon), "%s", icon);
	if (t->registered && t->bus) {
		if (icon_changed)
			sb.sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
			                      "org.kde.StatusNotifierItem", "NewIcon", "");
		if (tip_changed)
			sb.sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
			                      "org.kde.StatusNotifierItem", "NewToolTip", "");
	}
}

void mkc_tray_set_passive(mkc_tray *t, bool passive)
{
	if (!t || !t->bus || t->passive == passive) return;
	t->passive = passive;
	static const char act[] = "Active", psv[] = "Passive";
	sb.sd_bus_emit_signal(t->bus, "/StatusNotifierItem",
	                      "org.kde.StatusNotifierItem", "NewStatus",
	                      "s", passive ? psv : act);
	sb.sd_bus_flush(t->bus);      /* 确保隐藏指令先于重启发出 */
}

void mkc_tray_set_checked(mkc_tray *t, bool enabled, bool ignore_num_lock)
{
	if (!t) return;
	bool changed = false;
	for (int i = 0; i < MKC_MENU_ITEMS; i++) {
		if (t->menu[i].id == MKC_MENU_ENABLE &&
		    t->menu[i].checked != enabled) {
			t->menu[i].checked = enabled;
			changed = true;
		}
		if (t->menu[i].id == MKC_MENU_IGNORE &&
		    t->menu[i].checked != ignore_num_lock) {
			t->menu[i].checked = ignore_num_lock;
			changed = true;
		}
	}
	if (changed && t->registered && t->bus) {
		t->layout_rev++;
		sb.sd_bus_emit_signal(t->bus, "/MenuBar",
		                      "com.canonical.dbusmenu", "ItemsLayoutUpdated",
		                      "uu", (uint32_t)t->layout_rev, (uint32_t)0);
	}
}

void mkc_tray_notify(mkc_tray *t, const char *summary, const char *body)
{
	if (!t || !t->bus) return;
	sd_bus_message *call = NULL;
	if (sb.sd_bus_message_new_method_call(t->bus, &call,
	                      "org.freedesktop.Notifications",
	                      "/org/freedesktop/Notifications",
	                      "org.freedesktop.Notifications", "Notify") < 0)
		return;
	if (sb.sd_bus_message_append(call, "susssasa{sv}i",
	                      "鼠标键", (uint32_t)0, "鼠标键",
	                      summary, body, 0u, 0u, (int32_t)5000) < 0) {
		sb.sd_bus_message_unref(call);
		return;
	}
	/* 发送即走（不等通知服务回执），确保关键提示（如重启）不阻塞 */
	sb.sd_bus_send(t->bus, call, NULL);
	sb.sd_bus_message_unref(call);
	sb.sd_bus_flush(t->bus);
}

int mkc_sd_notify(const char *state)
{
	if (!sb_ok) return -1;
	return sb.sd_notify(0, state);
}

void mkc_tray_shutdown(mkc_tray *t)
{
	/* 连接随进程退出释放；总线名消失后 dock 自动移除图标 */
	if (t && t->bus) sb.sd_bus_unref(t->bus);
	free(t);
}

bool mkc_tray_probe(bool *bus_ok, bool *watcher_ok)
{
	*bus_ok = false;
	*watcher_ok = false;
	if (!sdbus_syms_load()) return false;
	sd_bus *bus = NULL;
	if (sb.sd_bus_default_user(&bus) < 0) return true;
	*bus_ok = true;
	*watcher_ok = sb.sd_bus_get_name_creds(bus,
	                     "org.kde.StatusNotifierWatcher", 0, NULL) >= 0;
	sb.sd_bus_unref(bus);
	return true;
}
