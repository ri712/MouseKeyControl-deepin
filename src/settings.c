/* settings.c — 设置对话框 / 使用说明（IO 层，fork + 管道，不阻塞主循环）
 *
 * 对话框优先级：内置 GTK3（本程序以 --settings-dialog 子进程自绘，
 * 回显当前值、带范围旋钮）→ zenity --forms（无法回显当前值）→ yad。
 * 三者都没有时调用方降级为打开配置文件。
 *
 * 对话框字段顺序（与 mkc_config_parse_form 约定一致）：
 *   速度 | 加速度 | 最高速度 | Ctrl加速 | Shift减速 | 步进 | 阈值
 *   | 「/」键功能 | 「5」键长按
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include "buildno_gen.h"    /* MKC_BUILD_NO（Makefile 从 build-number.txt 生成） */

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

enum { TOOL_NONE = -1, TOOL_ZENITY = 0, TOOL_YAD = 1, TOOL_GTK = 2 };

static bool tool_exists(const char *name)
{
	char path[256];
	snprintf(path, sizeof(path), "/usr/bin/%s", name);
	if (mkc_file_exists(path)) return true;
	snprintf(path, sizeof(path), "/usr/local/bin/%s", name);
	return mkc_file_exists(path);
}

int mkc_settings_probe_tool(void)
{
	/* GTK3 库存在即可用内置对话框（运行时 dlopen，失败再降级） */
	void *h = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (h) { dlclose(h); return TOOL_GTK; }
	if (tool_exists("zenity")) return TOOL_ZENITY;
	if (tool_exists("yad")) return TOOL_YAD;
	return TOOL_NONE;
}

const char *mkc_settings_tool_name(int tool)
{
	switch (tool) {
	case TOOL_GTK:    return "内置 GTK3 对话框";
	case TOOL_ZENITY: return "zenity";
	case TOOL_YAD:    return "yad";
	default:          return "(无)";
	}
}

/* ================= 内置 GTK3 对话框 ================= */

/* GTK3 / gobject 经 dlopen 使用（本机无 GTK 开发头文件）。
 * 控件指针一律按 void* 透传（调用正确的构造函数即可，无需类型宏）。 */
typedef struct gtk_api {
	void *(*gtk_init_check)(int *, char ***);
	void *(*gtk_window_new)(int);
	void (*gtk_window_set_title)(void *, const char *);
	void (*gtk_window_set_resizable)(void *, int);
	void (*gtk_window_set_keep_above)(void *, int);
	void (*gtk_container_set_border_width)(void *, unsigned);
	void (*gtk_container_add)(void *, void *);
	void *(*gtk_box_new)(int, int);
	void (*gtk_box_pack_start)(void *, void *, int, int, unsigned);
	void *(*gtk_grid_new)(void);
	void (*gtk_grid_attach)(void *, void *, int, int, int, int);
	void (*gtk_grid_set_row_spacing)(void *, int);
	void (*gtk_grid_set_column_spacing)(void *, int);
	void *(*gtk_label_new)(const char *);
	void (*gtk_label_set_line_wrap)(void *, int);
	void (*gtk_label_set_xalign)(void *, float);
	void (*gtk_window_set_default_size)(void *, int, int);
	void (*gtk_widget_set_valign)(void *, int);
	void (*gtk_widget_set_halign)(void *, int);
	void *(*gtk_spin_button_new_with_range)(double, double, double);
	void (*gtk_spin_button_set_value)(void *, double);
	double (*gtk_spin_button_get_value)(void *);
	void *(*gtk_combo_box_text_new)(void);
	void (*gtk_combo_box_text_append_text)(void *, const char *);
	void (*gtk_combo_box_set_active)(void *, int);
	int (*gtk_combo_box_get_active)(void *);
	void *(*gtk_button_new_with_label)(const char *);
	int (*gdk_event_get_keyval)(void *, unsigned *);
	void *(*gtk_link_button_new_with_label)(const char *, const char *);
	void (*gtk_widget_set_can_default)(void *, int);
	void (*gtk_window_set_default)(void *, void *);
	void (*gtk_widget_grab_focus)(void *);
	void (*gtk_widget_show_all)(void *);
	void (*gtk_main)(void);
	void (*gtk_main_quit)(void);
	unsigned long (*g_signal_connect_data)(void *, const char *, void *,
	                                       void *, void *, unsigned);
} gtk_api;

