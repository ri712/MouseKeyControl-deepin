/* engine.c — 按键映射与移动/点击状态机（纯逻辑，可测试）
 *
 * 行为规格（README「按键映射」「移动手感」）：
 *  - 方向键轻点（< 轻点阈值）不出连续移动，松开时走 nudge_pixels 一步；
 *  - 按住超过阈值开始连续移动，并在 1.2 秒内按平滑曲线（smoothstep）
 *    从基础速度加速到 speed×acceleration；
 *  - 加键、减键、换向都算新手势：速度立刻回到基础值重新加速（不打断移动）；
 *  - 对角线归一化；亚像素余量累积到下一帧；
 *  - 5：短按＝左键单击（锁定模式按下即按下；双击模式松开时完成），
 *    按住 1 秒＝按设置执行「锁定左键」（默认，再按一下解除）或
 *    「左键双击」（触发时托盘图标闪两下反馈）；
 *  - 0：锁定左键（开始拖拽）；.：释放左键；
 *  - *：右键（按住保持按下）；/：中键 / Ctrl+左键 / Ctrl+V（设置选择）；
 *  - +/-：按住持续向下/向上滚动，速度受「指针速度」影响；
 *  - 按住连续移动时：Ctrl 立即乘「Ctrl 即时加速」倍率、Shift 立即除以
 *    「Shift 即时减速」倍率（同时按住复合计算；作用于「最高移动速度」
 *    封顶之后；轻点与滚轮不受影响）。
 */
#define _GNU_SOURCE
#include "mkc.h"

#include <math.h>
#include <string.h>

/* 左键锁定（5 长按）的识别时长：README「按住 1 秒」 */
#ifndef MKC_LOCK_MS
#define MKC_LOCK_MS 1000
#endif
#ifndef MKC_RAMP_MS
#define MKC_RAMP_MS 1200
#endif
#ifndef MKC_TICK_MS
#define MKC_TICK_MS 15
#endif
#ifndef MKC_BASE_PX_PER_SEC
#define MKC_BASE_PX_PER_SEC 1000.0
#endif

/* ---------- 映射表 ---------- */

static const mkc_keymap_entry KEYMAP[] = {
	{ MKC_KEY_KP7, MKC_K_DIR, -1, -1 },
	{ MKC_KEY_KP8, MKC_K_DIR,  0, -1 },
	{ MKC_KEY_KP9, MKC_K_DIR,  1, -1 },
	{ MKC_KEY_KP4, MKC_K_DIR, -1,  0 },
	{ MKC_KEY_KP6, MKC_K_DIR,  1,  0 },
	{ MKC_KEY_KP1, MKC_K_DIR, -1,  1 },
	{ MKC_KEY_KP2, MKC_K_DIR,  0,  1 },
	{ MKC_KEY_KP3, MKC_K_DIR,  1,  1 },
	{ MKC_KEY_KP5,        MKC_K_LEFT_CLICK,  0, 0 },
	{ MKC_KEY_KP0,        MKC_K_DRAG_ON,     0, 0 },
	{ MKC_KEY_KPDOT,      MKC_K_DRAG_OFF,    0, 0 },
	{ MKC_KEY_KPASTERISK, MKC_K_RIGHT_CLICK, 0, 0 },
	{ MKC_KEY_KPSLASH,    MKC_K_SLASH,       0, 0 },
	{ MKC_KEY_KPMINUS,    MKC_K_WHEEL_UP,    0, 0 },
	{ MKC_KEY_KPPLUS,     MKC_K_WHEEL_DOWN,  0, 0 },
	{ 0, MKC_K_NONE, 0, 0 },
};

const mkc_keymap_entry *mkc_keymap(void)
{
	return KEYMAP;
}

const mkc_keymap_entry *mkc_keymap_find(unsigned code)
{
	for (const mkc_keymap_entry *k = KEYMAP; k->kind != MKC_K_NONE; k++)
		if (k->code == code) return k;
	return NULL;
}

/* 映射表中 MKC_K_DIR 的槽位序号（与表顺序一致） */
static int dir_slot(const mkc_keymap_entry *k)
{
	return (int)(k - KEYMAP);
}

