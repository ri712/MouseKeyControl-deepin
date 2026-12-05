/* main.c — 守护进程：事件循环与状态管理（IO 层）
 *
 * NumLock / 模式设计（本机 DDE 键盘服务会拦截 NumLock 并强制回它记住的
 * 状态，X 的 NumLock 不可依赖，见 README-Linux）：
 *  - 程序启用期间独占常驻：小键盘事件全部经我们处理，NumLock 按键被吞掉、
 *    绝不进 X —— 模式切换与点灯完全由我们控制，DDE 无从干预；
 *  - 数字模式：小键盘数字翻译为主键盘数字回放（不依赖 X 的 NumLock）；
 *  - 鼠标模式：小键盘按键交给引擎（现有行为）；
 *  - 其它按键在两种模式下都经虚拟键盘忠实回放（自动重复不回放，
 *    抬起前不解除独占）；
 *  - 灯以我们的状态为准：模式切换、周期对齐都会写，收到外部改写灯的
 *    EV_LED 事件时立即写回；停用期间一切交还 X/DDE；
 *  - 启动后把系统按键重复参数同步到虚拟键盘（X11 按设备存储，晚建的
 *    设备会落回默认值 → 经它回放的按键重复会变慢）；
 *  - 注入通道故障 → 熔断：解除独占、把按键交还系统，3s 起指数退避到 60s。
 */
#define _GNU_SOURCE
#include "mkc.h"
#include "mkcio.h"

#include "buildno_gen.h"    /* MKC_BUILD_NO（Makefile 从 build-number.txt 生成） */

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#define LED_POLL_MS      1000    /* 灯对齐例行兜底（外部 EV_LED 即时纠偏；不对齐时 200ms 追赶） */
#define UINPUT_RETRY_MS  3000    /* 熔断后的首次重试间隔 */
#define UINPUT_RETRY_MAX 60000   /* 退避上限 */
#define NUMLOCK_HOLD_MS  1000    /* 真实长按阈值（部分键盘发固定短脉冲，用双击替代） */

typedef struct app {
	mkc_config    cfg;
	char          cfg_path[512];
	char          debug_path[512];

	mkc_engine    engine;
	mkc_evdev_ctx evdev;

	int  mouse_fd, kbd_fd;        /* uinput */
	bool blocked;                 /* 注入受阻熔断 */
	long retry_at_ms, retry_backoff_ms;

	bool numlock_on;              /* 逻辑 NumLock：开=数字模式 关=鼠标模式 */
	bool grabbed;                 /* 独占中 */
	bool ungrab_pending;          /* 有回放中的键未抬起，延迟解除独占 */
	int  replay_down[32];         /* 已回放按下、尚未抬起的键码 */
	int  replay_down_n;

	long numlock_key_down_ms;     /* 物理 NumLock 键按下时刻；-1 未按 */
	long numlock_last_press_ms;   /* 上一次按下时刻：600ms 内双击 = 重启 */
	long last_led_poll_ms;
	long last_tick_ms;
	long rescan_at_ms;            /* 热插拔后延迟重扫（等 udev 权限就绪） */
	bool restart_hidden;          /* 重启提示：托盘图标已隐藏 */
	long restart_at_ms;           /* 隐藏 0.5 秒后执行重启 */
	bool led_chase;               /* 灯与状态不符：200ms 快速追赶中 */
	bool x_truth_seen;            /* X 状态查询成功过（启动种子用） */
	long kbd_rep_at_ms;           /* 虚拟键盘重复参数同步：下次尝试时刻（0=完成） */
	int  kbd_rep_tries;           /* 已尝试次数 */
	long kbd_rep_guard_ms;        /* 重复参数守护：上次周期核对时刻 */

	/* 修饰键物理状态（Ctrl 即时加速 / Shift 即时减速用）：只统计独占
	 * 设备上的事件；解除独占时清零（此时不再收到抬起事件） */
	bool k_lctrl, k_rctrl, k_lshift, k_rshift;

	/* 双击反馈：托盘图标蓝块闪两下（pressed ↔ 常规交替，每帧 150ms） */
	bool flash_active;
	int  flash_step;              /* 0..3：偶=pressed 奇=常规，≥4 复原 */
	long flash_next_ms;

	mkc_tray     *tray;
	mkc_settings  settings;
	bool          settings_active;

	bool want_quit;
	bool want_restart;
	char self_exe[512];
	char *argv_saved[8];
	int  argc_saved;
} app;

static app A;

static void eval_state(void);
static void refresh_tray(void);
static void enter_blocked(const char *why);
static void apply_actions(const mkc_actions *a);
static void drain_device(int idx, long now);
static void flash_tray(void);

/* ---------- 注入 ---------- */

static void schedule_retry(void)
{
	A.retry_at_ms = mkc_monotonic_ms() + A.retry_backoff_ms;
	A.retry_backoff_ms = A.retry_backoff_ms * 2 > UINPUT_RETRY_MAX
	                     ? UINPUT_RETRY_MAX : A.retry_backoff_ms * 2;
}

static void enter_blocked(const char *why)
{
	if (A.blocked) return;
	A.blocked = true;
	A.retry_backoff_ms = UINPUT_RETRY_MS;
	schedule_retry();
	mkc_log("注入受阻：%s —— 暂停接管，交还按键，%.0fs 后重试",
	        why, UINPUT_RETRY_MS / 1000.0);
	if (A.grabbed) {
		mkc_actions rel;
		mkc_actions_clear(&rel);
		mkc_engine_set_active(&A.engine, false, mkc_monotonic_ms(), &rel);
		A.grabbed = false;
		for (int i = 0; i < A.evdev.ndev; i++)
			mkc_evdev_grab(&A.evdev.dev[i], false);
		A.replay_down_n = 0;        /* 独占已解除，回放记账作废 */
	}
	refresh_tray();
}