static gtk_api gt;
static bool gt_ok;

static bool gtk_load(void)
{
	if (gt_ok) return true;
	void *h = dlopen("libgtk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (!h) return false;
	void *g = dlopen("libgobject-2.0.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (!g) return false;
#define DLSYM(field, lib, name) \
	if (!(gt.field = dlsym(lib, name))) return false;
	/* gdk 是 gtk 的依赖库：dlsym 只查直接 handle，需单独 dlopen libgdk-3。
	 * gdk_event_get_keyval 非必需（缺失时 Esc 退化为不可用，不影响主流程） */
	void *gk = dlopen("libgdk-3.so.0", RTLD_LAZY | RTLD_LOCAL);
	if (gk)
		gt.gdk_event_get_keyval = dlsym(gk, "gdk_event_get_keyval");
	DLSYM(gtk_init_check, h, "gtk_init_check")
	DLSYM(gtk_window_new, h, "gtk_window_new")
	DLSYM(gtk_window_set_title, h, "gtk_window_set_title")
	DLSYM(gtk_window_set_resizable, h, "gtk_window_set_resizable")
	DLSYM(gtk_window_set_keep_above, h, "gtk_window_set_keep_above")
	DLSYM(gtk_container_set_border_width, h, "gtk_container_set_border_width")
	DLSYM(gtk_container_add, h, "gtk_container_add")
	DLSYM(gtk_box_new, h, "gtk_box_new")
	DLSYM(gtk_box_pack_start, h, "gtk_box_pack_start")
	DLSYM(gtk_grid_new, h, "gtk_grid_new")
	DLSYM(gtk_grid_attach, h, "gtk_grid_attach")
	DLSYM(gtk_grid_set_row_spacing, h, "gtk_grid_set_row_spacing")
	DLSYM(gtk_grid_set_column_spacing, h, "gtk_grid_set_column_spacing")
	DLSYM(gtk_label_new, h, "gtk_label_new")
	DLSYM(gtk_label_set_line_wrap, h, "gtk_label_set_line_wrap")
	DLSYM(gtk_label_set_xalign, h, "gtk_label_set_xalign")
	DLSYM(gtk_window_set_default_size, h, "gtk_window_set_default_size")
	DLSYM(gtk_widget_set_valign, h, "gtk_widget_set_valign")
	DLSYM(gtk_label_set_line_wrap, h, "gtk_label_set_line_wrap")
	DLSYM(gtk_label_set_xalign, h, "gtk_label_set_xalign")
	DLSYM(gtk_window_set_default_size, h, "gtk_window_set_default_size")
	DLSYM(gtk_widget_set_valign, h, "gtk_widget_set_valign")
	DLSYM(gtk_widget_set_halign, h, "gtk_widget_set_halign")
	DLSYM(gtk_spin_button_new_with_range, h, "gtk_spin_button_new_with_range")
	DLSYM(gtk_spin_button_set_value, h, "gtk_spin_button_set_value")
	DLSYM(gtk_spin_button_get_value, h, "gtk_spin_button_get_value")
	DLSYM(gtk_combo_box_text_new, h, "gtk_combo_box_text_new")
	DLSYM(gtk_combo_box_text_append_text, h, "gtk_combo_box_text_append_text")
	DLSYM(gtk_combo_box_set_active, h, "gtk_combo_box_set_active")
	DLSYM(gtk_combo_box_get_active, h, "gtk_combo_box_get_active")
	DLSYM(gtk_button_new_with_label, h, "gtk_button_new_with_label")
	DLSYM(gtk_link_button_new_with_label, h, "gtk_link_button_new_with_label")
	DLSYM(gtk_widget_set_can_default, h, "gtk_widget_set_can_default")
	DLSYM(gtk_window_set_default, h, "gtk_window_set_default")
	DLSYM(gtk_widget_grab_focus, h, "gtk_widget_grab_focus")
	DLSYM(gtk_widget_show_all, h, "gtk_widget_show_all")
	DLSYM(gtk_main, h, "gtk_main")
	DLSYM(gtk_main_quit, h, "gtk_main_quit")
	DLSYM(g_signal_connect_data, g, "g_signal_connect_data")
#undef DLSYM
	gt_ok = true;
	return true;
}

/* 「/」键功能标签（与 config.c 的标签表一致） */
static const char *const SLASH_LABELS[] = {
	"中键单击", "Ctrl+左键单击", "Ctrl+V 粘贴",
};

/* 「5」键长按动作标签（与 config.c 的标签表一致） */
static const char *const FIVE_LABELS[] = {
	"锁定左键", "左键双击",
};

typedef struct dialog {
	void *win, *spin_speed, *spin_accel, *spin_max;
	void *spin_ctrl, *spin_shift;
	void *spin_nudge, *spin_tap, *combo, *combo5;
	bool confirmed;
} dialog;

static void on_confirm(void *w, void *ud)
{
	(void)w;
	dialog *d = ud;
	d->confirmed = true;
	gt.gtk_main_quit();
}

/* 焦点在调节框（GtkSpinButton/GtkEntry）上按回车：Enter 在控件内被
 * 处理并发 activate、不冒泡到窗口按键回调——在此补确认路径 */
static void on_spin_activate(void *w, void *ud)
{
	(void)w;
	dialog *d = ud;
	d->confirmed = true;
	gt.gtk_main_quit();
}

static void on_quit(void *w, void *ud)
{
	(void)w; (void)ud;
	gt.gtk_main_quit();
}

/* 对话框按键处理（key-press-event 回调，连接在窗口上、先于控件分发）：
 * Esc = 取消/关闭；设置窗口的回车 = 确定（焦点在调节框上时 Enter 会被
 * GtkEntry 的 activate 吞掉、到不了 default 按钮，故在此直接处理）。
 * 返回 1 = 已消费。ud 传 NULL 时只处理 Esc（帮助/关于窗口）。 */
static int on_key_dialog(void *win, void *event, void *ud)
{
	(void)win;
	unsigned keyval = 0;
	if (!gt.gdk_event_get_keyval ||
	    !gt.gdk_event_get_keyval(event, &keyval))
		return 0;
	if (keyval == 0xff1b) {          /* GDK_KEY_Escape */
		gt.gtk_main_quit();
		return 1;
	}
	if (keyval == 0xff0d && ud) {    /* GDK_KEY_Return = 确定 */
		((dialog *)ud)->confirmed = true;
		gt.gtk_main_quit();
		return 1;
	}
	return 0;
}

static void on_restore_defaults(void *w, void *ud)
{
	(void)w;
	dialog *d = ud;
	gt.gtk_spin_button_set_value(d->spin_speed, MKC_SPEED_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_accel, MKC_ACCEL_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_max, MKC_MMS_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_ctrl, MKC_MOD_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_shift, MKC_MOD_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_nudge, MKC_NUDGE_DEFAULT);
	gt.gtk_spin_button_set_value(d->spin_tap, MKC_TAP_DEFAULT_MS);
	gt.gtk_combo_box_set_active(d->combo, 0);
	gt.gtk_combo_box_set_active(d->combo5, 0);
}

/* --settings-dialog 子进程入口：argv =
 *   [0] 自身 [1] --settings-dialog [2..10] 值（速度/加速度/最高速度/
 *   Ctrl加速/Shift减速/步进/阈值/「/」键标签/「5」键标签）
 * 确定 → 向 stdout 打印 "速度|加速度|最高速度|Ctrl|Shift|步进|阈值|标签|标签"；
 * 取消/关闭 → 无输出。返回 0 = 打印了结果。 */
int mkc_settings_dialog_main(char **argv)
{
	if (!gtk_load()) return 2;
	int argc = 1;
	char **argp = argv;                 /* gtk_init_check 需要 char*** */
	if (!gt.gtk_init_check(&argc, &argp)) return 3;

	dialog d;
	memset(&d, 0, sizeof(d));

	void *win = gt.gtk_window_new(0);   /* GTK_WINDOW_TOPLEVEL */
	gt.gtk_window_set_title(win, "鼠标键 设置");
	gt.gtk_window_set_resizable(win, 0);
	gt.gtk_container_set_border_width(win, 14);
	d.win = win;

	void *vbox = gt.gtk_box_new(1 /* vertical */, 10);
	gt.gtk_container_add(win, vbox);

	void *hint = gt.gtk_label_new(
		"指针速度同时影响滚动速度；修改后立即生效。");
	gt.gtk_box_pack_start(vbox, hint, 0, 0, 0);

	void *grid = gt.gtk_grid_new();
	gt.gtk_grid_set_row_spacing(grid, 10);
	gt.gtk_grid_set_column_spacing(grid, 14);
	gt.gtk_box_pack_start(vbox, grid, 0, 0, 0);

	struct row {
		const char *label;
		double min, max, step, value;
	} rows[7];
	rows[0] = (struct row){"指针速度 (0.1 – 1.5)",
		MKC_SPEED_MIN, MKC_SPEED_MAX, 0.01, atof(argv[2])};
	rows[1] = (struct row){"指针加速度 (0.5 – 10.0)",
		MKC_ACCEL_MIN, MKC_ACCEL_MAX, 0.1, atof(argv[3])};
	rows[2] = (struct row){"最高移动速度 (0.4 – 1.5)",
		MKC_MMS_MIN, MKC_MMS_MAX, 0.1, atof(argv[4])};
	rows[3] = (struct row){"Ctrl 即时加速 (1.0 – 8.0，1=关)",
		MKC_MOD_MIN, MKC_MOD_MAX, 0.1, atof(argv[5])};
	rows[4] = (struct row){"Shift 即时减速 (1.0 – 8.0，1=关)",
		MKC_MOD_MIN, MKC_MOD_MAX, 0.1, atof(argv[6])};
	rows[5] = (struct row){"轻点微调步进 (2 – 15 像素)",
		MKC_NUDGE_MIN, MKC_NUDGE_MAX, 1, atof(argv[7])};
	rows[6] = (struct row){"轻点阈值 (100 – 300 毫秒)",
		MKC_TAP_MIN_MS, MKC_TAP_MAX_MS, 10, atof(argv[8])};

	for (int i = 0; i < 7; i++) {
		void *lab = gt.gtk_label_new(rows[i].label);
		gt.gtk_widget_set_halign(lab, 0 /* start */);
		gt.gtk_grid_attach(grid, lab, 0, i, 1, 1);
		void *spin = gt.gtk_spin_button_new_with_range(
			rows[i].min, rows[i].max, rows[i].step);
		gt.gtk_spin_button_set_value(spin, rows[i].value);
		gt.gtk_grid_attach(grid, spin, 1, i, 1, 1);
		/* 回车 = 确定（见 on_spin_activate） */
		gt.g_signal_connect_data(spin, "activate", on_spin_activate,
		                         &d, NULL, 0);
		switch (i) {
		case 0: d.spin_speed = spin; break;
		case 1: d.spin_accel = spin; break;
		case 2: d.spin_max = spin; break;
		case 3: d.spin_ctrl = spin; break;
		case 4: d.spin_shift = spin; break;
		case 5: d.spin_nudge = spin; break;
		case 6: d.spin_tap = spin; break;
		}
	}

	void *lab5 = gt.gtk_label_new("「/」键功能");
	gt.gtk_widget_set_halign(lab5, 0);
	gt.gtk_grid_attach(grid, lab5, 0, 7, 1, 1);
	void *combo = gt.gtk_combo_box_text_new();
	for (int i = 0; i < 3; i++)
		gt.gtk_combo_box_text_append_text(combo, SLASH_LABELS[i]);
	int active = 0;
	for (int i = 0; i < 3; i++)
		if (strcmp(argv[9], SLASH_LABELS[i]) == 0) active = i;   /* argv[9]=「/」键标签 */
	gt.gtk_combo_box_set_active(combo, active);
	gt.gtk_grid_attach(grid, combo, 1, 7, 1, 1);
	d.combo = combo;

	void *lab6 = gt.gtk_label_new("「5」键长按（1 秒）");
	gt.gtk_widget_set_halign(lab6, 0);
	gt.gtk_grid_attach(grid, lab6, 0, 8, 1, 1);
	void *combo5 = gt.gtk_combo_box_text_new();
	for (int i = 0; i < 2; i++)
		gt.gtk_combo_box_text_append_text(combo5, FIVE_LABELS[i]);
	active = 0;
	for (int i = 0; i < 2; i++)
		if (strcmp(argv[10], FIVE_LABELS[i]) == 0) active = i;   /* argv[10]=「5」键标签 */
	gt.gtk_combo_box_set_active(combo5, active);
	gt.gtk_grid_attach(grid, combo5, 1, 8, 1, 1);
	d.combo5 = combo5;

	/* 按钮行：恢复默认 | 取消 | 确定 */
	void *btnbox = gt.gtk_box_new(0 /* horizontal */, 8);
	gt.gtk_box_pack_start(vbox, btnbox, 0, 0, 0);
	void *b_default = gt.gtk_button_new_with_label("恢复默认");
	gt.gtk_box_pack_start(btnbox, b_default, 1, 0, 0);
	void *b_cancel = gt.gtk_button_new_with_label("取消");
	gt.gtk_box_pack_start(btnbox, b_cancel, 0, 0, 0);
	void *b_ok = gt.gtk_button_new_with_label("确定");
	gt.gtk_box_pack_start(btnbox, b_ok, 0, 0, 0);
	gt.g_signal_connect_data(b_ok, "clicked", on_confirm, &d, NULL, 0);
	gt.g_signal_connect_data(b_cancel, "clicked", on_quit, &d, NULL, 0);
	gt.g_signal_connect_data(b_default, "clicked", on_restore_defaults, &d,
	                         NULL, 0);
	gt.g_signal_connect_data(win, "destroy", on_quit, &d, NULL, 0);
	/* Esc = 取消、回车 = 确定（在窗口按键回调里实现，见 on_key_dialog；
	 * default 按钮仍设置，供 GTK 空间导航之外的激活路径使用） */
	gt.gtk_widget_set_can_default(b_ok, 1);
	gt.gtk_window_set_default(win, b_ok);
	gt.g_signal_connect_data(win, "key-press-event", on_key_dialog, &d, NULL, 0);

	gt.gtk_widget_show_all(win);
	gt.gtk_main();

	if (d.confirmed) {
		int idx = gt.gtk_combo_box_get_active(d.combo);
		if (idx < 0) idx = 0;
		int idx5 = gt.gtk_combo_box_get_active(d.combo5);
		if (idx5 < 0) idx5 = 0;
		printf("%.2f|%.2f|%.2f|%.2f|%.2f|%d|%d|%s|%s\n",
		       gt.gtk_spin_button_get_value(d.spin_speed),
		       gt.gtk_spin_button_get_value(d.spin_accel),
		       gt.gtk_spin_button_get_value(d.spin_max),
		       gt.gtk_spin_button_get_value(d.spin_ctrl),
		       gt.gtk_spin_button_get_value(d.spin_shift),
		       (int)gt.gtk_spin_button_get_value(d.spin_nudge),
		       (int)gt.gtk_spin_button_get_value(d.spin_tap),
		       SLASH_LABELS[idx], FIVE_LABELS[idx5]);
		fflush(stdout);
		return 0;
	}
	return 1;   /* 取消 */
}

/* ================= 托盘打开的对话框（父进程侧） ================= */

/* 使用说明文本（按键映射速查） */
static const char HELP_TEXT[] =
	"关闭 Num Lock（灯灭）后，小键盘变为鼠标：\n\n"
	"  7 8 9    左上 / 上 / 右上\n"
	"  4   6    左 / 右\n"
	"  1 2 3    左下 / 下 / 右下\n"
	"  5        短按＝左键单击；按住 1 秒＝锁定左键；拖拽中按 5 ＝ 取消拖拽\n"
	"  0        按住左键（开始拖拽）\n"
	"  .        释放左键（结束拖拽）\n"
	"  *        右键单击\n"
	"  /        中键单击 / Ctrl+左键 / Ctrl+V（设置里选）\n"
	"  + / -    持续向下 / 向上滚动\n\n"
	"按住方向键＝连续移动并逐渐加速；按住 Ctrl＝立即加速、\n"
	"按住 Shift＝立即减速（倍率在设置里调，轻点不受影响）。\n"
	"按住 5 一秒＝锁定左键（可在设置改为「左键双击」）。\n\n"
	"轻点方向键＝微调一步；打开 Num Lock（灯亮）＝立刻还原数字输入。\n"
	"重启本程序＝快速连按两次 Num Lock（0.6 秒内）。";

/* 帮助窗口（自有 GTK 实现）：zenity 4 的信息图标会错位漂到窗口外，弃用 */
static void help_ok(void *w, void *ud)
{
	(void)w; (void)ud;
	gt.gtk_main_quit();
}

int mkc_help_dialog_main(const char *title, const char *text)
{
	if (!gtk_load()) return 2;
	int argc = 1;
	char *arg0 = (char *)"mousekeycontrol-help";
	char **argp = &arg0;                 /* GTK 会解引用 argv，不可为 NULL */
	if (!gt.gtk_init_check(&argc, &argp)) return 3;

	void *win = gt.gtk_window_new(0);
	gt.gtk_window_set_title(win, title);
	gt.gtk_window_set_resizable(win, 0);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] title ok\n");
	gt.gtk_window_set_keep_above(win, 1);   /* 提示窗口置顶，避免被遮挡 */
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] keep_above ok\n");
	gt.gtk_window_set_default_size(win, 460, -1);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] default_size ok\n");
	gt.gtk_container_set_border_width(win, 16);

	void *vbox = gt.gtk_box_new(1, 12);
	gt.gtk_container_add(win, vbox);

	void *lab = gt.gtk_label_new(text);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] label=%p\n", lab);
	gt.gtk_label_set_line_wrap(lab, 1);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] wrap ok\n");
	gt.gtk_label_set_xalign(lab, 0);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] xalign ok\n");
	gt.gtk_box_pack_start(vbox, lab, 0, 0, 0);

	void *ok = gt.gtk_button_new_with_label("关闭");
	gt.gtk_widget_set_halign(ok, 3 /* center */);
	gt.gtk_widget_set_valign(ok, 0);
	gt.gtk_box_pack_start(vbox, ok, 0, 0, 0);
	gt.g_signal_connect_data(ok, "clicked", help_ok, NULL, NULL, 0);
	gt.g_signal_connect_data(win, "destroy", help_ok, NULL, NULL, 0);
	gt.g_signal_connect_data(win, "key-press-event", on_key_dialog, NULL, NULL, 0);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] signals ok\n");

	gt.gtk_widget_show_all(win);
	if (getenv("HLP_DBG")) fprintf(stderr, "[hlp] show_all ok\n");
	gt.gtk_main();
	return 0;
}