/* ---------- 数字模式翻译 ---------- */

/* X/DDE 会拦截并强制 NumLock（实测），数字模式改为把小键盘按键
 * 翻译成主键盘数字回放，使数字输入完全不依赖 X 的 NumLock 状态。 */
unsigned mkc_numeric_translate(unsigned code, bool *handled)
{
	*handled = true;
	switch (code) {
	case MKC_KEY_KP1: return MKC_KEY_1;
	case MKC_KEY_KP2: return MKC_KEY_2;
	case MKC_KEY_KP3: return MKC_KEY_3;
	case MKC_KEY_KP4: return MKC_KEY_4;
	case MKC_KEY_KP5: return MKC_KEY_5;
	case MKC_KEY_KP6: return MKC_KEY_6;
	case MKC_KEY_KP7: return MKC_KEY_7;
	case MKC_KEY_KP8: return MKC_KEY_8;
	case MKC_KEY_KP9: return MKC_KEY_9;
	case MKC_KEY_KP0: return MKC_KEY_0;
	case MKC_KEY_KPDOT: return MKC_KEY_DOT;
	case MKC_KEY_KPENTER: return MKC_KEY_ENTER;
	default: *handled = false; return code;   /* + - * / 原样回放 */
	}
}

/* ---------- 引擎 ---------- */

static int slash_num(const char *a)
{
	if (strcmp(a, "ctrl_left") == 0) return 1;
	if (strcmp(a, "ctrl_v") == 0)    return 2;
	return 0;
}

static int five_num(const char *a)
{
	return strcmp(a, "double_click") == 0 ? 1 : 0;
}

void mkc_engine_init(mkc_engine *e, const mkc_config *c)
{
	memset(e, 0, sizeof(*e));
	mkc_engine_set_config(e, c);
}

void mkc_engine_set_config(mkc_engine *e, const mkc_config *c)
{
	e->speed            = c->speed;
	e->acceleration     = c->acceleration;
	e->max_move_speed   = c->max_move_speed;
	e->nudge_pixels     = c->nudge_pixels;
	e->tap_threshold_ms = c->tap_threshold_ms;
	e->slash_action_num = slash_num(c->slash_action);
	e->five_hold_num    = five_num(c->five_hold_action);
	e->ctrl_boost       = c->ctrl_boost;
	e->shift_slow       = c->shift_slow;
}

void mkc_engine_set_mods(mkc_engine *e, bool ctrl, bool shift)
{
	e->mod_ctrl  = ctrl;
	e->mod_shift = shift;
}

/* 释放所有托管中的按钮（失活或卡键防护）。 */
static void release_all(mkc_engine *e, mkc_actions *out)
{
	if (e->left_down) {
		mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
		e->left_down = false;
	}
	if (e->right_down) {
		mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 2, 0);
		e->right_down = false;
	}
	if (e->middle_down) {
		mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 3, 0);
		e->middle_down = false;
	}
	e->left_latched = false;
	e->k5_state = 0;
	e->slash_left_held = false;
}

void mkc_engine_set_active(mkc_engine *e, bool active, long now, mkc_actions *out)
{
	if (e->active == active) return;
	e->active = active;
	if (!active) {
		mkc_actions tmp;
		mkc_actions_clear(&tmp);
		release_all(e, out ? out : &tmp);   /* 失活必须把按住的按钮发出去释放 */
	}
	/* 清空手势状态 */
	for (int i = 0; i < (int)(sizeof(e->dir) / sizeof(e->dir[0])); i++) {
		e->dir[i].down = false;
		e->dir[i].stepped = false;
	}
	e->dir_down_count = 0;
	e->vec_x = e->vec_y = 0;
	e->last_gx = e->last_gy = 0;
	e->speed_anchor_ms = now;
	e->continuous = false;
	e->accum_x = e->accum_y = 0;
	e->wheel_up_down = e->wheel_down_down = false;
	(void)now;
}