static void apply_actions(const mkc_actions *a)
{
	for (int i = 0; i < a->n; i++) {
		const mkc_action *ac = &a->a[i];
		bool ok = true;
		switch (ac->type) {
		case MKC_ACT_MOVE:
			ok = mkc_uinput_move(A.mouse_fd, ac->dx, ac->dy);
			break;
		case MKC_ACT_BTN:
			ok = mkc_uinput_button(A.mouse_fd, ac->button, ac->value);
			break;
		case MKC_ACT_WHEEL:
			ok = mkc_uinput_wheel(A.mouse_fd, ac->dy_wheel);
			break;
		case MKC_ACT_FEEDBACK:
			mkc_log("「5」长按：双击左键（两下间隔 %dms）",
			        (int)MKC_DBLCLICK_GAP_MS);
			flash_tray();          /* 双击反馈：不注入，只闪图标 */
			continue;
		case MKC_ACT_CTRL_BTN:
			if (ac->value)
				ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_LEFTCTRL, true);
			if (ok)
				ok = mkc_uinput_button(A.mouse_fd, ac->button, ac->value);
			if (ok && !ac->value)
				ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_LEFTCTRL, false);
			break;
		case MKC_ACT_CTRL_V:
			if (ok) ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_LEFTCTRL, true);
			if (ok) ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_V, true);
			if (ok) ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_V, false);
			if (ok) ok = mkc_uinput_key(A.kbd_fd, MKC_KEY_LEFTCTRL, false);
			break;
		}
		if (!ok) {
			enter_blocked(strerror(errno));
			return;
		}
	}
}

static bool uinput_setup(void)
{
	if (A.mouse_fd >= 0) { mkc_uinput_destroy(A.mouse_fd); A.mouse_fd = -1; }
	if (A.kbd_fd >= 0)   { mkc_uinput_destroy(A.kbd_fd);   A.kbd_fd = -1; }

	/* 键盘位图 = 各物理键盘 EV_KEY 位图的并集：任何物理键都回放得出去 */
	uint8_t bits[(KEY_MAX + 7) / 8];
	memset(bits, 0, sizeof(bits));
	for (int i = 0; i < A.evdev.ndev; i++)
		for (size_t b = 0; b < sizeof(bits); b++)
			bits[b] |= A.evdev.dev[i].key_bits[b];

	A.mouse_fd = mkc_uinput_create_mouse();
	if (A.mouse_fd < 0) return false;
	A.kbd_fd = mkc_uinput_create_keyboard(bits, sizeof(bits));
	if (A.kbd_fd < 0) {
		mkc_uinput_destroy(A.mouse_fd);
		A.mouse_fd = -1;
		return false;
	}
	return true;
}

/* ---------- 回放 ---------- */

static void replay_remember(unsigned code)
{
	if (A.replay_down_n < (int)(sizeof(A.replay_down) / sizeof(*A.replay_down)))
		A.replay_down[A.replay_down_n++] = (int)code;
}

static void replay_forget(unsigned code)
{
	for (int i = 0; i < A.replay_down_n; i++)
		if (A.replay_down[i] == (int)code) {
			A.replay_down[i] = A.replay_down[--A.replay_down_n];
			return;
		}
}

/* 独占期间让系统看到物理键的唯一通道；value=2 自动重复绝不回放 */
static void replay_key(unsigned code, int value)
{
	if (value == 2) return;
	if (!mkc_uinput_key(A.kbd_fd, code, value == 1)) {
		enter_blocked(strerror(errno));
		return;
	}
	if (value == 1) replay_remember(code);
	else replay_forget(code);
}

/* ---------- 托盘状态 ---------- */

static void refresh_tray(void)
{
	/* 双击反馈闪烁中：按键/状态变化会调用本函数，若此刻把真实状态
	 * 写上去会和闪烁帧互相覆盖（图标跳变）。闪烁优先，闪完由
	 * flash_pump 收尾统一恢复真实状态（≤600ms 内）。 */
	if (A.flash_active) return;
	if (!A.tray) return;
	if (A.blocked) {
		mkc_tray_set_state(A.tray, "disabled",
			"鼠标键：注入被拦截，已暂停接管",
			"按键已交还前台程序，稍后自动重试。");
		return;
	}
	if (!A.cfg.enabled) {
		mkc_tray_set_state(A.tray, "disabled",
			"鼠标键：已禁用",
			"总开关已关闭，小键盘完全交还系统。托盘菜单可重新启用。");
		return;
	}
	if (mkc_engine_left_latched(&A.engine)) {
		mkc_tray_set_state(A.tray, "pressed",
			"鼠标键：已锁定左键",
			"拖拽中 — 按 . （小键盘）释放。");
		return;
	}
	if (!A.grabbed) {
		mkc_tray_set_state(A.tray, "disabled",
			"鼠标键：已停用",
			"独占失败或等待重试，小键盘暂由系统处理。");
		return;
	}
	if (A.engine.active) {
		mkc_tray_set_state(A.tray, "normal", "鼠标键：鼠标模式",
			"小键盘 = 鼠标。按 Num Lock 切换到数字模式。");
		return;
	}
	/* 数字模式用红色禁止符图标（用户选择；且该名字 dock 缓存里已有，
	 * 新增的 -numeric 名字会因 dock 的图标缓存解析失败显示成回退图） */
	mkc_tray_set_state(A.tray, "disabled", "鼠标键：数字模式",
	                   "小键盘 = 数字输入（鼠标已停用）。按 Num Lock 切回鼠标模式。");
}

/* 双击反馈：托盘图标蓝块快速闪两下（与「按住左键」同一张 pressed 图，
 * 交替 4 帧、每帧 150ms（Windows 版 90ms，在 dock 上观感太快，放慢），结束回到真实状态） */
static void flash_tray(void)
{
	if (!A.tray) return;
	A.flash_active = true;
	A.flash_step = 0;
	A.flash_next_ms = 0;          /* 立即显示第一帧 */
}

static void flash_pump(long now)
{
	if (!A.flash_active) return;
	if (now < A.flash_next_ms) return;
	if (A.flash_step >= 3) {      /* 3 帧即两下：蓝-灭-蓝，收尾恢复第 3 次 */
		A.flash_active = false;
		refresh_tray();           /* 闪完回到真实状态 */
		return;
	}
	/* 帧间不动悬停提示（NULL=保留现有 tip）：tooltip 反复重绘会被
	 * 看成图标多闪（尤其鼠标正悬停在托盘图标上时） */
	mkc_tray_set_state(A.tray,
	                   (A.flash_step % 2 == 0) ? "pressed" : "normal",
	                   NULL, NULL);
	A.flash_step++;
	A.flash_next_ms = now + 150;
}

/* ---------- 配置 ---------- */

static void save_config(void)
{
	if (!mkc_config_save(A.cfg_path, &A.cfg))
		mkc_log("配置保存失败：%s", A.cfg_path);
}

