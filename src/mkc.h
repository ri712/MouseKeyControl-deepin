/* mkc.h — MouseKeyControl (Linux/deepin) 共享定义
 *
 * 规格来源：仓库根目录 README.md（Windows 版行为说明）。
 * 分层约定：本文件与 config.c / engine.c / util.c 保持纯逻辑 —— 不得引入
 * /dev/input、/dev/uinput、D-Bus、GUI 依赖，单元测试只链接这几个文件。
 */
#ifndef MKC_H
#define MKC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MKC_VERSION "2.3"

/* ---------- 配置（字段名与 README「配置文件」表逐字对齐） ---------- */

typedef struct mkc_config {
	bool    enabled;             /* 总开关                       */
	double  speed;               /* 指针速度     0.1 – 1.5  默认 0.3 */
	double  acceleration;        /* 指针加速度   0.5 – 10.0 默认 4.5 */
	double  max_move_speed;      /* 最高移动速度 0.4 – 1.5  默认 1.1（加速段的天花板） */
	bool    show_tray_icon;      /* 是否显示托盘图标              */
	bool    ignore_num_lock;     /* 忽略 Num Lock 强制控制        */
	bool    accept_injected_keys;/* 接受软件注入的小键盘按键       */
	bool    debug_log;           /* 写 debug.log                 */
	char    slash_action[16];    /* "middle" / "ctrl_left" / "ctrl_v" */
	char    five_hold_action[16];/* "lock"（锁定左键）/ "double_click"（左键双击） */
	double  ctrl_boost;          /* Ctrl 即时加速 1.0 – 8.0  默认 1.0（1=关闭） */
	double  shift_slow;          /* Shift 即时减速 1.0 – 8.0 默认 1.0（1=关闭） */
	int     nudge_pixels;        /* 轻点微调步进 2 – 15     默认 6  */
	int     tap_threshold_ms;    /* 轻点阈值     100 – 300  默认 100 */
} mkc_config;

#define MKC_SPEED_MIN        0.1
#define MKC_SPEED_MAX        1.5
#define MKC_SPEED_DEFAULT    0.3
#define MKC_ACCEL_MIN        0.5
#define MKC_ACCEL_MAX        10.0
#define MKC_ACCEL_DEFAULT    4.5
#define MKC_MMS_MIN          0.4
#define MKC_MMS_MAX          1.5
#define MKC_MMS_DEFAULT      1.1
#define MKC_NUDGE_MIN        2
#define MKC_NUDGE_MAX        15
#define MKC_NUDGE_DEFAULT    6
#define MKC_TAP_MIN_MS       100
#define MKC_TAP_MAX_MS       300
#define MKC_TAP_DEFAULT_MS   100
/* Ctrl 即时加速 / Shift 即时减速：倍率范围（1.0 = 关闭） */
#define MKC_MOD_MIN          1.0
#define MKC_MOD_MAX          8.0
#define MKC_MOD_DEFAULT      1.0

void mkc_config_defaults(mkc_config *c);
/* 把超范围/非法值收敛到允许区间；返回是否发生了改动。 */
bool mkc_config_clamp(mkc_config *c);
/* 从 path 读取 JSON；文件缺失 → 默认值返回 false；解析失败 → 默认值返回 true。
 * 未知字段一律忽略（向后兼容）。 */
bool mkc_config_load(const char *path, mkc_config *c);
/* 原子保存：先写 path.tmp，rename 覆盖，旧内容保留为 path.bak。 */
bool mkc_config_save(const char *path, const mkc_config *c);
/* zenity 表单输出（'|' 分隔）→ 配置；无法解析的字段保持原值。
 * 返回 false 表示内容无效（调用方应报错且不落盘）。 */
bool mkc_config_parse_form(mkc_config *c, const char *line);
/* 「/」键功能的中文名 ↔ 内部值 */
const char *mkc_slash_label(const char *action);   /* "middle" → "中键单击" */
const char *mkc_slack_label_to_action(const char *label); /* 反向 */
/* 「5」键长按动作的中文名 ↔ 内部值 */
const char *mkc_five_label(const char *action);    /* "lock" → "锁定左键" */
const char *mkc_five_label_to_action(const char *label);  /* 反向 */

/* ---------- 引擎输出动作 ---------- */

typedef enum mkc_action_type {
	MKC_ACT_MOVE = 0,     /* dx, dy 像素                              */
	MKC_ACT_BTN,          /* button: 1=左 2=右 3=中; value: 1=down 0=up */
	MKC_ACT_WHEEL,        /* dy: +1 向下一格, -1 向上一格               */
	MKC_ACT_CTRL_BTN,     /* Ctrl+单击: button 字段有效                */
	MKC_ACT_CTRL_V,       /* Ctrl+V 粘贴                              */
	MKC_ACT_FEEDBACK,     /* 纯反馈不注入：触发双击反馈（托盘闪烁）      */
} mkc_action_type;