static void recompute_vec(mkc_engine *e)
{
	int x = 0, y = 0;
	for (const mkc_keymap_entry *k = KEYMAP; k->kind != MKC_K_NONE; k++) {
		if (k->kind != MKC_K_DIR) continue;
		if (e->dir[dir_slot(k)].down) { x += k->dir_x; y += k->dir_y; }
	}
	e->vec_x = x;
	e->vec_y = y;
	if (x || y) { e->last_gx = x; e->last_gy = y; }
}

bool mkc_engine_key(mkc_engine *e, unsigned code, int value, long now,
                    mkc_actions *out)
{
	if (value == 2 || !e->active) return false;    /* 重复事件 / 未接管：忽略 */

	const mkc_keymap_entry *k = mkc_keymap_find(code);
	if (!k) return false;

	switch (k->kind) {
	case MKC_K_DIR: {
		int slot = dir_slot(k);
		if (value == 1) {
			if (e->dir[slot].down) return false;
			e->dir[slot].down = true;
			e->dir[slot].stepped = false;
			e->dir_down_count++;
		} else {
			if (!e->dir[slot].down) return false;
			e->dir[slot].down = false;
			e->dir_down_count--;
			if (!e->dir[slot].stepped && !e->continuous) {
				/* 轻点：松开时走一小步（方向为手势方向，对角归一化） */
				double len = sqrt((double)e->last_gx * e->last_gx +
				                  (double)e->last_gy * e->last_gy);
				if (len > 0) {
					int dx = (int)lround(e->nudge_pixels * e->last_gx / len);
					int dy = (int)lround(e->nudge_pixels * e->last_gy / len);
					if (dx || dy) mkc_actions_push(out, MKC_ACT_MOVE, dx, dy, 0, 0);
				}
				e->dir[slot].stepped = true;
			}
		}
		int oldx = e->vec_x, oldy = e->vec_y;
		recompute_vec(e);
		if (e->vec_x != oldx || e->vec_y != oldy) {
			/* 新手势：速度回到基础值。已在连续移动则立刻起速；否则重新等待轻点窗口 */
			e->speed_anchor_ms = e->continuous ? now : now + e->tap_threshold_ms;
			e->continuous = false;
		}
		return true;
	}

	case MKC_K_LEFT_CLICK:
		if (value == 1) {
			if (e->k5_state == 2) {
				/* 已由 5 长按锁定：再按一下解除 */
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
				e->left_down = false;
				e->left_latched = false;
				e->k5_state = 0;
				return true;
			}
			if (e->left_latched) {
				/* 拖拽锁定中按 5：取消拖拽（等同 . 释放左键） */
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
				e->left_down = false;
				e->left_latched = false;
				return true;
			}
			if (e->five_hold_num == 1) {
				/* 双击模式：按下不立即按下左键（按住期间左键保持
				 * 空闲，1 秒后才能干净地发双击）；短按在松开
				 * 瞬间完成单击（与 Windows 版一致） */
				e->k5_state = 1;
				e->k5_press_ms = now;
				return true;
			}
			if (e->left_down) return false;   /* 5 单击按下中，忽略 */
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 1);
			e->left_down = true;
			e->k5_state = 1;
			e->k5_press_ms = now;
		} else if (e->k5_state == 1) {
			if (now - e->k5_press_ms < MKC_LOCK_MS) {
				if (e->five_hold_num == 1) {
					/* 双击模式短按：松开瞬间完成单击 */
					mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 1);
					mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
				} else {
					/* 锁定模式短按：完成单击（按下时已发 down） */
					mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
					e->left_down = false;
				}
			}
			/* 长按已触发（锁定/双击）：抬起不改状态 */
			e->k5_state = 0;
		} else if (e->k5_state == 3) {
			e->k5_state = 0;          /* 双击已触发过：抬起仅复位 */
		}
		return true;

	case MKC_K_DRAG_ON:
		if (value == 1 && !e->left_down) {
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 1);
			e->left_down = true;
			e->left_latched = true;
		}
		return true;

	case MKC_K_DRAG_OFF:
		if (value == 1 && e->left_down) {
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
			e->left_down = false;
			e->left_latched = false;
			e->k5_state = 0;
		}
		return true;

	case MKC_K_RIGHT_CLICK:
		if (value == 1 && !e->right_down) {
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 2, 1);
			e->right_down = true;
		} else if (value == 0 && e->right_down) {
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 2, 0);
			e->right_down = false;
		}
		return true;

	case MKC_K_SLASH:
		if (value == 1) {
			switch (e->slash_action_num) {
			case 1:
				if (e->left_down) return false;
				mkc_actions_push(out, MKC_ACT_CTRL_BTN, 0, 0, 1, 1);
				e->slash_left_held = true;
				break;
			case 2:
				mkc_actions_push(out, MKC_ACT_CTRL_V, 0, 0, 0, 0);
				break;
			default:
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 3, 1);
				e->middle_down = true;
				break;
			}
		} else {
			if (e->slash_action_num == 0 && e->middle_down) {
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 3, 0);
				e->middle_down = false;
			} else if (e->slash_action_num == 1 && e->slash_left_held) {
				mkc_actions_push(out, MKC_ACT_CTRL_BTN, 0, 0, 1, 0);
				e->slash_left_held = false;
			}
		}
		return true;

	case MKC_K_WHEEL_UP:
	case MKC_K_WHEEL_DOWN: {
		bool is_down_key = (k->kind == MKC_K_WHEEL_DOWN);
		if (value == 1) {
			if (is_down_key) e->wheel_down_down = true;
			else             e->wheel_up_down = true;
			/* 起手立刻滚一格，随后的按住由 tick 推进 */
			int dir = (e->wheel_down_down ? 1 : 0) - (e->wheel_up_down ? 1 : 0);
			if (dir)
				mkc_actions_push(out, MKC_ACT_WHEEL, 0, 0, 0, dir);
			e->next_wheel_ms = now + wheel_interval_ms(e->speed);
		} else {
			if (is_down_key) e->wheel_down_down = false;
			else             e->wheel_up_down = false;
		}
		return true;
	}

	default:
		return false;
	}
}