static void persist_and_apply(void)
{
	save_config();
	mkc_engine_set_config(&A.engine, &A.cfg);
	mkc_log_init(A.cfg.debug_log, A.cfg.debug_log ? A.debug_path : NULL);
	mkc_tray_set_checked(A.tray, A.cfg.enabled, A.cfg.ignore_num_lock);
}

/* ---------- NumLock 灯 ---------- */

/* 把「逻辑状态」写到所有支持 NumLock 灯的设备（灯只反映状态，不被采纳）。
 * 写入放到 fork 出的子进程执行：EV_LED 写入在个别 USB 键盘上会长时间阻塞
 * （实测冻结现场），而子进程继承的 fd 与父进程是同一打开文件描述
 * （grab 持有者身份不变，写入依然有效），阻塞只影响子进程本身。
 * SIGCHLD 已设为 SIG_IGN，子进程退出后自动回收。 */
static void assert_led(void)
{
	for (int i = 0; i < A.evdev.ndev; i++) {
		if (!A.evdev.dev[i].has_led_numl || !A.evdev.dev[i].writable)
			continue;
		if (getenv("MKC_DBG")) mkc_log("[led%d] fork 前", i);
		pid_t pid = fork();
		if (getenv("MKC_DBG")) mkc_log("[led%d] fork 后 pid=%d", i, (int)pid);
		if (pid == 0) {
			struct input_event ev[2] = {
				{ .type = EV_LED, .code = LED_NUML,
				  .value = A.numlock_on ? 1 : 0 },
				{ .type = EV_SYN, .code = SYN_REPORT, .value = 0 },
			};
			ssize_t r = write(A.evdev.dev[i].fd, ev, sizeof(ev));
			(void)r;
			_exit(0);
		}
	}
}

static bool first_led_state(bool *on)
{
	for (int i = 0; i < A.evdev.ndev; i++) {
		if (!A.evdev.dev[i].has_led_numl) continue;
		if (mkc_evdev_read_led_numl(&A.evdev.dev[i], on)) return true;
		return false;
	}
	return false;
}

/* 运行期灯对齐：NumLock 事件从不进 X（独占+吞掉），但 X 在 Caps/Scroll
 * 等锁定键变化时会拿它那份过时的 NumLock 位整组重写锁灯。这里既做例行
 * 兜底，也被 drain_device 在收到 EV_LED 事件时即时调用（毫秒级写回）。
 * 停用期间灯归 X/DDE 管。 */
static void align_led(void)
{
	if (!A.grabbed) return;
	bool led_on = false;
	if (!first_led_state(&led_on)) return;
	if (led_on != A.numlock_on) {
		assert_led();
		A.led_chase = true;
	} else {
		A.led_chase = false;
	}
}

/* 启动初始化：以 X 的 NumLock 状态为种子（DDE 记忆的值），灯对齐该值 */
static void init_numlock(void)
{
	bool led_on = false;
	bool led_valid = first_led_state(&led_on);
	int xs = mkc_x_numlock_state();

	if (xs >= 0) {
		A.x_truth_seen = true;
		A.numlock_on = xs == 1;
	} else if (led_valid) {
		A.numlock_on = led_on;
	}

	if (led_valid && led_on != A.numlock_on) {
		assert_led();
		mkc_log("物理灯与 X 状态不符，已按 X 对齐");
	}
	mkc_log("NumLock 初始状态：%s（%s）",
	        A.numlock_on ? "开" : "关",
	        xs >= 0 ? "来自 X 服务器" : led_valid ? "来自物理灯" : "默认关");
}

/* ---------- 门控与独占 ---------- */

static void ungrab_all(void)
{
	for (int i = 0; i < A.evdev.ndev; i++)
		mkc_evdev_grab(&A.evdev.dev[i], false);
	A.grabbed = false;
	/* 解除独占后收不到抬起事件：修饰键状态清零（再次接管由事件重建） */
	A.k_lctrl = A.k_rctrl = A.k_lshift = A.k_rshift = false;
	mkc_engine_set_mods(&A.engine, false, false);
}

static void eval_state(void)
{
	if (A.blocked) return;
	bool want_grab = A.cfg.enabled;
	bool want_mouse = A.cfg.enabled &&
	                  (A.cfg.ignore_num_lock || !A.numlock_on);

	long now = mkc_monotonic_ms();
	if (!want_grab) {
		if (A.grabbed) {
			mkc_actions rel;
			mkc_actions_clear(&rel);
			mkc_engine_set_active(&A.engine, false, now, &rel);
			apply_actions(&rel);
			if (A.replay_down_n > 0)
				A.ungrab_pending = true;  /* 等回放中的键抬起 */
			else {
				ungrab_all();
				mkc_log("已停用：交还小键盘");
			}
		}
		refresh_tray();
		return;
	}

	/* 启用：独占常驻（数字/鼠标模式都在独占下由我们翻译） */
	if (!A.grabbed) {
		bool all_ok = true;
		for (int i = 0; i < A.evdev.ndev; i++)
			if (!mkc_evdev_grab(&A.evdev.dev[i], true))
				all_ok = false;
		if (!all_ok) {
			ungrab_all();
			mkc_log("独占键盘失败（可能被其它程序占用），稍后重试");
			refresh_tray();
			return;
		}
		A.grabbed = true;
		A.replay_down_n = 0;
		/* 重新启用时与 X 的 NumLock 状态对齐（停用期间 X/DDE 可能改过） */
		int xs = mkc_x_numlock_state();
		if (xs >= 0 && (xs == 1) != A.numlock_on) {
			A.numlock_on = xs == 1;
			mkc_log("启用：NumLock 与 X 对齐 → %s",
			        A.numlock_on ? "开" : "关");
		}
		want_mouse = A.cfg.ignore_num_lock || !A.numlock_on;
		mkc_log("接管小键盘（独占 %d 台键盘，模式 %s）",
		        A.evdev.ndev, want_mouse ? "鼠标" : "数字");
		assert_led();
		if (getenv("MKC_DBG")) mkc_log("[dbg] grab+led ok");
	}

	if (A.engine.active != want_mouse) {
		mkc_actions rel;
		mkc_actions_clear(&rel);
		if (getenv("MKC_DBG")) mkc_log("[dbg] set_active 前");
		mkc_engine_set_active(&A.engine, want_mouse, now, &rel);
		if (getenv("MKC_DBG")) mkc_log("[dbg] set_active 后");
		apply_actions(&rel);      /* 切到数字模式时释放按住的按钮 */
		if (getenv("MKC_DBG")) mkc_log("[dbg] apply ok");
		mkc_log("模式 → %s", want_mouse ? "鼠标" : "数字");
	}
	if (getenv("MKC_DBG")) mkc_log("[dbg] refresh_tray 前");
	refresh_tray();
	if (getenv("MKC_DBG")) mkc_log("[dbg] eval_state 完成");
}

