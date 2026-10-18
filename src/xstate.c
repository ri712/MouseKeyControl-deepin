/* xstate.c — X 服务器查询：NumLock 状态 + 虚拟键盘重复参数同步（IO 层）
 *
 * Xorg 为每台键盘设备维护独立的 XKB NumLock 状态：经虚拟键盘回放的
 * NumLock 只翻转虚拟设备（及其 master）的状态，物理键盘自己的状态
 * 不变，其指示灯会被 X 按旧状态重新同步——所以物理灯会「亮一下又灭」，
 * 且不能作为状态真相。数字输入的裁决者是 X 的核心键盘状态，
 * 这里用 XkbGetIndicatorState 读取（与 xset q 的 LED mask 同源）。
 *
 * 按键重复参数（delay/interval）在 X11 里按“设备”存储：系统设置只在
 * 变更/登录时刻批量下发到当时在场的设备；本程序每次启动新建的虚拟
 * 键盘会落回 X 默认值（实测 660ms/40ms），导致经它回放的按键重复
 * 变慢。对策：启动后用 mkc_x_adopt_kbd_repeat() 从物理键盘抄写一次。
 *
 * 连接方式：优先环境变量 DISPLAY；systemd 用户服务在登录早期启动时
 * 环境里可能还没有 DISPLAY（桌面尚未导入），此时逐个尝试本地显示号
 * :0..:9（x_open_auto，经 Xlib 走抽象/文件套接字），不依赖环境。
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct _XDisplay XDisplay;

#define XKB_USE_CORE_KBD 0x0100

/* XInput(XI1) 设备信息（XDeviceInfo，ABI 稳定；手写定义避免依赖 libXi 头） */
typedef struct {
	unsigned long  id;
	unsigned long  type;
	char          *name;
	int            num_classes;
	int            use;            /* 1=核心键盘 3=扩展键盘 */
	void          *inputclassinfo;
} mkc_x_dev;

typedef int (*mkc_x_err_fn)(XDisplay *, void *);

static struct {
	void *(*x_open)(const char *);
	int (*x_close)(XDisplay *);
	int (*x_sync)(XDisplay *, int);
	int (*x_free)(void *);
	mkc_x_err_fn (*x_set_error_handler)(mkc_x_err_fn);
	int (*xkb_query_ext)(XDisplay *, int *, int *, int *, int *, int *);
	int (*xkb_get_indicator_state)(XDisplay *, unsigned, unsigned *);
	int (*xkb_get_repeat)(XDisplay *, unsigned, unsigned *, unsigned *);
	int (*xkb_set_repeat)(XDisplay *, unsigned, unsigned, unsigned);
	mkc_x_dev *(*xi_list_devices)(XDisplay *, int *);
} x;

static bool x_loaded;
static bool xi_loaded;
static XDisplay *x_dpy;          /* 持久连接：核对每秒一次，避免反复建连 */

/* 设备中途消失等协议错误：忽略，避免 Xlib 默认处理器把进程中止 */
static int x_error_ignore(XDisplay *d, void *ev)
{
	(void)d; (void)ev;
	return 0;
}

static bool x_load(void)
{
	if (x_loaded) return true;
	void *h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
	if (!h) return false;
	x.x_open = dlsym(h, "XOpenDisplay");
	x.x_close = dlsym(h, "XCloseDisplay");
	x.x_sync = dlsym(h, "XSync");
	x.x_free = dlsym(h, "XFree");
	x.x_set_error_handler = dlsym(h, "XSetErrorHandler");
	x.xkb_query_ext = dlsym(h, "XkbQueryExtension");
	x.xkb_get_indicator_state = dlsym(h, "XkbGetIndicatorState");
	/* 重复参数相关（老系统可能缺）：不作为加载失败的判据 */
	x.xkb_get_repeat = dlsym(h, "XkbGetAutoRepeatRate");
	x.xkb_set_repeat = dlsym(h, "XkbSetAutoRepeatRate");
	if (!x.x_open || !x.x_close || !x.x_sync || !x.x_free ||
	    !x.x_set_error_handler || !x.xkb_query_ext ||
	    !x.xkb_get_indicator_state)
		return false;
	x.x_set_error_handler(x_error_ignore);
	x_loaded = true;
	return true;
}

static bool x_load_xi(void)
{
	if (xi_loaded) return true;
	void *h = dlopen("libXi.so.6", RTLD_LAZY | RTLD_LOCAL);
	if (!h) return false;
	x.xi_list_devices = dlsym(h, "XListInputDevices");
	if (!x.xi_list_devices) return false;
	xi_loaded = true;
	return true;
}

/* 连接 X：优先环境变量 DISPLAY；服务环境里可能没有它（登录早期启动的
 * systemd 用户服务），回落逐个尝试本地显示号 :0..:9（Xlib 自行经
 * 抽象/文件套接字连接）。注意不要用 /tmp/.X11-unix 的文件存在性做预检：
 * 新 X 常走抽象套接字，且沙箱/特殊挂载下该目录可能不可见。 */
static XDisplay *x_open_auto(void)
{
	const char *env = getenv("DISPLAY");
	if (env && *env) {
		XDisplay *d = x.x_open(NULL);
		if (d) return d;
	}
	for (int n = 0; n < 10; n++) {
		char name[16];
		snprintf(name, sizeof(name), ":%d", n);
		XDisplay *d = x.x_open(name);
		if (d) return d;
	}
	return NULL;
}

/* 探测可用的本地显示号：优先沿用环境变量；否则逐个尝试 :0..:9
 * （连接成功即认）。返回静态缓冲中的 ":N"；无法确定时返回 NULL。
 * 供"服务环境缺 DISPLAY"时补全环境变量（设置/帮助对话框等 GUI
 * 子进程需要它才能启动）。 */