/* 滚轮节奏：80ms@0.3x（≈12.5 格/秒）。节奏加快后应用的平滑滚动动画
 * 才能衔接起来，体感连续；随「指针速度」加快，钳制 [30,300] ms */
long wheel_interval_ms(double speed)
{
	double ms = 80.0 * 0.3 / (speed > 0.01 ? speed : 0.01);
	if (ms < 30)  ms = 30;
	if (ms > 300) ms = 300;
	return (long)ms;
}

void mkc_engine_tick(mkc_engine *e, long now, mkc_actions *out)
{
	if (!e->active) return;

	/* 双击第二下：到点且左键空闲才补发（期间若被 0 键拖拽占用则放弃，
	 * 宁缺勿滥——第二下不该打断用户的新手势） */
	if (e->dblclick_pending && now >= e->dblclick_second_ms) {
		e->dblclick_pending = false;
		if (!e->left_down && !e->left_latched) {
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 1);
			mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
		}
	}

	/* 5 键长按：按设置执行「锁定左键」（默认）或「左键双击」 */
	if (e->k5_state == 1 && now - e->k5_press_ms >= MKC_LOCK_MS) {
		if (e->five_hold_num == 1) {
			/* 双击模式：左键空闲时发第一下单击 + 反馈闪烁；拖拽/
			 * 锁定中不触发（左键已被 0 键按住）。第二下延迟
			 * GAP 后补发——连发会被部分程序当成一次点击 */
			if (!e->left_down && !e->left_latched) {
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 1);
				mkc_actions_push(out, MKC_ACT_BTN, 0, 0, 1, 0);
				mkc_actions_push(out, MKC_ACT_FEEDBACK, 0, 0, 0, 0);
				e->dblclick_pending = true;
				e->dblclick_second_ms = now + MKC_DBLCLICK_GAP_MS;
			}
			e->k5_state = 3;    /* 已触发：松开不再补单击 */
		} else {
			e->k5_state = 2;
			e->left_latched = true;
		}
	}

	/* 连续移动 */
	if (e->dir_down_count > 0) {
		if (!e->continuous && now >= e->speed_anchor_ms)
			e->continuous = true;
		if (e->continuous) {
			for (const mkc_keymap_entry *k = KEYMAP; k->kind != MKC_K_NONE; k++)
				if (k->kind == MKC_K_DIR && e->dir[dir_slot(k)].down &&
				    !e->dir[dir_slot(k)].stepped)
					e->dir[dir_slot(k)].stepped = true;

			double t = (double)(now - e->speed_anchor_ms) / MKC_RAMP_MS;
			if (t < 0) t = 0;
			if (t > 1) t = 1;
			/* 平滑加速曲线（smoothstep：3t²−2t³）——两端斜率均为 0：
			 * 起步柔和、到顶速平滑过渡；无线性加速两端的"起/停"顿挫 */
			double te = t * t * (3.0 - 2.0 * t);
			double factor = 1.0 + (e->acceleration - 1.0) * te;
			/* 有效速度 = speed×加速系数，封顶「最高移动速度」 */
			double m = e->speed * factor;
			if (m > e->max_move_speed) m = e->max_move_speed;
			/* 修饰键即时调速（按下即生效，不等斜坡）：
			 * Ctrl 乘 boost、Shift 除以 slow，同时按住复合计算。
			 * 作用于封顶之后 —— 否则默认封顶 1.1 会把加速吃掉；
			 * 轻点阈值与轻点微调不受影响，滚轮不调速。 */
			double mod = 1.0;
			if (e->mod_ctrl)  mod *= e->ctrl_boost;
			if (e->mod_shift) mod /= e->shift_slow;
			m *= mod;
			double px = m * MKC_BASE_PX_PER_SEC * MKC_TICK_MS / 1000.0;

			double len = sqrt((double)e->vec_x * e->vec_x +
			                  (double)e->vec_y * e->vec_y);
			if (len > 0) {
				double fx = px * e->vec_x / len + e->accum_x;
				double fy = px * e->vec_y / len + e->accum_y;
				int dx = (int)fx;
				int dy = (int)fy;
				e->accum_x = fx - dx;      /* 不足 1 像素的余量累积到下一帧 */
				e->accum_y = fy - dy;
				if (dx || dy)
					mkc_actions_push(out, MKC_ACT_MOVE, dx, dy, 0, 0);
			}
		}
	} else {
		e->continuous = false;
	}

	/* 滚轮按住持续滚动 */
	if (e->wheel_up_down || e->wheel_down_down) {
		int dir = (e->wheel_down_down ? 1 : 0) - (e->wheel_up_down ? 1 : 0);
		if (dir && now >= e->next_wheel_ms) {
			mkc_actions_push(out, MKC_ACT_WHEEL, 0, 0, 0, dir);
			e->next_wheel_ms = now + wheel_interval_ms(e->speed);
		}
	}
}