/* fork 出的对话框子进程：关闭继承的 fd（单实例锁 / 键盘独占 / uinput /
 * D-Bus 连接）。否则父进程退出后子进程仍持有这些 fd，会阻塞新实例启动。
 * 保留 0/1/2（设置对话框经 stdout 回传结果）。 */
static void close_inherited_fds(void)
{
	for (int fd = 3; fd < 1024; fd++)
		close(fd);
}

bool mkc_settings_show_help(const mkc_config *c, int tool)
{
	(void)c;
	if (tool == TOOL_NONE) return false;
	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		close_inherited_fds();
		if (tool == TOOL_GTK) {
			mkc_help_dialog_main("鼠标键 使用说明", HELP_TEXT);
			_exit(0);
		}
		int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
		}
		if (tool == TOOL_ZENITY)
			execlp("zenity", "zenity", "--info", "--no-wrap",
			       "--title=鼠标键 使用说明",
			       "--text", HELP_TEXT, (char *)NULL);
		else
			execlp("yad", "yad", "--title=鼠标键 使用说明",
			       "--text", HELP_TEXT, "--button=确定:0", (char *)NULL);
		_exit(127);
	}
	return true;
}

/* ================= 「关于…」窗口 ================= */

static void about_quit(void *w, void *ud)
{
	(void)w; (void)ud;
	gt.gtk_main_quit();
}