/* ---------- 设备事件 ---------- */

static void handle_key_event(mkc_evdev_dev *d, unsigned code, int value,
                             long now)
{
	bool physical = !mkc_evdev_is_virtual(d);

	/* 修饰键状态跟踪（Ctrl/Shift 即时调速）：只认物理设备的按下/抬起，
	 * 自动重复（value=2）不翻转状态 */
	if (physical && value != 2) {
		bool down = value == 1;
		bool is_mod = true;
		switch (code) {
		case KEY_LEFTCTRL:   A.k_lctrl  = down; break;
		case KEY_RIGHTCTRL:  A.k_rctrl  = down; break;
		case KEY_LEFTSHIFT:  A.k_lshift = down; break;
		case KEY_RIGHTSHIFT: A.k_rshift = down; break;
		default: is_mod = false; break;
		}
		if (is_mod)
			mkc_engine_set_mods(&A.engine,
			                    A.k_lctrl || A.k_rctrl,
			                    A.k_lshift || A.k_rshift);
	}

	if (code == KEY_NUMLOCK) {
		if (!physical) return;
		if (value == 1) {
			/* 双击（600ms 内第二次按下）= 重启。本机键盘把 NumLock 发成
			 * 固定短脉冲（按住时长不变），长按检测不可用，改用双击。
			 * 第二次按下会把模式翻回原状，净效果 = 原模式 + 重启 */
			if (A.numlock_last_press_ms > 0 &&
			    now - A.numlock_last_press_ms <= 600) {
				A.want_restart = true;
				mkc_log("NumLock 双击：触发重启");
			}
			A.numlock_last_press_ms = now;
			A.numlock_key_down_ms = now;
			if (A.grabbed) {
				/* NumLock 事件绝不进 X（DDE 键盘服务会拦截并强制
				 * 回它记住的状态）——模式切换完全由我们处理点灯 */
				A.numlock_on = !A.numlock_on;
				assert_led();
				mkc_log("NumLock 按下：模式 → %s",
				        A.numlock_on ? "数字" : "鼠标");
				eval_state();
			}
			/* 未独占（已停用）：交给 X/DDE 正常处理，仅记录长按计时 */
		} else {
			if (A.numlock_key_down_ms > 0) {
				long held = now - A.numlock_key_down_ms;
				if (A.cfg.debug_log)
					mkc_log("NumLock 释放：按住 %ld ms%s",
					        held,
					        held >= NUMLOCK_HOLD_MS ? "（≥1s → 重启）" : "");
				if (held >= NUMLOCK_HOLD_MS)
					A.want_restart = true;
			}
			A.numlock_key_down_ms = -1;
		}
		return;
	}

	const mkc_keymap_entry *mapped = mkc_keymap_find(code);
	if (mapped && A.engine.active) {
		mkc_actions a;
		mkc_actions_clear(&a);
		if (mkc_engine_key(&A.engine, code, value, now, &a)) {
			apply_actions(&a);
			refresh_tray();   /* 按住/释放左键 → 托盘图标即时切换 */
		}
		return;
	}
	if (A.grabbed) {
		/* 鼠标模式下未映射的键、或数字模式：回放。
		 * 数字模式把小键盘翻译为主键盘数字——数字输入不依赖 X 的
		 * NumLock 状态（DDE 会拦截/强制它）。 */
		if (!A.engine.active && physical) {
			bool translated;
			unsigned out = mkc_numeric_translate(code, &translated);
			replay_key(out, value);
			return;
		}
		replay_key(code, value);
	}
	/* 停用状态：全部交给系统 */
}

static void drain_device(int idx, long now)
{
	mkc_evdev_dev *d = &A.evdev.dev[idx];
	struct input_event ev[32];
	for (;;) {
		int n = mkc_evdev_read_events(d, ev, 32);
		if (n < 0) {
			mkc_log("设备失效：%s (%s)", d->node, d->name);
			mkc_evdev_close(d);
			A.evdev.dev[idx] = A.evdev.dev[A.evdev.ndev - 1];
			A.evdev.ndev--;
			if (A.grabbed) {
				/* 独占集变化：重新评估（新设备补独占） */
				A.grabbed = false;
				eval_state();
			}
			return;
		}
		if (n == 0) return;
		bool led_touched = false;
		for (int i = 0; i < n; i++) {
			if (ev[i].type == EV_KEY)
				handle_key_event(d, ev[i].code, ev[i].value, now);
			else if (ev[i].type == EV_LED && A.grabbed)
				/* 外部（X/DDE）改写了锁灯：立即纠偏——X 在 Caps/Scroll
				 * 变化时会把含过时 NumLock 位的整组灯重写回物理键盘，
				 * 这里即时写回，把闪窗从最长 1s 压到毫秒级 */
				led_touched = true;
			/* MSC/SW/其余类型：不转发（键值以 EV_KEY 为准） */
		}
		if (led_touched)
			align_led();
	}
}

static void rescan_devices(long now, bool follow_up)
{
	int had = A.evdev.ndev;
	bool was_grabbed = A.grabbed;
	mkc_evdev_scan(&A.evdev, A.cfg.accept_injected_keys);

	/* 设备集合未变（例如我们自己创建虚拟设备触发的 inotify）→ 不折腾独占。
	 * 扫描只追加不替换，数量不变即集合未变。 */
	if (A.evdev.ndev == had) {
		/* 新设备节点可能还没等 udev 应用完权限（open 被拒会被跳过），
		 * 安排一次延迟重扫兜底；兜底自身不再续期，避免变成常驻轮询 */
		if (!follow_up)
			A.rescan_at_ms = now + 600;
		return;
	}
	A.rescan_at_ms = 0;

	mkc_log("键盘设备数变化：%d → %d", had, A.evdev.ndev);
	if (was_grabbed) {
		/* 先整体解除，再按新设备集合重新独占（短暂缝隙可接受） */
		mkc_actions rel;
		mkc_actions_clear(&rel);
		mkc_engine_set_active(&A.engine, false, now, &rel);
		apply_actions(&rel);
		ungrab_all();
		A.replay_down_n = 0;
		A.ungrab_pending = false;
		A.grabbed = false;
		eval_state();
	}
}