bool mkc_engine_wants_fast(const mkc_engine *e)
{
	return e->active &&
	       (e->dir_down_count > 0 || e->wheel_up_down || e->wheel_down_down ||
	        e->k5_state == 1 || e->k5_state == 3 || e->dblclick_pending);
}

bool mkc_engine_left_down(const mkc_engine *e)
{
	return e->left_down;
}

bool mkc_engine_left_latched(const mkc_engine *e)
{
	return e->left_latched;
}

bool mkc_engine_busy(const mkc_engine *e)
{
	return e->dir_down_count > 0 || e->k5_state != 0 ||
	       e->left_down || e->right_down || e->middle_down ||
	       e->slash_left_held || e->wheel_up_down || e->wheel_down_down;
}

/* ---------- 动作队列 ---------- */

void mkc_actions_clear(mkc_actions *out)
{
	out->n = 0;
}

void mkc_actions_push(mkc_actions *out, mkc_action_type t, int dx, int dy,
                      int button, int value)
{
	if (out->n >= MKC_MAX_ACTIONS) return;
	mkc_action *a = &out->a[out->n++];
	a->type = t;
	a->dx = dx; a->dy = dy;
	a->button = button; a->value = value;
	a->dy_wheel = (t == MKC_ACT_WHEEL) ? value : 0;
}
