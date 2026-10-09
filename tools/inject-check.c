/* inject-check — 指针注入链路实机验证：
 * 引擎（真实 engine.c）→ uinput 虚拟鼠标（真实 uinput.c）→ X 服务器。
 * 用法：inject-check   （无参数；输出 PASS/FAIL）
 */
#include "mkc.h"
#include "mkcio.h"
#include <dlfcn.h>
#include <unistd.h>
#include <stdio.h>

/* libX11 经 dlopen 使用（本机无 X11 开发头文件） */
typedef struct _XDisplay XDisplay;
typedef unsigned long XWindow;
static XDisplay *(*x_open)(const char *);
static XWindow (*x_root)(XDisplay *);
static int (*x_query)(XDisplay *, XWindow, XWindow *, XWindow *,
                      int *, int *, int *, int *, unsigned *);
static int (*x_close)(XDisplay *);

static int x_init(void)
{
	void *h = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
	if (!h) return -1;
	x_open   = dlsym(h, "XOpenDisplay");
	x_root   = dlsym(h, "XDefaultRootWindow");
	x_query  = dlsym(h, "XQueryPointer");
	x_close  = dlsym(h, "XCloseDisplay");
	return (x_open && x_root && x_query && x_close) ? 0 : -1;
}

static int x_pointer_y(XDisplay *d, XWindow root, int *mask_out)
{
	XWindow r, ch;
	int rx, ry, wx, wy;
	unsigned mask;
	if (!x_query(d, root, &r, &ch, &rx, &ry, &wx, &wy, &mask))
		return -1;
	if (mask_out) *mask_out = (int)mask;
	return ry;
}

static void apply(mkc_engine *e, const mkc_actions *a, int mouse);

int main(void)
{
	if (x_init() != 0) {
		fprintf(stderr, "libX11 不可用\n");
		return 2;
	}
	XDisplay *d = x_open(NULL);
	if (!d) {
		fprintf(stderr, "无法连接 X 显示\n");
		return 2;
	}
	XWindow root = x_root(d);

	mkc_config c;
	mkc_config_defaults(&c);
	c.speed = 0.3;
	c.acceleration = 6.9;
	c.tap_threshold_ms = 100;
	mkc_engine e;
	mkc_engine_init(&e, &c);
	mkc_actions a;
	mkc_actions_clear(&a);
	mkc_engine_set_active(&e, true, 0, &a);

	int mouse = mkc_uinput_create_mouse();
	if (mouse < 0) {
		fprintf(stderr, "虚拟鼠标创建失败（/dev/uinput 权限？）\n");
		return 2;
	}

	int y0 = x_pointer_y(d, root, NULL);
	if (y0 < 0) { fprintf(stderr, "XQueryPointer 失败\n"); return 2; }

	/* 模拟按住小键盘 2（向下）800ms：越过轻点窗口后连续移动 */
	mkc_actions_clear(&a);
	mkc_engine_key(&e, MKC_KEY_KP2, 1, 0, &a);
	apply(&e, &a, mouse);
	for (long t = 15; t <= 800; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(&e, t, &a);
		apply(&e, &a, mouse);
		usleep(15000);
	}
	mkc_actions_clear(&a);
	mkc_engine_key(&e, MKC_KEY_KP2, 0, 810, &a);
	apply(&e, &a, mouse);

	usleep(100000);
	int y1 = x_pointer_y(d, root, NULL);
	int dy = y1 - y0;
	printf("指针 y: %d → %d（Δ=%d）\n", y0, y1, dy);

	mkc_uinput_destroy(mouse);
	x_close(d);
	if (dy > 20) {
		printf("PASS：引擎→uinput→X 注入链路正常\n");
		return 0;
	}
	printf("FAIL：指针位移不足\n");
	return 1;
}

static void apply(mkc_engine *e, const mkc_actions *a, int mouse)
{
	for (int i = 0; i < a->n; i++) {
		if (a->a[i].type == MKC_ACT_MOVE)
			mkc_uinput_move(mouse, a->a[i].dx, a->a[i].dy);
		else if (a->a[i].type == MKC_ACT_BTN)
			mkc_uinput_button(mouse, a->a[i].button, a->a[i].value);
		else if (a->a[i].type == MKC_ACT_WHEEL)
			mkc_uinput_wheel(mouse, a->a[i].dy_wheel);
	}
}