/* ---------- 托盘回调 ---------- */

static void do_settings(void)
{
	if (A.settings_active) return;      /* 已开着，不重复弹 */
	int tool = mkc_settings_probe_tool();
	if (tool < 0) {
		/* 无对话框工具：打开配置文件 + 桌面通知 */
		mkc_tray_notify(A.tray, "鼠标键 设置",
		                "未找到对话框组件，已打开配置文件。修改保存后重启程序生效。");
		char cmd[640];
		snprintf(cmd, sizeof(cmd), "xdg-open '%s' >/dev/null 2>&1 &",
		         A.cfg_path);
		if (system(cmd) != 0) { /* 忽略失败 */ }
		return;
	}
	if (mkc_settings_open(&A.settings, &A.cfg, tool, A.self_exe)) {
		A.settings_active = true;
		return;
	}
	mkc_tray_notify(A.tray, "鼠标键 设置", "无法启动设置对话框。");
}

static void do_help(void)
{
	int tool = mkc_settings_probe_tool();
	if (!mkc_settings_show_help(&A.cfg, tool)) {
		mkc_tray_notify(A.tray, "鼠标键 使用说明",
			"7/8/9/4/6/1/2/3=移动  5=单击(按住1秒锁定)  0=拖拽  .=释放\n"
			"*=右键  /=中键或Ctrl  +/-=滚轮  开NumLock=数字  连按两次NumLock=重启");
	}
}

static void do_about(void)
{
	int tool = mkc_settings_probe_tool();
	if (!mkc_settings_show_about(tool))
		mkc_tray_notify(A.tray, "关于 鼠标键",
			"MouseKeyControl " MKC_VERSION "（"
			MKC_BUILD_S "）\n把数字小键盘变成鼠标。\n项目地址："
			MKC_PROJECT_URL);
}

static void on_menu(int id, void *ud)
{
	(void)ud;
	switch (id) {
	case MKC_MENU_ENABLE:
		A.cfg.enabled = !A.cfg.enabled;
		persist_and_apply();
		eval_state();
		mkc_log("总开关 → %s", A.cfg.enabled ? "开" : "关");
		break;
	case MKC_MENU_IGNORE:
		A.cfg.ignore_num_lock = !A.cfg.ignore_num_lock;
		persist_and_apply();
		eval_state();
		mkc_log("忽略 Num Lock → %s", A.cfg.ignore_num_lock ? "开" : "关");
		break;
	case MKC_MENU_SETUP:
		do_settings();
		break;
	case MKC_MENU_HELP:
		do_help();
		break;
	case MKC_MENU_ABOUT:
		do_about();
		break;
	case MKC_MENU_QUIT:
		A.want_quit = true;
		break;
	default:
		break;
	}
}

static void on_activate(void *ud)
{
	(void)ud;
	do_settings();
}

static void poll_settings(void)
{
	if (!A.settings_active) return;
	char line[512];
	mkc_settings_take(&A.settings, line, sizeof(line));
	A.settings_active = false;
	if (!line[0]) return;                 /* 用户取消 */

	if (strncmp(line, "恢复默认", 12) == 0) {
		mkc_config_defaults(&A.cfg);
		persist_and_apply();
		mkc_log("设置已恢复默认");
		return;
	}
	if (mkc_config_parse_form(&A.cfg, line)) {
		persist_and_apply();
		mkc_log("设置已更新：speed=%.2f accel=%.2f ctrl=%.1f shift=%.1f "
		        "nudge=%d tap=%dms /=%s 5=%s",
		        A.cfg.speed, A.cfg.acceleration,
		        A.cfg.ctrl_boost, A.cfg.shift_slow,
		        A.cfg.nudge_pixels, A.cfg.tap_threshold_ms,
		        A.cfg.slash_action, A.cfg.five_hold_action);
	} else {
		mkc_log("设置对话框输出无效，保持原配置");
		mkc_tray_notify(A.tray, "鼠标键 设置",
		                "输入无效，配置未修改。");
	}
}

/* ---------- 单实例 ---------- */

static bool acquire_singleton(void)
{
	const char *runtime = getenv("XDG_RUNTIME_DIR");
	char path[512];
	if (runtime && *runtime)
		snprintf(path, sizeof(path), "%s/mousekeycontrol.lock", runtime);
	else {
		const char *h = getenv("HOME");
		if (!h || !mkc_dir_writable(h)) return true;   /* 无处可锁：放行 */
		char dir[512];
		snprintf(dir, sizeof(dir), "%s/.config", h);
		mkdir(dir, 0755);
		snprintf(path, sizeof(path), "%s/.config/mousekeycontrol.lock", h);
	}
	int fd = open(path, O_RDWR | O_CREAT | O_CLOEXEC, 0600);
	if (fd < 0) return true;            /* 打不开锁文件：放行 */
	if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
		close(fd);
		return false;
	}
	/* fd 有 CLOEXEC：重启 execv 时自动释放，新进程重新持锁 */
	return true;
}

/* ---------- 环境自检（--check） ---------- */

