/* evdev.c — 输入设备扫描、读取、独占（EVIOCGRAB）、NumLock LED（IO 层）
 *
 * 关键事实（Linux 特有）：
 *  - evdev 事件对所有打开者广播，未独占时我们只是观察者，不消费；
 *  - 独占后只有我们能读到事件，其它键必须经虚拟键盘回放；
 *  - 独占只拦“其它通道”的注入（sysfs LED 类、控制台 kbd 路径）；经本
 *    evdev 节点写入的 EV_LED（合成器/libinput 走这条）不受影响——X 在
 *    Caps/Scroll 变化时会用它那份过时的 NumLock 位整组重写锁灯，所以灯
 *    由我们自己写，并在收到 EV_LED 事件时即时纠偏（见 main.c）；
 *  - 内核不会自动翻转 NumLock：锁定态由用户空间（合成器）维护。
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <fcntl.h>
#include <linux/input.h>
#include <string.h>
#include <sys/inotify.h>
#include <unistd.h>

/* 我们自己的虚拟设备名前缀：永远跳过（避免事件回环） */
static const char SELF_PREFIX[] = "MouseKeyControl Virtual";

static bool bit_test(const uint8_t *bits, unsigned bit)
{
	return (bits[bit / 8] >> (bit % 8)) & 1;
}

/* 有小键盘的键盘设备（或带 NumLock 键）：我们要托管的设备 */
static bool has_numpad_keys(const uint8_t *key)
{
	static const unsigned codes[] = {
		KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
		KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
		KEY_KPPLUS, KEY_KPMINUS, KEY_KPASTERISK, KEY_KPSLASH,
	};
	for (size_t i = 0; i < sizeof(codes) / sizeof(codes[0]); i++)
		if (bit_test(key, codes[i])) return true;
	return bit_test(key, KEY_NUMLOCK);
}

