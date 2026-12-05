/* mkcio.h — IO 层接口：evdev / uinput / 托盘 / 设置对话框 */
#ifndef MKCIO_H
#define MKCIO_H

#include "mkc.h"
#include <linux/input.h>

/* 项目地址（「关于…」窗口与通知降级共用） */
#ifndef MKC_PROJECT_URL
#define MKC_PROJECT_URL "https://gitee.com/ri712/MouseKeyControl-deepin"
#endif

/* ================= evdev ================= */

#define MKC_MAX_DEVS 64

typedef struct mkc_evdev_dev {
	int      fd;
	char     node[64];
	char     name[128];
	uint16_t bustype;
	bool     has_numpad;               /* 含小键盘键或 NumLock 键 */
	bool     has_led_numl;             /* 支持 LED_NUML 指示灯     */
	bool     writable;                 /* fd 可写（O_RDWR）：能否点灯 */
	bool     grabbed;
	uint8_t  key_bits[(KEY_MAX + 7) / 8];   /* EV_KEY 位图（回放镜像用） */
} mkc_evdev_dev;

typedef struct mkc_evdev_ctx {
	mkc_evdev_dev dev[MKC_MAX_DEVS];
	int  ndev;
	int  inotify_fd;
} mkc_evdev_ctx;

bool mkc_evdev_open(mkc_evdev_dev *d, const char *node);
void mkc_evdev_close(mkc_evdev_dev *d);
bool mkc_evdev_grab(mkc_evdev_dev *d, bool on);
/* 返回读取的事件数；0 = 无数据；<0 = 设备失效（热拔） */
int  mkc_evdev_read_events(mkc_evdev_dev *d, struct input_event *ev, int max);
bool mkc_evdev_read_led_numl(mkc_evdev_dev *d, bool *on);
bool mkc_evdev_write_led_numl(mkc_evdev_dev *d, bool on);
bool mkc_evdev_is_self(const mkc_evdev_dev *d);
bool mkc_evdev_is_virtual(const mkc_evdev_dev *d);

int  mkc_evdev_watch(void);
bool mkc_evdev_hotplug_pended(int ifd);
void mkc_evdev_scan(mkc_evdev_ctx *ctx, bool accept_virtual);
void mkc_evdev_init(mkc_evdev_ctx *ctx, bool accept_virtual);
void mkc_evdev_shutdown(mkc_evdev_ctx *ctx);

/* ================= X 状态查询 ================= */

/* X 核心键盘的 NumLock 指示状态（数字输入的裁决者）。
 * 返回 1=开 0=关 -1=不可知（无显示/XKB）。 */
int  mkc_x_numlock_state(void);

/* 把参照键盘（物理优先）的自动重复参数同步到本程序虚拟键盘——
 * X11 的重复参数按设备存储，系统设置只在变更时刻批量下发，晚创建的
 * 虚拟键盘会落回 X 默认值（回放按键的重复会变慢）。
 * 返回 0=已同步；1=设备未就绪；2=X 暂不可用（1/2 均可稍后重试）；
 * -1=无法处理。 */
int  mkc_x_adopt_kbd_repeat(void);

/* 探测可用的本地显示号（补全 DISPLAY 用）：返回静态缓冲的 ":N" 或 NULL。 */
const char *mkc_x_probe_display(void);

/* ================= uinput ================= */

/* 创建虚拟鼠标 / 虚拟键盘；失败返回 -1。
 * key_bits 为需要支持的按键位图（通常 = 各物理键盘 EV_KEY 位图的并集）。 */
int  mkc_uinput_create_mouse(void);
int  mkc_uinput_create_keyboard(const uint8_t *key_bits, size_t n);
void mkc_uinput_destroy(int fd);

bool mkc_uinput_move(int fd, int dx, int dy);
bool mkc_uinput_button(int fd, int button, bool down);
bool mkc_uinput_wheel(int fd, int dy);        /* +1 向下一格 / -1 向上一格 */
bool mkc_uinput_key(int fd, unsigned code, bool down);
bool mkc_uinput_syn(int fd);

/* 诊断：虚拟键盘对应的 eventN 节点（UI_GET_SYSNAME）与被其它进程打开数 */
bool mkc_uinput_keyboard_node(int fd, char *node, size_t n);
int  mkc_count_other_holders(const char *node);

/* ================= 托盘（StatusNotifierItem + DBusMenu） ================= */

typedef struct mkc_tray mkc_tray;