typedef struct mkc_action {
	mkc_action_type type;
	int dx, dy;           /* MKC_ACT_MOVE */
	int button;           /* MKC_ACT_BTN / MKC_ACT_CTRL_BTN */
	int value;            /* MKC_ACT_BTN */
	int dy_wheel;         /* MKC_ACT_WHEEL */
} mkc_action;

#define MKC_MAX_ACTIONS 16

typedef struct mkc_actions {
	mkc_action a[MKC_MAX_ACTIONS];
	int n;
} mkc_actions;

void mkc_actions_clear(mkc_actions *out);
void mkc_actions_push(mkc_actions *out, mkc_action_type t, int dx, int dy,
                      int button, int value);

/* ---------- 引擎（纯逻辑） ---------- */

/* evdev 按键码（linux/input-event-codes.h，此处固定数值避免测试环境缺头文件） */
enum {
	MKC_KEY_NUMLOCK    = 69,
	MKC_KEY_KPSLASH    = 98,
	MKC_KEY_KPASTERISK = 55,
	MKC_KEY_KPMINUS    = 74,
	MKC_KEY_KPPLUS     = 78,
	MKC_KEY_KPENTER    = 96,
	MKC_KEY_KPDOT      = 83,
	MKC_KEY_KP0        = 82,
	MKC_KEY_KP1        = 79,
	MKC_KEY_KP2        = 80,
	MKC_KEY_KP3        = 81,
	MKC_KEY_KP4        = 75,
	MKC_KEY_KP5        = 76,
	MKC_KEY_KP6        = 77,
	MKC_KEY_KP7        = 71,
	MKC_KEY_KP8        = 72,
	MKC_KEY_KP9        = 73,
	MKC_KEY_LEFTCTRL   = 29,
	MKC_KEY_V          = 47,
	MKC_KEY_1          = 2,
	MKC_KEY_2          = 3,
	MKC_KEY_3          = 4,
	MKC_KEY_4          = 5,
	MKC_KEY_5          = 6,
	MKC_KEY_6          = 7,
	MKC_KEY_7          = 8,
	MKC_KEY_8          = 9,
	MKC_KEY_9          = 10,
	MKC_KEY_0          = 11,
	MKC_KEY_DOT        = 52,
	MKC_KEY_ENTER      = 28,
};

typedef enum mkc_key_kind {
	MKC_K_NONE = 0,
	MKC_K_DIR,        /* 方向键，dir_x/dir_y 有效            */
	MKC_K_LEFT_CLICK, /* 5：短按单击，按住 1 秒锁定左键        */
	MKC_K_DRAG_ON,    /* 0：锁定左键（开始拖拽）              */
	MKC_K_DRAG_OFF,   /* .：释放左键                         */
	MKC_K_RIGHT_CLICK,/* *：右键单击（按住期间保持按下）       */
	MKC_K_SLASH,      /* /：按 slash_action 执行              */
	MKC_K_WHEEL_UP,   /* -：按住持续向上滚                    */
	MKC_K_WHEEL_DOWN, /* +：按住持续向下滚                    */
} mkc_key_kind;

typedef struct mkc_keymap_entry {
	unsigned   code;
	mkc_key_kind kind;
	int dir_x, dir_y;    /* MKC_K_DIR 时有效（-1/0/1） */
} mkc_keymap_entry;

/* 映射表（按 README「按键映射」），以 {0} 结束；tests.c 校验其自洽性 */
const mkc_keymap_entry *mkc_keymap(void);
const mkc_keymap_entry *mkc_keymap_find(unsigned code);

/* 数字模式翻译：小键盘键 → 主键盘键（数字/点/回车；运算符不翻译）。
 * handled=false 表示该键无需翻译（原样回放）。 */
unsigned mkc_numeric_translate(unsigned code, bool *handled);

/* 左键锁定（5 长按 / 0）的识别时长 */
#define MKC_LOCK_MS 1000
/* 双击两下之间的间隔：不留间隔时两次点击落在同一毫秒，
 * 部分程序（如桌面）会当成一次点击（参照 Windows 版 20+20ms） */
#define MKC_DBLCLICK_GAP_MS 30
/* 从基础速度到「指针加速度」倍率的加速时长（README：1.2 秒） */
#define MKC_RAMP_MS 1200
/* 移动 tick 周期；基础速度 = speed × BASE_PX_PER_SEC 像素/秒 */
#define MKC_TICK_MS 15
#define MKC_BASE_PX_PER_SEC 1000.0