static void run_check(void)
{
	printf("MouseKeyControl %s (Linux) — 环境自检\n", MKC_VERSION);
	printf("=================================================\n\n");

	printf("[配置] ");
	mkc_config c;
	bool exists = mkc_file_exists(A.cfg_path);
	mkc_config_load(A.cfg_path, &c);
	printf("%s%s\n", A.cfg_path, exists ? "" : "（不存在，将用默认值）");
	printf("  enabled=%d speed=%.2f accel=%.2f max=%.2f ctrl=%.1f shift=%.1f\n"
	       "  nudge=%d tap=%dms /=%s 5=%s\n\n",
	       c.enabled, c.speed, c.acceleration, c.max_move_speed,
	       c.ctrl_boost, c.shift_slow,
	       c.nudge_pixels, c.tap_threshold_ms, c.slash_action,
	       c.five_hold_action);

	printf("[输入设备]\n");
	if (A.evdev.ndev == 0)
		printf("  （未找到可读的带小键盘键盘设备）\n");
	for (int i = 0; i < A.evdev.ndev; i++) {
		mkc_evdev_dev *d = &A.evdev.dev[i];
		bool led = false;
		mkc_evdev_read_led_numl(d, &led);
		printf("  %s  %s\n", d->node, d->name);
		printf("      小键盘=%d LED_NUML=%d 当前NumLock灯=%d%s\n",
		       d->has_numpad, d->has_led_numl, led,
		       mkc_evdev_is_virtual(d) ? " [虚拟设备]" : "");
	}
	if (A.evdev.ndev == 0)
		printf("  → 无设备可读：请确认你属于 input 组或设备带 uaccess ACL。\n");
	printf("\n");

	printf("[虚拟设备 /dev/uinput] ");
	int mf = mkc_uinput_create_mouse();
	if (mf < 0) {
		printf("无法创建虚拟鼠标（%s）\n", strerror(errno));
		printf("  → 需要写权限：加入 uinput 组或安装 udev 规则后重新登录。\n");
	} else {
		uint8_t bits[(KEY_MAX + 7) / 8];
		memset(bits, 0, sizeof(bits));
		bits[KEY_V / 8] |= 1 << (KEY_V % 8);
		bits[KEY_LEFTCTRL / 8] |= 1 << (KEY_LEFTCTRL % 8);
		int kf = mkc_uinput_create_keyboard(bits, sizeof(bits));
		if (kf < 0) {
			printf("虚拟键盘创建失败\n");
		} else {
			char node[64];
			printf("创建成功\n");
			if (mkc_uinput_keyboard_node(kf, node, sizeof(node))) {
				int holders = mkc_count_other_holders(node);
				printf("  虚拟键盘节点：%s | 其它进程打开数 = %d%s\n",
				       node, holders,
				       holders > 0 ? "（合成器已接管，回放正常）"
				                   : "（暂无进程打开 —— 独占模式下回放无人接收！）");
			}
			mkc_uinput_destroy(kf);
		}
		mkc_uinput_destroy(mf);
	}
	printf("\n");

	printf("[会话总线] ");
	bool bus_ok = false, watcher_ok = false;
	mkc_tray_probe(&bus_ok, &watcher_ok);
	if (bus_ok)
		printf("可达，StatusNotifierWatcher %s\n",
		       watcher_ok ? "在位（托盘图标可用）"
		                  : "未运行（托盘图标暂不可用）");
	else
		printf("不可用（无桌面会话？）托盘不可用。\n");
	printf("\n");

	printf("[设置对话框] %s\n", mkc_settings_tool_name(mkc_settings_probe_tool()));
	if (mkc_settings_probe_tool() < 0)
		printf("  → 未找到 GTK3/zenity/yad：托盘「设置…」会改为打开配置文件。\n");
	printf("\n自检完成。\n");
}

/* ---------- 启动 ---------- */

static void resolve_config_path(void)
{
	char selfdir[512];
	if (mkc_self_dir(selfdir, sizeof(selfdir)) && mkc_dir_writable(selfdir)) {
		/* 本地/便携运行：配置跟程序走 */
		mkc_path_join(A.cfg_path, sizeof(A.cfg_path), selfdir, "config.json");
		/* 若本地目录从未有配置而用户目录有（历史安装），优先沿用用户配置 */
		char usercfg[512];
		const char *home = getenv("HOME");
		if (!mkc_file_exists(A.cfg_path) && home) {
			snprintf(usercfg, sizeof(usercfg),
			         "%s/.config/mousekeycontrol/config.json", home);
			if (mkc_file_exists(usercfg))
				snprintf(A.cfg_path, sizeof(A.cfg_path), "%s", usercfg);
		}
	} else {
		const char *home = getenv("HOME");
		if (home) {
			char dir[512];
			snprintf(dir, sizeof(dir), "%s/.config/mousekeycontrol", home);
			mkdir(dir, 0755);
			mkc_path_join(A.cfg_path, sizeof(A.cfg_path), dir, "config.json");
		} else {
			snprintf(A.cfg_path, sizeof(A.cfg_path), "config.json");
		}
	}
	char dirpart[512];
	snprintf(dirpart, sizeof(dirpart), "%s", A.cfg_path);
	char *slash = strrchr(dirpart, '/');
	if (slash) {
		*slash = '\0';
		mkc_path_join(A.debug_path, sizeof(A.debug_path), dirpart, "debug.log");
	}
}

static void on_signal(int sig)
{
	if (sig == SIGUSR1) {
		A.want_restart = true;    /* 诊断：触发与长按相同的重启路径 */
		return;
	}
	A.want_quit = true;
}

static void usage(void)
{
	printf("MouseKeyControl %s (Linux/deepin) — 把数字小键盘变成鼠标\n\n"
	       "用法：mousekeycontrold [选项]\n"
	       "  （无参数）  前台运行\n"
	       "  --check     环境自检\n"
	       "  --debug     运行并写调试日志\n"
	       "  --version   显示版本\n"
	       "  --help      本说明\n\n"
	       "信号：SIGUSR1 触发重启（等同 0.6 秒内连按两次 Num Lock）\n",
	       MKC_VERSION);
}