const char *mkc_x_probe_display(void)
{
	static char name[16];
	const char *env = getenv("DISPLAY");
	if (env && *env) return env;
	if (name[0]) return name;
	if (!x_load()) return NULL;
	for (int n = 0; n < 10; n++) {
		char cand[16];
		snprintf(cand, sizeof(cand), ":%d", n);
		XDisplay *d = x.x_open(cand);
		if (d) {
			x.x_close(d);
			snprintf(name, sizeof(name), "%s", cand);
			return name;
		}
	}
	return NULL;
}

static XDisplay *x_display(void)
{
	if (!x_load()) return NULL;
	if (!x_dpy) {
		x_dpy = x_open_auto();
		if (!x_dpy) return NULL;
		int opcode = 0, evbase = 0, errbase = 0, major = 1, minor = 0;
		if (!x.xkb_query_ext(x_dpy, &opcode, &evbase, &errbase,
		                     &major, &minor)) {
			x.x_close(x_dpy);
			x_dpy = NULL;
			return NULL;
		}
	}
	return x_dpy;
}

/* 返回 1 = X 认为 NumLock 开；0 = 关；-1 = 不可知（无 X / 无 XKB / 本次失败） */
int mkc_x_numlock_state(void)
{
	XDisplay *dpy = x_display();
	if (!dpy) return -1;
	unsigned state = 0;
	/* Xlib 惯例：Success = 0，所以成功时返回值就是 0 */
	if (x.xkb_get_indicator_state(dpy, XKB_USE_CORE_KBD, &state) != 0) {
		x.x_close(x_dpy);        /* 连接可能已失效：下次重开 */
		x_dpy = NULL;
		return -1;
	}
	/* 指示灯位与 xset q 的 LED mask 一致：bit0=CapsLock，bit1=NumLock */
	return (state & 0x02) ? 1 : 0;
}

/* 把参照键盘（物理键盘优先）的自动重复参数抄写到本程序的虚拟键盘。
 * 返回 0 = 已同步；1 = 设备未就绪（虚拟键盘/参照键盘未出现在 X 里）；
 *      2 = X 暂不可用（登录早期等场景，可稍后重试）；-1 = 无法处理 */
int mkc_x_adopt_kbd_repeat(void)
{
	if (!x_load() || !x_load_xi()) return -1;
	if (!x.xkb_get_repeat || !x.xkb_set_repeat) return -1;
	XDisplay *dpy = x_display();
	if (!dpy) return 2;

	int ndev = 0;
	mkc_x_dev *devs = x.xi_list_devices(dpy, &ndev);
	if (!devs) return 2;
	if (ndev <= 0) { x.x_free(devs); return 2; }

	/* 找虚拟键盘（还没热插拔完成时先回去等） */
	int vdev = 0;
	for (int i = 0; i < ndev; i++) {
		if (devs[i].use != 1 && devs[i].use != 3) continue;
		if (devs[i].name &&
		    strstr(devs[i].name, "MouseKeyControl Virtual Keyboard"))
			vdev = (int)devs[i].id;
	}
	if (!vdev) { x.x_free(devs); return 1; }

	/* 参照：第一遍只认“正经”物理键盘；找不到再放宽到任意键盘设备
	 * （始终排除核心键盘——它自身还是 X 默认值，抄它等于没抄） */
	unsigned rdelay = 0, rint = 0;
	bool rhave = false;
	for (int pass = 0; pass < 2 && !rhave; pass++) {
		for (int i = 0; i < ndev && !rhave; i++) {
			if (devs[i].use != 1 && devs[i].use != 3) continue;
			const char *n = devs[i].name ? devs[i].name : "";
			if (strstr(n, "MouseKeyControl Virtual Keyboard")) continue;
			if (strstr(n, "Virtual core")) continue;
			if (pass == 0 && strstr(n, "XTEST")) continue;
			unsigned d = 0, it = 0;
			if (x.xkb_get_repeat(dpy, (unsigned)devs[i].id, &d, &it) &&
			    d > 0 && it > 0) {
				rdelay = d; rint = it; rhave = true;
			}
		}
	}
	if (!rhave) { x.x_free(devs); return 1; }

	/* 已在目标值：无需重复写入（供运行期守护低频调用）。
	 * 注：桌面设置下发前的"默认值"也照抄（虚拟键盘本就默认，等同无操作）；
	 * 下发落位后的补抄由运行期守护（主循环每 15s 低频核对）兜底。 */
	unsigned vd0 = 0, vi0 = 0;
	if (x.xkb_get_repeat(dpy, (unsigned)vdev, &vd0, &vi0) &&
	    vd0 == rdelay && vi0 == rint) {
		x.x_free(devs);
		return 0;
	}

	/* 写入不等待回复：立即回读一次，确认真正生效（防"假成功"） */
	x.xkb_set_repeat(dpy, (unsigned)vdev, rdelay, rint);
	x.x_sync(dpy, 0);
	unsigned got_d = 0, got_i = 0;
	if (x.xkb_get_repeat(dpy, (unsigned)vdev, &got_d, &got_i) &&
	    got_d == rdelay && got_i == rint) {
		mkc_log("虚拟键盘按键重复参数已同步（delay=%ums interval=%ums，回读确认）",
		        rdelay, rint);
		x.x_free(devs);
		return 0;
	}
	mkc_log("重复参数写入尚未确认（回读 %ums/%ums），稍后重试",
	        got_d, got_i);
	x.x_free(devs);
	return 1;
}