typedef struct mkc_engine {
	/* 配置快照（重启后由 main 重新灌入） */
	double speed, acceleration, max_move_speed;
	double ctrl_boost, shift_slow;         /* 修饰键即时调速倍率 */
	int    five_hold_num;                  /* 0=锁定左键 1=左键双击 */
	int    nudge_pixels, tap_threshold_ms;
	int    slash_action_num;   /* 0=middle 1=ctrl_left 2=ctrl_v */

	/* 门控 */
	bool active;              /* enabled && (ignore_num_lock || !num_lock) */

	/* 物理修饰键当前状态（set_mods 更新）：Ctrl 乘 boost / Shift 除以 slow */
	bool mod_ctrl, mod_shift;

	/* 方向键状态（下标 = 映射表中的槽位） */
	struct {
		bool down;
		bool stepped;         /* 该键是否已给过轻点微调（连续移动后置位）    */
	} dir[18];
	int  dir_down_count;
	int  vec_x, vec_y;        /* 当前方向和（对角线归一化在输出时做）        */
	int  last_gx, last_gy;    /* 最近一次非零方向（轻点步进的方向）          */
	long speed_anchor_ms;     /* 速度锚点：连续移动的起算时刻（换向重置）    */
	bool continuous;          /* 已进入连续移动（tap 窗口已过）              */
	double accum_x, accum_y;  /* 亚像素累积                                */

	/* 5 键：none / pressing（短按候选）/ 已锁定 / 双击已触发（仍按住） */
	int  k5_state;            /* 0 无 1 pressing 2 locked 3 dblclick fired  */
	long k5_press_ms;
	bool dblclick_pending;    /* 双击第二下待发（间隔 GAP 后由 tick 补发） */
	long dblclick_second_ms;

	/* 0 / . 锁定左键 */
	bool left_latched;        /* 0 或 5 长按导致的左键保持                  */
	bool left_down;           /* 左键当前是否按下（含单击按下瞬间）          */
	bool right_down;
	bool middle_down;
	bool slash_left_held;     /* 「/」=Ctrl+左键 期间按住的左键              */

	/* 滚轮 */
	bool wheel_up_down, wheel_down_down;
	long next_wheel_ms;
} mkc_engine;

/* 滚轮节奏（毫秒/格）：随「指针速度」加快，钳制 [30,300] */
long wheel_interval_ms(double speed);

void mkc_engine_init(mkc_engine *e, const mkc_config *c);
void mkc_engine_set_config(mkc_engine *e, const mkc_config *c);
/* 物理键盘 Ctrl/Shift 当前是否按住（主循环从 evdev 事件跟踪）。
 * 仅影响按住连续移动的速度：Ctrl 乘 ctrl_boost、Shift 除以 shift_slow
 * （同时按住复合计算），轻点/滚轮不受影响。 */
void mkc_engine_set_mods(mkc_engine *e, bool ctrl, bool shift);
/* 门控变化时调用：失活会释放所有按住的键/按钮（避免卡键）。 */
/* 门控变化时调用：失活会把「按住中的按钮释放」写入 out（可为 NULL）。 */
void mkc_engine_set_active(mkc_engine *e, bool active, long now, mkc_actions *out);
/* 按键事件；返回 true 表示产生了动作（写入 out）。value: 1=down 0=up；2=重复(忽略)。 */
bool mkc_engine_key(mkc_engine *e, unsigned code, int value, long now,
                    mkc_actions *out);
/* 周期推进：连续移动、滚轮、5 键长按判定。 */
void mkc_engine_tick(mkc_engine *e, long now, mkc_actions *out);
/* 主循环定时器是否需要密集 tick（有手势在进行） */
bool mkc_engine_wants_fast(const mkc_engine *e);
/* 托盘图标状态 */
bool mkc_engine_left_down(const mkc_engine *e);
bool mkc_engine_left_latched(const mkc_engine *e);   /* 拖拽/锁定中（0 或 5 长按） */
/* 是否有任何按下的输入在托管中（用于判断能否安全解除独占） */
bool mkc_engine_busy(const mkc_engine *e);

/* ---------- 工具（纯逻辑） ---------- */

int    mkc_clampi(int v, int lo, int hi);
double mkc_clampd(double v, double lo, double hi);
long   mkc_monotonic_ms(void);          /* 便捷：墙钟单调毫秒 */
/* 把 seconds 毫秒化并钳到 [lo,hi] */
long   mkc_interval_ms(long seconds, long lo, long hi);
/* 目录拼接：/a + b → /a/b */
void   mkc_path_join(char *dst, size_t n, const char *dir, const char *name);
bool   mkc_file_exists(const char *path);
bool   mkc_dir_writable(const char *dir);
/* 程序自身目录（/proc/self/exe 所在目录）；失败返回 false */
bool   mkc_self_dir(char *dst, size_t n);
/* 读/写整个小文件（写为原子替换 + 可选 .bak）。 */
bool   mkc_read_file(const char *path, char *buf, size_t n);
bool   mkc_write_file_atomic(const char *path, const char *data, bool keep_bak);

/* ---------- 日志 ---------- */

/* log 初始化：debug=true 时同时写 debug 文件。debug_path 可为 NULL。 */
void mkc_log_init(bool debug, const char *debug_path);
void mkc_log(const char *fmt, ...) __attribute__((format(printf,1,2)));
void mkc_log_close(void);

#endif /* MKC_H */
