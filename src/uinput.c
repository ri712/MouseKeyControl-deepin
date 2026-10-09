/* uinput.c — 虚拟鼠标 / 虚拟键盘：所有指针与回放注入的出口（IO 层）
 *
 * - 鼠标：REL_X/REL_Y 相对移动 + 三键 + REL_WHEEL；
 * - 键盘：按键位图镜像自物理键盘（并集），保证「任何物理键盘能按的键都回放得出去」；
 * - 注入失败（write 报错）由调用方感知 → 触发熔断暂停。
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/uinput.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

#define UINPUT_PATH "/dev/uinput"

/* 打开并登记基础事件类型；位设置完成后必须调用 ui_dev_create()。
 * 顺序铁律：UI_SET_* → UI_DEV_SETUP → UI_DEV_CREATE（创建后再设位会 EINVAL）。 */
static int ui_create(void)
{
	int fd = open(UINPUT_PATH, O_WRONLY | O_CLOEXEC);
	if (fd < 0) return -1;
	if (ioctl(fd, UI_SET_EVBIT, EV_SYN) < 0 ||
	    ioctl(fd, UI_SET_EVBIT, EV_KEY) < 0)
		goto fail;
	return fd;
fail:
	close(fd);
	return -1;
}

static int ui_dev_create(int fd, const char *name, uint16_t bustype)
{
	struct uinput_setup us;
	memset(&us, 0, sizeof(us));
	snprintf(us.name, sizeof(us.name), "%s", name);
	us.id.bustype = bustype;
	us.id.vendor  = 0x1234;
	us.id.product = 0x5678;
	us.id.version = 1;
	if (ioctl(fd, UI_DEV_SETUP, &us) < 0)
		return -1;
	if (ioctl(fd, UI_DEV_CREATE) < 0)
		return -1;
	return fd;
}