/* 菜单项 id（固定布局） */
enum {
	MKC_MENU_ENABLE = 1,       /* 启用鼠标控制（勾选）          */
	MKC_MENU_IGNORE = 2,       /* 忽略 Num Lock（勾选）         */
	MKC_MENU_SEP1   = 3,
	MKC_MENU_SETUP  = 4,       /* 设置…                        */
	MKC_MENU_HELP   = 5,       /* 使用说明                     */
	MKC_MENU_SEP2   = 6,
	MKC_MENU_QUIT   = 7,       /* 退出                         */
	MKC_MENU_ABOUT  = 8,       /* 关于…                        */
};

#define MKC_MENU_ITEMS 8

typedef struct mkc_tray_cbs {
	void (*on_menu)(int id, void *ud);   /* 菜单点击（分隔线不会回调） */
	void (*on_activate)(void *ud);       /* 左键单击 → 打开设置        */
	void *ud;
} mkc_tray_cbs;

/* 连接会话总线并注册 SNI；成功返回 tray 句柄（poll_fd 可加入主循环）。
 * 失败返回 NULL（不阻塞主功能）。 */
mkc_tray *mkc_tray_init(const mkc_tray_cbs *cbs);
int  mkc_tray_poll_fd(mkc_tray *t);
void mkc_tray_dispatch(mkc_tray *t);          /* 处理到达的 DBus 消息 */
void mkc_tray_shutdown(mkc_tray *t);

/* 轻量探测（--check 用）：不注册图标。bus_ok=会话总线可达；watcher_ok=托盘宿主在位 */
bool mkc_tray_probe(bool *bus_ok, bool *watcher_ok);

/* 状态展示 */
void mkc_tray_set_state(mkc_tray *t, const char *icon_suffix,
                        const char *tip_title, const char *tip_body);
void mkc_tray_set_checked(mkc_tray *t, bool enabled, bool ignore_num_lock);
/* Passive 状态：dock 会隐藏图标（重启提示：消失 0.5 秒再出现） */
void mkc_tray_set_passive(mkc_tray *t, bool passive);
/* systemd 看门狗心跳（仅 NOTIFY_SOCKET 存在时生效） */
int  mkc_sd_notify(const char *state);

/* 桌面通知（无对话框工具时的降级提示）；失败静默 */
void mkc_tray_notify(mkc_tray *t, const char *summary, const char *body);

/* ================= 设置对话框 ================= */

typedef struct mkc_settings {
	int  fd;                /* 子进程 stdout 管道；-1 = 无 */
	int  tool;              /* 0=zenity 1=yad */
	bool eof;               /* 子进程已关闭输出（对话框结束） */
	char buf[512];
} mkc_settings;

/* 探测可用对话框工具（zenity → yad）；返回工具编号，-1 = 无 */
int  mkc_settings_probe_tool(void);
const char *mkc_settings_tool_name(int tool);
/* 非阻塞打开设置对话框；成功返回 0，fd 置于 s->fd。
 * self_exe 用于内置 GTK3 对话框（以自身 --settings-dialog 子进程运行）。 */
bool mkc_settings_open(mkc_settings *s, const mkc_config *c, int tool,
                       const char *self_exe);
/* 显示使用说明；无工具时返回 false（调用方降级） */
bool mkc_settings_show_help(const mkc_config *c, int tool);
/* 显示「关于…」窗口（版本 + 编译次数 + 可点击项目地址）；无工具时 false */
bool mkc_settings_show_about(int tool);
/* 关于窗口子进程入口（fork 后直接调用，阻塞至窗口关闭） */
int  mkc_about_dialog_main(void);
/* 帮助窗口子进程入口（fork 后直接调用，阻塞至窗口关闭） */
int  mkc_help_dialog_main(const char *title, const char *text);
/* 主循环调用：读取子进程输出。返回 1 = 已结束（fd 已关），
 * 0 = 仍在运行（数据已入缓冲），-1 = 无对话框。 */
int  mkc_settings_pump(mkc_settings *s);
/* pump 返回 1 后取结果（'|' 分隔的一行；空串 = 用户取消） */
void mkc_settings_take(mkc_settings *s, char *line, size_t n);

/* 内置 GTK3 设置对话框：--settings-dialog 子进程的入口（阻塞至对话框关闭）。
 * argv = {自身, "--settings-dialog", 速度, 加速度, 步进, 阈值, 「/」键标签} */
int mkc_settings_dialog_main(char **argv);

#endif /* MKCIO_H */