bool mkc_evdev_open(mkc_evdev_dev *d, const char *node)
{
	memset(d, 0, sizeof(*d));
	snprintf(d->node, sizeof(d->node), "%s", node);
	/* O_RDWR：独占期间写 EV_LED 点灯必须是「grab 持有者」且 fd 可写；
	 * 只读打开时 write 直接 EBADF，灯永远改不动 */
	d->fd = open(node, O_RDWR | O_CLOEXEC | O_NONBLOCK);
	if (d->fd < 0) {
		d->fd = open(node, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
		if (d->fd < 0) return false;
		d->writable = false;
	} else {
		d->writable = true;
	}

	char name[256] = "";
	if (ioctl(d->fd, EVIOCGNAME(sizeof(name) - 1), name) < 0) name[0] = '\0';
	snprintf(d->name, sizeof(d->name), "%s", name);

	struct input_id id;
	if (ioctl(d->fd, EVIOCGID, &id) == 0) d->bustype = id.bustype;

	uint8_t ev_bits[(EV_MAX + 7) / 8] = {0};
	uint8_t key[(KEY_MAX + 7) / 8] = {0};
	uint8_t led[(LED_MAX + 7) / 8] = {0};
	if (ioctl(d->fd, EVIOCGBIT(0, sizeof(ev_bits)), ev_bits) < 0 ||
	    !bit_test(ev_bits, EV_KEY)) {
		close(d->fd);
		d->fd = -1;
		return false;
	}
	ioctl(d->fd, EVIOCGBIT(EV_KEY, sizeof(key)), key);
	memcpy(d->key_bits, key, sizeof(key));
	d->has_led_numl =
		ioctl(d->fd, EVIOCGBIT(EV_LED, sizeof(led)), led) >= 1 &&
		bit_test(led, LED_NUML);      /* 返回值=复制字节数，非 0 */

	d->has_numpad = has_numpad_keys(key);
	return true;
}

void mkc_evdev_close(mkc_evdev_dev *d)
{
	if (d->fd >= 0) {
		if (d->grabbed) ioctl(d->fd, EVIOCGRAB, 0);
		close(d->fd);
	}
	memset(d, 0, sizeof(*d));
	d->fd = -1;
}

bool mkc_evdev_grab(mkc_evdev_dev *d, bool on)
{
	if (d->fd < 0 || d->grabbed == on) return d->grabbed == on;
	if (ioctl(d->fd, EVIOCGRAB, (void *)(long)(on ? 1 : 0)) != 0) return false;
	d->grabbed = on;
	return true;
}

int mkc_evdev_read_events(mkc_evdev_dev *d, struct input_event *ev, int max)
{
	if (d->fd < 0) return -1;
	ssize_t r = read(d->fd, ev, (size_t)max * sizeof(*ev));
	if (r < 0) {
		if (errno == EAGAIN || errno == EINTR) return 0;
		return -1;                       /* 设备热拔（ENODEV 等） */
	}
	return (int)(r / sizeof(*ev));
}

bool mkc_evdev_read_led_numl(mkc_evdev_dev *d, bool *on)
{
	uint8_t state[(LED_MAX + 7) / 8] = {0};
	if (d->fd < 0 ||
	    ioctl(d->fd, EVIOCGLED(sizeof(state)), state) < 1)
		return false;                 /* 返回值=复制字节数 */

	*on = bit_test(state, LED_NUML);
	return true;
}

bool mkc_evdev_write_led_numl(mkc_evdev_dev *d, bool on)
{
	if (d->fd < 0 || !d->has_led_numl || !d->writable) return false;
	/* 独占期间只有持有者（我们）的写入会被接受；这同时更新内核位图与物理灯 */
	struct input_event ev[2] = {
		{ .type = EV_LED, .code = LED_NUML, .value = on ? 1 : 0 },
		{ .type = EV_SYN, .code = SYN_REPORT, .value = 0 },
	};
	return write(d->fd, ev, sizeof(ev)) == (ssize_t)sizeof(ev);
}

bool mkc_evdev_is_self(const mkc_evdev_dev *d)
{
	return strncmp(d->name, SELF_PREFIX, sizeof(SELF_PREFIX) - 1) == 0;
}

bool mkc_evdev_is_virtual(const mkc_evdev_dev *d)
{
	return d->bustype == BUS_VIRTUAL;
}

/* ---------- 热插拔监听 ---------- */

int mkc_evdev_watch(void)
{
	int fd = inotify_init1(IN_CLOEXEC | IN_NONBLOCK);
	if (fd < 0) return -1;
	/* 只监听节点“增删”（即插拔）。绝不能监听 IN_CLOSE_WRITE：扫描本身
	 * 会以 O_RDWR 遍历开/闭每个节点，关闭动作会生成 CLOSE_WRITE 事件，
	 * 与“扫描”形成自激循环（实测：每秒上万次 open/close + RCU 同步，
	 * 持续吃掉约 40% CPU）。 */
	if (inotify_add_watch(fd, "/dev/input",
	                      IN_CREATE | IN_DELETE) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

bool mkc_evdev_hotplug_pended(int ifd)
{
	char buf[4096];
	bool any = false;
	for (;;) {
		ssize_t r = read(ifd, buf, sizeof(buf));
		if (r <= 0) break;
		any = true;
	}
	return any;
}

/* 重新扫描 /dev/input/event*。ctx 里已有且仍有效的设备保留。
 * accept_virtual=false 时跳过虚拟总线设备（忽略软件注入的按键）。 */
void mkc_evdev_scan(mkc_evdev_ctx *ctx, bool accept_virtual)
{
	DIR *dp = opendir("/dev/input");
	if (!dp) return;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (strncmp(de->d_name, "event", 5) != 0) continue;
		char node[64];
		snprintf(node, sizeof(node), "/dev/input/%.52s", de->d_name);

		/* 已在列表中的设备跳过 */
		bool known = false;
		for (int i = 0; i < ctx->ndev; i++)
			if (strcmp(ctx->dev[i].node, node) == 0) known = true;
		if (known) continue;

		mkc_evdev_dev d;
		if (!mkc_evdev_open(&d, node)) continue;   /* 打不开：无权限等 */
		if (mkc_evdev_is_self(&d)) { mkc_evdev_close(&d); continue; }
		if (!d.has_numpad) { mkc_evdev_close(&d); continue; }  /* 与我们无关 */
		if (!accept_virtual && mkc_evdev_is_virtual(&d)) {
			mkc_evdev_close(&d);
			continue;
		}
		if (ctx->ndev >= (int)(sizeof(ctx->dev) / sizeof(ctx->dev[0]))) {
			mkc_evdev_close(&d);
			continue;
		}
		ctx->dev[ctx->ndev++] = d;
	}
	closedir(dp);
	/* 已消失设备的检测交给主循环 poll 的 POLLERR/POLLHUP，这里不探测，
	 * 否则非阻塞 read 会与主循环抢事件。 */
}

void mkc_evdev_init(mkc_evdev_ctx *ctx, bool accept_virtual)
{
	memset(ctx, 0, sizeof(*ctx));
	for (int i = 0; i < (int)(sizeof(ctx->dev) / sizeof(ctx->dev[0])); i++)
		ctx->dev[i].fd = -1;
	ctx->ndev = 0;
	ctx->inotify_fd = mkc_evdev_watch();
	mkc_evdev_scan(ctx, accept_virtual);
}

void mkc_evdev_shutdown(mkc_evdev_ctx *ctx)
{
	for (int i = 0; i < ctx->ndev; i++)
		mkc_evdev_close(&ctx->dev[i]);
	ctx->ndev = 0;
	if (ctx->inotify_fd >= 0) close(ctx->inotify_fd);
	ctx->inotify_fd = -1;
}