int mkc_about_dialog_main(void)
{
	if (!gtk_load()) return 2;
	int argc = 1;
	char *arg0 = (char *)"mousekeycontrol-about";
	char **argp = &arg0;
	if (!gt.gtk_init_check(&argc, &argp)) return 3;

	void *win = gt.gtk_window_new(0);
	gt.gtk_window_set_title(win, "关于 鼠标键");
	gt.gtk_window_set_resizable(win, 0);
	gt.gtk_window_set_keep_above(win, 1);
	gt.gtk_container_set_border_width(win, 16);

	void *vbox = gt.gtk_box_new(1, 10);
	gt.gtk_container_add(win, vbox);

	void *title = gt.gtk_label_new("鼠标键 MouseKeyControl");
	gt.gtk_label_set_xalign(title, 0);
	gt.gtk_box_pack_start(vbox, title, 0, 0, 0);

	char ver[96];
	snprintf(ver, sizeof(ver), "版本 %s（%d）",
	         MKC_VERSION, MKC_BUILD_NO);
	void *lab_ver = gt.gtk_label_new(ver);
	gt.gtk_label_set_xalign(lab_ver, 0);
	gt.gtk_box_pack_start(vbox, lab_ver, 0, 0, 0);

	void *desc = gt.gtk_label_new(
		"把数字小键盘变成鼠标：移动指针、单击、拖拽、滚轮，\n"
		"全部用小键盘完成。关闭 Num Lock 时自动接管小键盘，\n"
		"打开后立刻还原成数字输入。");
	gt.gtk_label_set_line_wrap(desc, 1);
	gt.gtk_label_set_xalign(desc, 0);
	gt.gtk_box_pack_start(vbox, desc, 0, 0, 0);

	void *lab_url = gt.gtk_label_new("项目地址：");
	gt.gtk_label_set_xalign(lab_url, 0);
	gt.gtk_box_pack_start(vbox, lab_url, 0, 0, 0);
	/* 可点击链接（GtkLinkButton 自带打开浏览器行为） */
	void *link = gt.gtk_link_button_new_with_label(MKC_PROJECT_URL,
	                                               MKC_PROJECT_URL);
	gt.gtk_box_pack_start(vbox, link, 0, 0, 0);

	void *ok = gt.gtk_button_new_with_label("确定");
	gt.gtk_widget_set_halign(ok, 3 /* center */);
	gt.gtk_box_pack_start(vbox, ok, 0, 0, 0);
	gt.g_signal_connect_data(ok, "clicked", about_quit, NULL, NULL, 0);
	gt.g_signal_connect_data(win, "destroy", about_quit, NULL, NULL, 0);
	gt.g_signal_connect_data(win, "key-press-event", on_key_dialog, NULL, NULL, 0);

	gt.gtk_widget_show_all(win);
	/* 默认焦点放「确定」（回车=关窗）：否则焦点会落在项目地址链接上，
	 * 打开窗口按回车就直接跳浏览器了（与 Windows 版 OnShown 焦点同规） */
	gt.gtk_widget_set_can_default(ok, 1);
	gt.gtk_window_set_default(win, ok);
	gt.gtk_widget_grab_focus(ok);
	gt.gtk_main();
	return 0;
}