int main(int argc, char **argv)
{
	/* 服务环境可能缺 DISPLAY（登录早期启动的 systemd 用户服务）：
	 * 补上探测到的显示号，否则设置/帮助等 GUI 子进程无法打开 */
	if (!getenv("DISPLAY") || !*getenv("DISPLAY")) {
		const char *d = mkc_x_probe_display();
		if (d && *d) setenv("DISPLAY", d, 1);
	}

	int for_check = 0, debug_flag = 0;
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--check")) for_check = 1;
		else if (!strcmp(argv[i], "--debug")) debug_flag = 1;
		else if (!strcmp(argv[i], "--version")) {
			printf("MouseKeyControl %s\n", MKC_VERSION);
			return 0;
		} else if (!strcmp(argv[i], "--help") || !strcmp(argv[i], "-h")) {
			usage();
			return 0;
		}
		if (!strcmp(argv[i], "--settings-dialog") && argc >= i + 10) {
			/* 内置 GTK3 设置对话框（由托盘以子进程拉起，输出结果行）。
			 * 布局约定：argv[i]=--settings-dialog，其后 9 个值 =
			 * 速度 加速度 最高速度 Ctrl加速 Shift减速 步进 阈值
			 * 「/」键标签 「5」键标签 */
			return mkc_settings_dialog_main(argv + i - 1);
		}
	}

	memset(&A, 0, sizeof(A));
	A.mouse_fd = A.kbd_fd = -1;
	A.evdev.inotify_fd = -1;
	A.numlock_key_down_ms = -1;
	for (int i = 0; i < argc && i < 7; i++)
		A.argv_saved[A.argc_saved++] = argv[i];
	if (readlink("/proc/self/exe", A.self_exe, sizeof(A.self_exe) - 1) < 0)
		A.self_exe[0] = '\0';

	resolve_config_path();
	bool had_cfg = mkc_config_load(A.cfg_path, &A.cfg);
	if (debug_flag) A.cfg.debug_log = true;
	mkc_log_init(A.cfg.debug_log, A.cfg.debug_log ? A.debug_path : NULL);
	if (!had_cfg)
		mkc_log("使用默认配置（%s 不存在）", A.cfg_path);

	/* 启动/重启时默认开启「启用鼠标控制」：托盘里的停用只在当次会话有效，
	 * 下次启动总是以启用状态开始（上次会话里误关的开关不会带过来） */
	if (!A.cfg.enabled) {
		A.cfg.enabled = true;
		save_config();
		mkc_log("总开关已重置为开（启动时默认开启）");
	}

	mkc_evdev_init(&A.evdev, A.cfg.accept_injected_keys);

	if (for_check) {
		run_check();
		return 0;
	}

	if (!acquire_singleton()) {
		fprintf(stderr, "MouseKeyControl 已在运行。\n");
		return 3;
	}

	if (A.cfg.debug_log)
		mkc_log("启动（debug 日志开启）");
	else
		mkc_log("启动");

	if (!uinput_setup())
		enter_blocked("无法创建虚拟输入设备");
	if (!A.blocked)
		mkc_log("虚拟鼠标/键盘就绪");

	mkc_engine_init(&A.engine, &A.cfg);

	/* 初始 NumLock 状态（X 优先，历史脱节自动对齐） */
	A.last_led_poll_ms = mkc_monotonic_ms();
	init_numlock();

	/* 虚拟键盘重复参数同步：X 热插拔枚举通常 0.1~0.5s 完成，
	 * 尽快开始密试（见主循环），把"程序刚重启、图标已回但参数
	 * 还没同步"的慢速空窗压到最短 */
	A.kbd_rep_at_ms = mkc_monotonic_ms() + 60;
	A.kbd_rep_guard_ms = mkc_monotonic_ms() + 15000;

	if (A.cfg.show_tray_icon) {
		mkc_tray_cbs cbs = { on_menu, on_activate, NULL };
		A.tray = mkc_tray_init(&cbs);
		if (!A.tray)
			mkc_log("托盘不可用（无会话总线或缺少 libsystemd）");
		else
			/* 菜单勾选态与实际配置同步（否则 enabled=false 启动时
			 * 菜单仍显示「启用」勾选） */
			mkc_tray_set_checked(A.tray, A.cfg.enabled,
			                     A.cfg.ignore_num_lock);
	}

	signal(SIGINT, on_signal);
	signal(SIGTERM, on_signal);
	signal(SIGUSR1, on_signal);   /* SIGUSR1 = 触发重启（诊断长按路径用） */
	signal(SIGCHLD, SIG_IGN);     /* 对话框子进程自动回收 */
	signal(SIGPIPE, SIG_IGN);

	eval_state();
	mkc_sd_notify("READY=1");
	if (getenv("MKC_DBG")) mkc_log("[dbg] READY 已发");

	/* ---------- 主循环 ---------- */
	long last_tray_dispatch = 0;
	long last_watchdog_ms = mkc_monotonic_ms();
	while (!A.want_quit) {
		long now = mkc_monotonic_ms();

		struct pollfd pfd[80];
		int n = 0;
		for (int i = 0; i < A.evdev.ndev && n < 70; i++) {
			pfd[n].fd = A.evdev.dev[i].fd;
			pfd[n].events = POLLIN;
			pfd[n].revents = 0;
			n++;
		}
		if (A.evdev.inotify_fd >= 0) {
			pfd[n].fd = A.evdev.inotify_fd;
			pfd[n].events = POLLIN;
			pfd[n].revents = 0;
			n++;
		}
		int tray_fd = mkc_tray_poll_fd(A.tray);
		if (tray_fd >= 0) {
			pfd[n].fd = tray_fd;
			pfd[n].events = POLLIN;
			pfd[n].revents = 0;
			n++;
		}
		if (A.settings_active && A.settings.fd >= 0) {
			pfd[n].fd = A.settings.fd;
			pfd[n].events = POLLIN;
			pfd[n].revents = 0;
			n++;
		}

		/* 超时：推进优先级 熔断重试 > 引擎 tick > 灯对齐追赶 > 例行轮询 */
		long timeout = 1000;
		if (A.blocked) {
			long d = A.retry_at_ms - now;
			timeout = d < timeout ? (d > 0 ? d : 0) : timeout;
			if (d < 0) timeout = 0;
		} else if (mkc_engine_wants_fast(&A.engine) || A.ungrab_pending ||
		           A.numlock_key_down_ms > 0) {
			timeout = 15;
		} else if (A.led_chase) {
			timeout = 200;    /* 灯与状态不符：快速写回对齐 */
		} else if (A.restart_hidden) {
			long d = A.restart_at_ms - now;
			if (d < timeout) timeout = d > 0 ? d : 0;
		} else if (A.kbd_rep_at_ms) {
			long d = A.kbd_rep_at_ms - now;
			if (d < timeout) timeout = d > 0 ? d : 0;
		}
		if (A.flash_active) {
			long d = A.flash_next_ms - now;
			if (d < timeout) timeout = d > 0 ? d : 0;
		}

		if (getenv("MKC_DBG")) mkc_log("[dbg] poll 前 n=%d timeout=%ld", n, timeout);
		int r = poll(pfd, (nfds_t)n, (int)timeout);
		if (getenv("MKC_DBG")) mkc_log("[dbg] poll 后 r=%d", r);
		if (r < 0 && errno != EINTR) { mkc_log("poll 错误 %s", strerror(errno)); break; }
		now = mkc_monotonic_ms();

		if (A.want_quit) break;

		/* 键盘事件 */
		for (int i = A.evdev.ndev - 1; i >= 0; i--) {
			if (i >= A.evdev.ndev) continue;
			short rev = 0;
			for (int j = 0; j < n; j++)
				if (pfd[j].fd == A.evdev.dev[i].fd) rev = pfd[j].revents;
			if (!rev) continue;
			if (rev & (POLLERR | POLLHUP | POLLNVAL)) {
				mkc_log("设备失效：%s", A.evdev.dev[i].node);
				bool was_grabbed = A.grabbed;
				mkc_evdev_close(&A.evdev.dev[i]);
				A.evdev.dev[i] = A.evdev.dev[A.evdev.ndev - 1];
				A.evdev.ndev--;
				if (was_grabbed) {
					A.grabbed = false;
					eval_state();
				}
				continue;
			}
			if (rev & POLLIN) drain_device(i, now);
		}

		/* 热插拔 */
		for (int j = 0; j < n; j++)
			if (pfd[j].fd == A.evdev.inotify_fd && (pfd[j].revents & POLLIN)) {
				if (mkc_evdev_hotplug_pended(A.evdev.inotify_fd))
					rescan_devices(now, false);
			}
		/* 延迟重扫（udev 权限就绪后新设备才能打开） */
		if (A.rescan_at_ms && now >= A.rescan_at_ms) {
			A.rescan_at_ms = 0;
			rescan_devices(now, true);
		}

		/* 托盘：到达的消息 + 注册重试（dispatch 内部自管理，非阻塞） */
		if (A.tray) {
			bool notified = false;
			for (int j = 0; j < n; j++)
				if (pfd[j].fd == tray_fd && (pfd[j].revents & POLLIN))
					notified = true;
			if (notified || timeout == 0)
				mkc_tray_dispatch(A.tray);
		}

		/* 设置对话框输出 */
		if (A.settings_active && A.settings.fd >= 0) {
			if (mkc_settings_pump(&A.settings) == 1)
				poll_settings();  /* 对话框结束 → 解析结果 */
		}

		/* 双击反馈：托盘图标闪烁推进（每帧 150ms） */
		flash_pump(now);

		/* 引擎 tick：连续移动 / 滚轮 / 5 键长按 / 双击第二下 */
		if (!A.blocked &&
		    mkc_engine_wants_fast(&A.engine) &&
		    now - A.last_tick_ms >= 15) {
			A.last_tick_ms = now;
			mkc_actions a;
			mkc_actions_clear(&a);
			mkc_engine_tick(&A.engine, now, &a);
			apply_actions(&a);
			/* 5 长按满 1 秒转锁定的瞬间，托盘图标立即变蓝
			 * （set_state 内部去重，状态未变时零开销） */
			refresh_tray();
		}

		/* 熔断重试 */
		if (A.blocked && now >= A.retry_at_ms) {
			mkc_log("重试创建虚拟输入设备…");
			if (uinput_setup()) {
				A.blocked = false;
				mkc_log("虚拟输入设备恢复，继续接管");
				eval_state();
			} else {
				schedule_retry();
				mkc_log("仍失败，%.0fs 后再试",
				        A.retry_backoff_ms / 1000.0);
			}
		}

		/* 延迟解除独占 */
		if (A.ungrab_pending && A.replay_down_n == 0 && A.grabbed) {
			A.ungrab_pending = false;
			ungrab_all();
			mkc_log("交还小键盘（回放清空后）");
			refresh_tray();
		}

		/* 灯对齐（独占时；停用时灯归 X/DDE 管） */
		if (now - A.last_led_poll_ms >= LED_POLL_MS) {
			A.last_led_poll_ms = now;
			align_led();
		}

		/* 重复参数守护：低频核对（错过桌面设置下发的兜底；启动
		 * 同步进行中不重复触发。adopt 幂等：已一致则无操作） */
		if (A.kbd_rep_at_ms == 0 && now - A.kbd_rep_guard_ms >= 15000) {
			A.kbd_rep_guard_ms = now;
			(void)mkc_x_adopt_kbd_repeat();
		}

		/* 虚拟键盘重复参数：X 枚举到设备后从物理键盘抄写一次。
		 * 设备热插拔枚举通常 0.1~0.5s：先以 50ms 密试 ~1s，尽早
		 * 同步（压短重启后的慢速空窗）；若 X 尚未就绪、或桌面
		 * 设置尚未下发（登录早期）则退避 3s 重试，总窗口约 100s。 */
		if (A.kbd_rep_at_ms && now >= A.kbd_rep_at_ms) {
			int adv = mkc_x_adopt_kbd_repeat();
			if (adv == 0) {
				A.kbd_rep_at_ms = 0;
			} else if (A.kbd_rep_tries < 55) {
				A.kbd_rep_tries++;
				A.kbd_rep_at_ms = now + (A.kbd_rep_tries <= 20 ? 50 : 3000);
			} else {
				A.kbd_rep_at_ms = 0;
			}
		}

		/* 托盘周期性推进（注册重试计时在 dispatch 内） */
		if (A.tray && now - last_tray_dispatch >= 1000) {
			last_tray_dispatch = now;
			mkc_tray_dispatch(A.tray);
		}

		/* 长按 NumLock ≥1 秒：按住期间直接触发（无需等到松开——
		 * 实测用户感知的「1 秒」往往只有 200ms，松开时机不可靠） */
		if (A.numlock_key_down_ms > 0 && !A.want_restart &&
		    now - A.numlock_key_down_ms >= NUMLOCK_HOLD_MS) {
			A.want_restart = true;
			mkc_log("NumLock 长按 ≥1 秒（按住中触发）");
		}

		/* systemd 看门狗心跳（作为用户服务运行时 NOTIFY_SOCKET 存在；
		 * 进程若冻死在内核 D 状态，心跳停止 → systemd 自动杀掉并重启） */
		if (now - last_watchdog_ms >= 10000) {
			last_watchdog_ms = now;
			mkc_sd_notify("WATCHDOG=1");
		}

		/* 长按 NumLock 重启：托盘图标消失 0.5 秒（视觉提示）→ 原地 exec，
		 * 新实例重新注册后图标回来，配置也从零加载 */
		if (A.want_restart && !A.restart_hidden) {
			mkc_log("长按 Num Lock：重启（托盘图标先隐藏 0.5 秒）");
			mkc_tray_set_passive(A.tray, true);
			A.restart_hidden = true;
			A.restart_at_ms = mkc_monotonic_ms() + 500;
		} else if (A.restart_hidden && now >= A.restart_at_ms) {
			mkc_log("重启程序");
			execv(A.self_exe, A.argv_saved);
			mkc_log("重启失败（%s），退出", strerror(errno));
			break;
		}
	}

	mkc_log("退出");
	if (A.tray) mkc_tray_shutdown(A.tray);
	mkc_evdev_shutdown(&A.evdev);
	if (A.mouse_fd >= 0) mkc_uinput_destroy(A.mouse_fd);
	if (A.kbd_fd >= 0) mkc_uinput_destroy(A.kbd_fd);
	mkc_log_close();
	return 0;
}