int mkc_uinput_create_mouse(void)
{
	int fd = ui_create();
	if (fd < 0) return -1;
	if (ioctl(fd, UI_SET_EVBIT, EV_REL) < 0 ||
	    ioctl(fd, UI_SET_RELBIT, REL_X) < 0 ||
	    ioctl(fd, UI_SET_RELBIT, REL_Y) < 0 ||
	    ioctl(fd, UI_SET_RELBIT, REL_WHEEL) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, BTN_LEFT) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, BTN_RIGHT) < 0 ||
	    ioctl(fd, UI_SET_KEYBIT, BTN_MIDDLE) < 0) {
		close(fd);
		return -1;
	}
	if (ui_dev_create(fd, "MouseKeyControl Virtual Mouse", BUS_USB) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

int mkc_uinput_create_keyboard(const uint8_t *key_bits, size_t n)
{
	int fd = ui_create();
	if (fd < 0) return -1;
	bool ok = true;
	for (unsigned code = 1; ok && code <= KEY_MAX && code / 8 < n; code++) {
		if ((key_bits[code / 8] >> (code % 8)) & 1)
			ok = ioctl(fd, UI_SET_KEYBIT, code) == 0;
	}
	/* 托管功能自身依赖的键（位图镜像之外保底） */
	if (ok) {
		static const unsigned need[] = {
			KEY_LEFTCTRL, KEY_V,
			KEY_KP1, KEY_KP2, KEY_KP3, KEY_KP4, KEY_KP5, KEY_KP6,
			KEY_KP7, KEY_KP8, KEY_KP9, KEY_KP0, KEY_KPDOT,
			KEY_KPPLUS, KEY_KPMINUS, KEY_KPASTERISK, KEY_KPSLASH,
			KEY_NUMLOCK,
		};
		for (size_t i = 0; ok && i < sizeof(need) / sizeof(need[0]); i++)
			ok = ioctl(fd, UI_SET_KEYBIT, need[i]) == 0;
	}
	if (!ok) {
		close(fd);
		return -1;
	}
	if (ui_dev_create(fd, "MouseKeyControl Virtual Keyboard", BUS_USB) < 0) {
		close(fd);
		return -1;
	}
	return fd;
}

void mkc_uinput_destroy(int fd)
{
	if (fd < 0) return;
	ioctl(fd, UI_DEV_DESTROY);
	close(fd);
}

static bool ui_write(int fd, unsigned type, unsigned code, int value)
{
	struct input_event ev = { .type = type, .code = code, .value = value };
	return write(fd, &ev, sizeof(ev)) == (ssize_t)sizeof(ev);
}

bool mkc_uinput_syn(int fd)
{
	return ui_write(fd, EV_SYN, SYN_REPORT, 0);
}

bool mkc_uinput_move(int fd, int dx, int dy)
{
	if (fd < 0) return false;
	if (!ui_write(fd, EV_REL, REL_X, dx)) return false;
	if (!ui_write(fd, EV_REL, REL_Y, dy)) return false;
	return ui_write(fd, EV_SYN, SYN_REPORT, 0);
}

bool mkc_uinput_button(int fd, int button, bool down)
{
	if (fd < 0) return false;
	int code = button == 2 ? BTN_RIGHT : button == 3 ? BTN_MIDDLE : BTN_LEFT;
	return ui_write(fd, EV_KEY, code, down ? 1 : 0) &&
	       ui_write(fd, EV_SYN, SYN_REPORT, 0);
}

bool mkc_uinput_wheel(int fd, int dy)
{
	if (fd < 0) return false;
	/* dy 语义：+1 = 向下滚、-1 = 向上滚（README「+ 向下 / - 向上」）。
	 * evdev 的 REL_WHEEL 约定相反：+1 = 向上，故此处取反。 */
	return ui_write(fd, EV_REL, REL_WHEEL, -dy) &&
	       ui_write(fd, EV_SYN, SYN_REPORT, 0);
}

bool mkc_uinput_key(int fd, unsigned code, bool down)
{
	if (fd < 0) return false;
	return ui_write(fd, EV_KEY, code, down ? 1 : 0) &&
	       ui_write(fd, EV_SYN, SYN_REPORT, 0);
}

/* 诊断：由 uinput fd 反查其 eventN 节点（UI_GET_SYSNAME → /sys/class/input/inputN/eventN） */
bool mkc_uinput_keyboard_node(int fd, char *node, size_t n)
{
	char sysname[32] = "";
	if (fd < 0) return false;
	if (ioctl(fd, UI_GET_SYSNAME(sizeof(sysname)), sysname) < 0 || !sysname[0])
		return false;

	char dirpath[96];
	snprintf(dirpath, sizeof(dirpath), "/sys/class/input/%s", sysname);
	DIR *dp = opendir(dirpath);
	if (!dp) return false;
	bool found = false;
	struct dirent *de;
	while ((de = readdir(dp)) != NULL) {
		if (strncmp(de->d_name, "event", 5) == 0) {
			snprintf(node, n, "/dev/input/%s", de->d_name);
			found = true;
			break;
		}
	}
	closedir(dp);
	return found;
}

/* /proc 扫描：统计除自身外打开了 node 的进程数（判断合成器是否持有虚拟键盘） */
int mkc_count_other_holders(const char *node)
{
	DIR *dp = opendir("/proc");
	if (!dp) return -1;
	pid_t self = getpid();
	int count = 0;
	struct dirent *de;
	char fdlnk[64], target[256];
	while ((de = readdir(dp)) != NULL) {
		if (de->d_name[0] < '0' || de->d_name[0] > '9') continue;
		pid_t pid = (pid_t)atoi(de->d_name);
		if (pid == self) continue;
		snprintf(fdlnk, sizeof(fdlnk), "/proc/%.54s/fd", de->d_name);
		DIR *fdp = opendir(fdlnk);
		if (!fdp) continue;
		struct dirent *fe;
		while ((fe = readdir(fdp)) != NULL) {
			if (fe->d_name[0] < '0' || fe->d_name[0] > '9') continue;
			snprintf(fdlnk, sizeof(fdlnk), "/proc/%.30s/fd/%.20s", de->d_name, fe->d_name);
			ssize_t r = readlink(fdlnk, target, sizeof(target) - 1);
			if (r <= 0) continue;
			target[r] = '\0';
			/* /dev/input/eventN 或 /sys/devices/.../eventN 两种都算 */
			const char *base = strrchr(target, '/');
			if (base && strcmp(base + 1, strrchr(node, '/') + 1) == 0) {
				/* 同名文件未必同设备；再要求路径以 /dev/ 开头或含 /input/event */
				if (strncmp(target, "/dev/input/", 11) == 0 ||
				    strstr(target, "/input/event") != NULL) {
					count++;
					break;
				}
			}
		}
		closedir(fdp);
	}
	closedir(dp);
	return count;
}