bool mkc_settings_show_about(int tool)
{
	if (tool == TOOL_NONE) return false;
	pid_t pid = fork();
	if (pid < 0) return false;
	if (pid == 0) {
		close_inherited_fds();
		if (tool == TOOL_GTK) {
			mkc_about_dialog_main();
			_exit(0);
		}
		int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
		if (devnull >= 0) {
			dup2(devnull, STDOUT_FILENO);
			dup2(devnull, STDERR_FILENO);
		}
		char text[512];
		snprintf(text, sizeof(text),
		         "鼠标键 MouseKeyControl %s（%d）\n"
		         "把数字小键盘变成鼠标。\n项目地址：%s",
		         MKC_VERSION, MKC_BUILD_NO, MKC_PROJECT_URL);
		if (tool == TOOL_ZENITY)
			execlp("zenity", "zenity", "--info", "--no-wrap",
			       "--title=关于 鼠标键", "--text", text,
			       (char *)NULL);
		else
			execlp("yad", "yad", "--title=关于 鼠标键",
			       "--text", text, "--button=确定:0", (char *)NULL);
		_exit(127);
	}
	return true;
}

bool mkc_settings_open(mkc_settings *s, const mkc_config *c, int tool,
                       const char *self_exe)
{
	memset(s, 0, sizeof(*s));
	s->fd = -1;
	s->tool = tool;
	if (tool == TOOL_NONE) return false;

	char speed[16], accel[16], mms[16], ctrl[16], shift[16];
	char nudge[16], tap[16];
	snprintf(speed, sizeof(speed), "%.2f", c->speed);
	snprintf(accel, sizeof(accel), "%.2f", c->acceleration);
	snprintf(mms, sizeof(mms), "%.2f", c->max_move_speed);
	snprintf(ctrl, sizeof(ctrl), "%.2f", c->ctrl_boost);
	snprintf(shift, sizeof(shift), "%.2f", c->shift_slow);
	snprintf(nudge, sizeof(nudge), "%d", c->nudge_pixels);
	snprintf(tap, sizeof(tap), "%d", c->tap_threshold_ms);
	const char *slash_label = mkc_slash_label(c->slash_action);
	const char *five_label = mkc_five_label(c->five_hold_action);

	int out[2];
	if (pipe2(out, O_CLOEXEC) != 0) return false;

	pid_t pid = fork();
	if (pid < 0) {
		close(out[0]);
		close(out[1]);
		return false;
	}
	if (pid == 0) {
		close(out[0]);
		dup2(out[1], STDOUT_FILENO);   /* 先把 stdout 接到结果管道 */
		close_inherited_fds();         /* 再关闭 ≥3 的继承 fd（fd 1 已是管道，不受影响） */
		close(out[1]);
		int devnull = open("/dev/null", O_WRONLY | O_CLOEXEC);
		if (devnull >= 0) dup2(devnull, STDERR_FILENO);
		if (tool == TOOL_GTK) {
			/* 以自身为子进程运行内置对话框 */
			execl(self_exe, self_exe, "--settings-dialog",
			      speed, accel, mms, ctrl, shift, nudge, tap,
			      slash_label, five_label,
			      (char *)NULL);
			_exit(127);
		}
		if (tool == TOOL_ZENITY)
			execlp("zenity", "zenity", "--forms",
			       "--title=鼠标键 设置",
			       "--text=当前值未回显；可直接输入新值。修改后立即生效。",
			       "--add-entry", "指针速度 (0.1 – 1.5)",
			       "--add-entry", "指针加速度 (0.5 – 10.0)",
			       "--add-entry", "最高移动速度 (0.4 – 1.5)",
			       "--add-entry", "Ctrl 即时加速 (1.0 – 8.0，1=关)",
			       "--add-entry", "Shift 即时减速 (1.0 – 8.0，1=关)",
			       "--add-entry", "轻点微调步进 (2 – 15 像素)",
			       "--add-entry", "轻点阈值 (100 – 300 毫秒)",
			       "--add-combo", "「/」键功能",
			       "--combo-values", "中键单击|Ctrl+左键单击|Ctrl+V 粘贴",
			       "--add-combo", "「5」键长按（1 秒）",
			       "--combo-values", "锁定左键|左键双击",
			       "--separator=|",
			       "--extra-button", "恢复默认",
			       (char *)NULL);
		else
			execlp("yad", "yad", "--form",
			       "--title=鼠标键 设置",
			       "--field=指针速度 (0.1 – 1.5)", speed,
			       "--field=指针加速度 (0.5 – 10.0)", accel,
			       "--field=最高移动速度 (0.4 – 1.5)", mms,
			       "--field=Ctrl 即时加速 (1.0 – 8.0，1=关)", ctrl,
			       "--field=Shift 即时减速 (1.0 – 8.0，1=关)", shift,
			       "--field=轻点微调步进 (2 – 15 像素)", nudge,
			       "--field=轻点阈值 (100 – 300 毫秒)", tap,
			       "--field=「/」键功能:CB",
			       "中键单击!Ctrl+左键单击!Ctrl+V 粘贴",
			       "--field=「5」键长按（1 秒）:CB",
			       "锁定左键!左键双击",
			       "--separator=|",
			       (char *)NULL);
		_exit(127);
	}
	close(out[1]);
	fcntl(out[0], F_SETFL, O_NONBLOCK);
	s->fd = out[0];
	return true;
}

int mkc_settings_pump(mkc_settings *s)
{
	if (s->fd < 0 || s->eof) return -1;
	for (;;) {
		size_t used = strlen(s->buf);
		if (used >= sizeof(s->buf) - 1) return 0;   /* 满：等结束 */
		ssize_t r = read(s->fd, s->buf + used, sizeof(s->buf) - 1 - used);
		if (r > 0) {
			s->buf[used + r] = '\0';
			continue;
		}
		if (r == 0) {                 /* 对话框关闭，输出结束 */
			s->eof = true;
			close(s->fd);
			s->fd = -1;
			return 1;
		}
		if (errno == EINTR) continue;
		return 0;                     /* EAGAIN：对话框还在 */
	}
}

void mkc_settings_take(mkc_settings *s, char *line, size_t n)
{
	char *p = s->buf;
	while (*p == '\n' || *p == ' ' || *p == '\r') p++;
	char *e = p + strlen(p);
	while (e > p && (e[-1] == '\n' || e[-1] == ' ' || e[-1] == '\r')) e--;
	*e = '\0';
	snprintf(line, n, "%s", p);
	s->buf[0] = '\0';
	s->eof = false;
}
