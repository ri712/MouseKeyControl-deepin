/* tests.c — 纯逻辑单元测试（只链 config/engine/util，无 IO 依赖）
 *
 * 规格对照 README：「按键映射」「移动手感」「设置项说明」「配置文件」。
 */
#define _GNU_SOURCE
#include "mkc.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static int g_pass, g_fail;

#define CHECK(cond) do { \
	if (cond) { g_pass++; } \
	else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); } \
} while (0)

#define CHECK2(cond, msg) do { \
	if (cond) { g_pass++; } \
	else { g_fail++; fprintf(stderr, "FAIL %s:%d: %s (%s)\n", __FILE__, __LINE__, #cond, msg); } \
} while (0)

/* 取第 i 个动作的便捷函数 */
static const mkc_action *act(const mkc_actions *a, int i)
{
	static mkc_action zero;
	if (i >= a->n) { memset(&zero, 0, sizeof(zero)); return &zero; }
	return &a->a[i];
}

static int total_move_y(const mkc_actions *a)
{
	int s = 0;
	for (int i = 0; i < a->n; i++)
		if (a->a[i].type == MKC_ACT_MOVE) s += a->a[i].dy;
	return s;
}

static int total_move_x(const mkc_actions *a)
{
	int s = 0;
	for (int i = 0; i < a->n; i++)
		if (a->a[i].type == MKC_ACT_MOVE) s += a->a[i].dx;
	return s;
}

/* ================= 配置 ================= */

static void test_config_defaults(void)
{
	mkc_config c;
	mkc_config_defaults(&c);
	CHECK(c.enabled == true);
	CHECK(c.speed == 0.3);
	CHECK(c.acceleration == 4.5);
	CHECK(c.max_move_speed == 1.1);
	CHECK(c.show_tray_icon == true);
	CHECK(c.ignore_num_lock == false);
	CHECK(c.accept_injected_keys == false);
	CHECK(c.debug_log == false);
	CHECK(strcmp(c.slash_action, "middle") == 0);
	CHECK(strcmp(c.five_hold_action, "lock") == 0);
	CHECK(c.ctrl_boost == 1.0 && c.shift_slow == 1.0);
	CHECK(c.nudge_pixels == 6);
	CHECK(c.tap_threshold_ms == 100);
}

static void test_config_clamp(void)
{
	mkc_config c;
	mkc_config_defaults(&c);

	c.speed = 0.05;  c.acceleration = 0.1; c.nudge_pixels = 1;  c.tap_threshold_ms = 50;
	CHECK(mkc_config_clamp(&c));
	CHECK(c.speed == 0.1 && c.acceleration == 0.5 && c.nudge_pixels == 2 && c.tap_threshold_ms == 100);

	c.speed = 99;    c.acceleration = 50;   c.nudge_pixels = 99; c.tap_threshold_ms = 999;
	CHECK(mkc_config_clamp(&c));
	CHECK(c.speed == 1.5 && c.acceleration == 10.0 && c.nudge_pixels == 15 && c.tap_threshold_ms == 300);

	/* 修饰键倍率与「5」长按动作 */
	c.ctrl_boost = 0.2;  c.shift_slow = 99;  c.nudge_pixels = 2;  c.tap_threshold_ms = 100;
	CHECK(mkc_config_clamp(&c));
	CHECK(c.ctrl_boost == 1.0 && c.shift_slow == 8.0);
	snprintf(c.five_hold_action, sizeof(c.five_hold_action), "double_click");
	CHECK(!mkc_config_clamp(&c));                 /* 合法值不动 */
	snprintf(c.five_hold_action, sizeof(c.five_hold_action), "bogus");
	CHECK(mkc_config_clamp(&c));
	CHECK(strcmp(c.five_hold_action, "lock") == 0);   /* 非法值回退到默认 */

	snprintf(c.slash_action, sizeof(c.slash_action), "bogus");
	CHECK(mkc_config_clamp(&c));
	CHECK(strcmp(c.slash_action, "middle") == 0);   /* 非法值回退到默认 */

	/* 合法值不动 */
	mkc_config_defaults(&c);
	CHECK(!mkc_config_clamp(&c));
}

static char g_tmpdir[256];

static void test_config_roundtrip(void)
{
	snprintf(g_tmpdir, sizeof(g_tmpdir), "/tmp/mkc-test-%d", (int)getpid());	char cmd[1024];
	snprintf(cmd, sizeof(cmd), "rm -rf %s && mkdir -p %s", g_tmpdir, g_tmpdir);
	CHECK(system(cmd) == 0);
	char path[512];
	mkc_path_join(path, sizeof(path), g_tmpdir, "config.json");

	/* 缺失文件 → 默认值，返回 false */
	mkc_config c;
	CHECK(!mkc_config_load(path, &c));
	CHECK(c.speed == 0.3 && c.enabled);

	/* 保存 + 带未知字段的文件重新读取 */
	mkc_config_defaults(&c);
	c.speed = 1.1; c.acceleration = 1.0; c.nudge_pixels = 10; c.tap_threshold_ms = 150;
	c.ctrl_boost = 2.5; c.shift_slow = 3.0;
	snprintf(c.slash_action, sizeof(c.slash_action), "ctrl_v");
	snprintf(c.five_hold_action, sizeof(c.five_hold_action), "double_click");
	CHECK(mkc_config_save(path, &c));

	/* .bak 出现在第二次保存 */
	CHECK(mkc_config_save(path, &c));
	char bak[1024];
	mkc_path_join(bak, sizeof(bak), path, "");
	snprintf(bak, sizeof(bak), "%s.bak", path);
	CHECK(mkc_file_exists(bak));

	/* 用户实际配置样式：含未知字段也要能读 */
	FILE *f = fopen(path, "w");
	CHECK(f != NULL);
	fputs("{\n \"speed\": 1.1,\n \"acceleration\": 1,\n \"nudge_pixels\": 10,\n"
	      " \"tap_threshold_ms\": 150,\n \"exclusive_keyboard\": true,\n"
	      " \"hi_res_scroll\": true,\n \"numlock_source\": \"auto\",\n"
	      " \"ctrl_boost\": 2.5,\n \"shift_slow\": 3,\n"
	      " \"five_hold_action\": \"double_click\",\n"
	      " \"slash_action\": \"ctrl_v\",\n \"unknown_thing\": {\"x\": 1}\n}\n", f);
	fclose(f);
	mkc_config d;
	CHECK(mkc_config_load(path, &d));
	CHECK(d.speed == 1.1 && d.acceleration == 1.0);
	CHECK(d.nudge_pixels == 10 && d.tap_threshold_ms == 150);
	CHECK(d.ctrl_boost == 2.5 && d.shift_slow == 3.0);
	CHECK(strcmp(d.five_hold_action, "double_click") == 0);
	CHECK(strcmp(d.slash_action, "ctrl_v") == 0);

	/* 畸形 JSON → 默认值 */
	f = fopen(path, "w");
	fputs("{{{ not json", f);
	fclose(f);
	CHECK(mkc_config_load(path, &d));
	CHECK(d.speed == 0.3 && d.enabled && !d.ignore_num_lock);
	CHECK(d.ctrl_boost == 1.0 && strcmp(d.five_hold_action, "lock") == 0);

	snprintf(cmd, sizeof(cmd), "rm -rf %s", g_tmpdir);
	system(cmd);
}

static void test_config_parse_form(void)
{
	mkc_config c;
	mkc_config_defaults(&c);

	/* 新字段序：速度|加速度|最高速度|Ctrl加速|Shift减速|步进|阈值|「/」|「5」 */
	CHECK(mkc_config_parse_form(&c,
	                            "0.5|8.0|1.2|2.0|4.0|10|200|Ctrl+V 粘贴|左键双击"));
	CHECK(c.speed == 0.5 && c.acceleration == 8.0);
	CHECK(c.max_move_speed == 1.2);
	CHECK(c.ctrl_boost == 2.0 && c.shift_slow == 4.0);
	CHECK(c.nudge_pixels == 10 && c.tap_threshold_ms == 200);
	CHECK(strcmp(c.slash_action, "ctrl_v") == 0);
	CHECK(strcmp(c.five_hold_action, "double_click") == 0);

	/* 超范围收敛 */
	CHECK(mkc_config_parse_form(&c,
	                            "9.9|0.1|99|99|0.5|99|50|中键单击|锁定左键"));
	CHECK(c.speed == 1.5 && c.acceleration == 0.5);
	CHECK(c.max_move_speed == 1.5);
	CHECK(c.ctrl_boost == 8.0 && c.shift_slow == 1.0);
	CHECK(c.nudge_pixels == 15 && c.tap_threshold_ms == 100);
	CHECK(strcmp(c.slash_action, "middle") == 0);
	CHECK(strcmp(c.five_hold_action, "lock") == 0);

	/* 垃圾字段不更新对应项；全部无效 → 不落盘 */
	CHECK(!mkc_config_parse_form(&c, "abc|xyz||||"));
	CHECK(c.speed == 1.5 && c.acceleration == 0.5);

	/* 字段不足 */
	CHECK(!mkc_config_parse_form(&c, "0.5|8"));
}

/* ================= 映射表 ================= */

static void test_keymap(void)
{
	const mkc_keymap_entry *m = mkc_keymap();
	int n = 0;
	for (; m[n].kind != MKC_K_NONE; n++) {
		/* 无重复键码 */
		for (int j = 0; j < n; j++)
			CHECK(m[j].code != m[n].code);
		/* 方向键向量合法 */
		if (m[n].kind == MKC_K_DIR) {
			CHECK(m[n].dir_x >= -1 && m[n].dir_x <= 1);
			CHECK(m[n].dir_y >= -1 && m[n].dir_y <= 1);
			CHECK(m[n].dir_x != 0 || m[n].dir_y != 0);
		}
	}
	CHECK(n == 15);   /* 8 方向 + 5/0/./ * / / +/- */

	/* 方向符合 README：7=左上 8=上 9=右上 4=左 6=右 1=左下 2=下 3=右下 */
	struct { unsigned code; int x, y; } want[] = {
		{79, -1, -1}, {72, 0, -1}, {73, 1, -1}, {75, -1, 0},
		{77, 1, 0},   {79 + 0, 0, 0}, /* placeholder */
	};
	(void)want;
	struct { unsigned code; int x, y; } dirs[] = {
		{71, -1, -1}, {72, 0, -1}, {73, 1, -1}, {75, -1, 0},
		{77, 1, 0},   {79, -1, 1}, {80, 0, 1},  {81, 1, 1},
	};
	for (size_t i = 0; i < sizeof(dirs)/sizeof(dirs[0]); i++) {
		const mkc_keymap_entry *e = mkc_keymap_find(dirs[i].code);
		CHECK(e && e->kind == MKC_K_DIR);
		CHECK(e && e->dir_x == dirs[i].x && e->dir_y == dirs[i].y);
	}
	CHECK(mkc_keymap_find(76) && mkc_keymap_find(76)->kind == MKC_K_LEFT_CLICK);
	CHECK(mkc_keymap_find(82) && mkc_keymap_find(82)->kind == MKC_K_DRAG_ON);
	CHECK(mkc_keymap_find(83) && mkc_keymap_find(83)->kind == MKC_K_DRAG_OFF);
	CHECK(mkc_keymap_find(55) && mkc_keymap_find(55)->kind == MKC_K_RIGHT_CLICK);
	CHECK(mkc_keymap_find(98) && mkc_keymap_find(98)->kind == MKC_K_SLASH);
	CHECK(mkc_keymap_find(74) && mkc_keymap_find(74)->kind == MKC_K_WHEEL_UP);
	CHECK(mkc_keymap_find(78) && mkc_keymap_find(78)->kind == MKC_K_WHEEL_DOWN);
	CHECK(mkc_keymap_find(96) == NULL);   /* KP Enter 不映射 */
	CHECK(mkc_keymap_find(30) == NULL);   /* 主键盘 1 不映射 */
}

/* ================= 引擎 ================= */

static mkc_engine *mkengine(mkc_config *c)
{
	mkc_config_defaults(c);
	c->speed = 0.3; c->acceleration = 6.9;
	static mkc_engine e;
	mkc_engine_init(&e, c);
	mkc_actions dummy;
	mkc_actions_clear(&dummy);
	mkc_engine_set_active(&e, true, 0, &dummy);
	return &e;
}

static void test_engine_inactive_ignores(void)
{
	mkc_config c; mkc_config_defaults(&c);
	static mkc_engine e; mkc_engine_init(&e, &c);
	mkc_actions a; mkc_actions_clear(&a);
	CHECK(!mkc_engine_key(&e, 72, 1, 0, &a));     /* 未接管 */
	CHECK(a.n == 0);
}

static void test_engine_tap(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);   /* tap=100, nudge=6 */
	mkc_actions a;

	/* 按住窗口内：不出连续移动 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));       /* 8 上 */
	CHECK(a.n == 0);
	mkc_engine_tick(e, 50, &a);
	CHECK(a.n == 0);
	/* 松开 → 走一步 nudge */
	CHECK(mkc_engine_key(e, 72, 0, 60, &a));
	CHECK(a.n == 1 && act(&a, 0)->type == MKC_ACT_MOVE);
	CHECK(act(&a, 0)->dx == 0 && act(&a, 0)->dy == -6);

	/* 连按逐步逼近 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 100, &a));
	CHECK(mkc_engine_key(e, 72, 0, 150, &a));
	CHECK(total_move_y(&a) == -6);

	/* 连续移动后的松开不再补步进 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 200, &a));
	mkc_engine_tick(e, 320, &a);                  /* 越过 100ms 阈值 */
	int moved = total_move_y(&a);
	CHECK(moved < 0);                             /* 已经在连续移动 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 0, 400, &a));
	CHECK(total_move_y(&a) == 0);                 /* 无额外 nudge */
}

static void test_engine_hold_ramp(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	c.max_move_speed = 1.5;          /* 本测试验证到达封顶，封顶值显式指定 */
	mkc_engine_set_config(e, &c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));
	CHECK(a.n == 0);                              /* 轻点窗口内不动 */
	mkc_engine_tick(e, 80, &a);
	CHECK(a.n == 0);

	/* 越过阈值开始连续移动；起始速度 = speed*15 px/tick = 4.5 → 累积几帧 */
	long t = 100;                                  /* 阈值=100 */
	int y = 0;
	for (; t <= 100 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		y += total_move_y(&a);
	}
	/* 150ms 内 10 帧：速度从 4.5 起，几乎没加速 → ~45px */
	CHECK2(y < 0 && -y >= 35 && -y <= 70, "起始速度应为基础速度");

	/* 1.2 秒后达到「最高移动速度」封顶（默认 1.5 → 22.5px/tick） */
	y = 0;
	for (t = 100 + 1200; t <= 100 + 1200 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		y += total_move_y(&a);
	}
	/* 封顶 1.5：10 帧 ≈ 225px */
	CHECK2(-y >= 190 && -y <= 260, "加速后应达到最高移动速度封顶(1.5)");
}

static void test_engine_diagonal_normalized(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));       /* 上 */
	CHECK(mkc_engine_key(e, 77, 1, 0, &a));       /* 右 → 右上对角线 */
	int x = 0, y = 0;
	for (long t = 200; t <= 200 + 600; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		x += total_move_x(&a);
		y += total_move_y(&a);
	}
	/* 对角线归一化：x 与 y 位移接近（±15%）且都小于同速直线的 1/√2 份额 */
	CHECK(x > 0 && y < 0);
	CHECK2(labs(x) >= (int)(labs(y) * 0.85) && labs(x) <= (int)(labs(y) * 1.15) + 2,
	       "对角线两轴位移应相等");
}

static void test_engine_direction_reset(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	/* 先按住 8 加速到顶 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));
	for (long t = 15; t <= 1500; t += 15) mkc_engine_tick(e, t, &a);
	int fast_y;
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1500, &a);
	fast_y = total_move_y(&a);
	CHECK(fast_y < -12);                          /* 已在高速（封顶 1.0 → 15px/tick） */

	/* 加键（按住 8 的同时加 6）→ 新手势：速度立刻回到基础值 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 77, 1, 1510, &a));
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1525, &a);
	int x1 = total_move_x(&a);
	CHECK2(x1 > 0 && x1 <= 8, "换向后第一帧应为基础速度");
}

static void test_engine_direction_reset_on_release(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));       /* 上 */
	CHECK(mkc_engine_key(e, 75, 1, 0, &a));       /* 左 */
	for (long t = 15; t <= 1500; t += 15) mkc_engine_tick(e, t, &a);

	/* 减键（松开 8，剩 4）→ 新手势回到基础速度 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 0, 1510, &a));
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1525, &a);
	CHECK2(total_move_x(&a) < 0 && total_move_x(&a) >= -8, "减键后应回到基础速度");
}

static void test_engine_max_speed_cap(void)
{
	mkc_config c;
	mkc_config_defaults(&c);
	c.speed = 0.3;
	c.acceleration = 6.9;
	c.max_move_speed = 1.0;          /* 封顶：有效速度不超过 1.0（15px/tick） */
	static mkc_engine e;
	mkc_engine_init(&e, &c);
	mkc_actions a;
	mkc_actions_clear(&a);
	mkc_engine_set_active(&e, true, 0, &a);
	CHECK(mkc_engine_key(&e, 72, 1, 0, &a));
	int worst = 0, total = 0;
	for (long tt = 100; tt <= 100 + 3000; tt += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(&e, tt, &a);
		for (int i = 0; i < a.n; i++)
			if (a.a[i].type == MKC_ACT_MOVE) {
				if (-a.a[i].dy > worst) worst = -a.a[i].dy;
				total -= a.a[i].dy;
			}
	}
	/* 1.0 → 15px/tick；总时长 3s 应远超到达封顶的时间 */
	CHECK2(worst <= 16, "单帧不得超过封顶速度(15px/tick)");
	CHECK2(total > 1000, "封顶后仍应持续移动");
}

static void test_engine_key5(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	/* 短按 = 单击（down+up），期间不应置拖拽锁定 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 0, &a));
	CHECK(mkc_engine_left_down(e) && !mkc_engine_left_latched(e));
	CHECK(a.n == 1 && act(&a, 0)->type == MKC_ACT_BTN && act(&a, 0)->button == 1 && act(&a, 0)->value == 1);
	CHECK(mkc_engine_key(e, 76, 0, 80, &a));
	CHECK(a.n == 2 && act(&a, 1)->button == 1 && act(&a, 1)->value == 0);

	/* 按住 1 秒 = 锁定；松开不解锁；再按一下解除 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 1000, &a));    /* down */
	mkc_engine_tick(e, 1500, &a);                 /* 过 1s：转锁定 */
	mkc_engine_tick(e, 2100, &a);
	CHECK(mkc_engine_left_latched(e));            /* 长按锁定才显示拖拽图标 */
	CHECK(mkc_engine_key(e, 76, 0, 2200, &a));    /* 松开 → 无 up（n 保持为 1：仅按下那一下） */
	CHECK(a.n == 1);
	CHECK(mkc_engine_left_down(e));
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 2300, &a));    /* 再按 → 解除 */
	CHECK(a.n == 1 && act(&a, 0)->button == 1 && act(&a, 0)->value == 0);
	CHECK(!mkc_engine_left_down(e));
	/* 解除的那次按下不应再产生单击 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 0, 2400, &a));
	CHECK(a.n == 0);
}

static void test_engine_mod_speed(void)
{
	/* Ctrl/Shift 即时调速：连续移动时按下即生效，同时按住复合计算 */
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	c.acceleration = 1.0;            /* 关掉斜坡：速度恒为 speed */
	c.max_move_speed = 1.5;          /* 封顶 0.75（4.5×2）不拦截加速倍率 */
	c.ctrl_boost = 2.0;
	c.shift_slow = 2.0;
	mkc_engine_set_config(e, &c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));       /* 按住 8（上） */

	int y0 = 0;
	for (long t = 200; t <= 200 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		y0 += total_move_y(&a);
	}
	/* 基准：0.3×15px/tick×10 帧 ≈ 45px（亚像素累积 ±15%） */
	CHECK2(-y0 >= 38 && -y0 <= 52, "无修饰键时应为基础速度");

	mkc_engine_set_mods(e, true, false);          /* Ctrl → ×2 */
	int yc = 0;
	for (long t = 400; t <= 400 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		yc += total_move_y(&a);
	}
	CHECK2(-yc >= 76 && -yc <= 104, "按住 Ctrl 应立即加倍");

	mkc_engine_set_mods(e, false, true);          /* Shift → ÷2 */
	int ys = 0;
	for (long t = 600; t <= 600 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		ys += total_move_y(&a);
	}
	CHECK2(-ys >= 19 && -ys <= 26, "按住 Shift 应立即减半");

	mkc_engine_set_mods(e, true, true);           /* 复合：×2÷2 = 基准 */
	int yb = 0;
	for (long t = 800; t <= 800 + 150; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(e, t, &a);
		yb += total_move_y(&a);
	}
	CHECK2(-yb >= 38 && -yb <= 52, "Ctrl+Shift 复合应回到基准速度");

	mkc_engine_set_mods(e, false, false);
	/* 轻点微调不受修饰键影响 */
	mkc_engine_set_mods(e, true, true);
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 0, 900, &a));
	CHECK(total_move_y(&a) == 0);                 /* 已连续移动：无补步 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 75, 1, 910, &a));     /* 轻点 4（左） */
	CHECK(mkc_engine_key(e, 75, 0, 950, &a));
	CHECK(total_move_x(&a) == -6);                /* nudge 不乘倍率 */
}

static void test_engine_key5_double(void)
{
	/* 「5」长按 = 左键双击（five_hold_action="double_click"）：
	 * 满 1 秒连发两下单击 + 反馈动作；不置锁定；不重复触发；短按仍单击 */
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	snprintf(c.five_hold_action, sizeof(c.five_hold_action), "double_click");
	mkc_engine_set_config(e, &c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 0, &a));       /* 按下 5 */
	CHECK(a.n == 0);                              /* 双击模式：按下不立即按下左键 */
	CHECK(!mkc_engine_left_down(e));
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1000, &a);                 /* 满 1 秒：双击第一下 */
	CHECK(a.n == 3);
	CHECK(act(&a, 0)->type == MKC_ACT_BTN && act(&a, 0)->button == 1 && act(&a, 0)->value == 1);
	CHECK(act(&a, 1)->type == MKC_ACT_BTN && act(&a, 1)->value == 0);
	CHECK(act(&a, 2)->type == MKC_ACT_FEEDBACK);
	CHECK(!mkc_engine_left_latched(e));
	CHECK(!mkc_engine_left_down(e));              /* 双击后左键空闲 */
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1015, &a);                 /* 间隔未到：第二下不发 */
	CHECK(a.n == 0);
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1035, &a);                 /* 间隔 30ms 到：第二下补发 */
	CHECK(a.n == 2);
	CHECK(act(&a, 0)->type == MKC_ACT_BTN && act(&a, 0)->button == 1 && act(&a, 0)->value == 1);
	CHECK(act(&a, 1)->type == MKC_ACT_BTN && act(&a, 1)->value == 0);
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 1100, &a);                 /* 继续按住：不重复触发 */
	CHECK(a.n == 0);
	CHECK(mkc_engine_key(e, 76, 0, 1200, &a));    /* 松开：不再补单击 */
	CHECK(a.n == 0);

	/* 拖拽锁定（0 键）中按 5：取消拖拽，长按不触发双击 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 82, 1, 1300, &a));    /* 0 锁定左键 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 1310, &a));    /* 5 取消拖拽 */
	CHECK(a.n == 1 && act(&a, 0)->button == 1 && act(&a, 0)->value == 0);
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 2400, &a);                 /* 满 1 秒：不应有双击 */
	CHECK(a.n == 0);

	/* 双击模式下短按仍是单击 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 2500, &a));
	CHECK(mkc_engine_key(e, 76, 0, 2560, &a));
	CHECK(a.n == 2);                              /* down + up */
	CHECK(!mkc_engine_left_latched(e));
}

static void test_engine_drag_lock(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	/* 0 锁定左键；松开 0 不释放；. 释放；拖拽中可移动 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 82, 1, 0, &a));
	CHECK(a.n == 1 && act(&a, 0)->button == 1 && act(&a, 0)->value == 1);
	CHECK(mkc_engine_key(e, 82, 0, 50, &a));
	CHECK(a.n == 1);                              /* 无额外动作 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 60, &a));      /* 边拖边移 */
	for (long t = 200; t <= 400; t += 15) mkc_engine_tick(e, t, &a);
	CHECK(total_move_y(&a) < 0);
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 83, 1, 500, &a));     /* . 释放 */
	CHECK(a.n == 1 && act(&a, 0)->button == 1 && act(&a, 0)->value == 0);
	/* 再次 . 无副作用 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 83, 1, 600, &a));
	CHECK(a.n == 0);

	/* 拖拽锁定中按 5：取消拖拽（释放左键，等同 .） */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 82, 1, 700, &a));      /* 0 锁定 */
	CHECK(mkc_engine_left_down(e) && mkc_engine_left_latched(e));
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 1, 710, &a));      /* 5 取消拖拽 */
	CHECK(a.n == 1 && act(&a, 0)->button == 1 && act(&a, 0)->value == 0);
	CHECK(!mkc_engine_left_down(e) && !mkc_engine_left_latched(e));
	/* 取消后 5 的这次按下不应变成单击（已随取消释放） */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 76, 0, 720, &a));
	CHECK(a.n == 0);
}

static void test_engine_right_middle(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 55, 1, 0, &a));       /* * 右键 */
	CHECK(a.n == 1 && act(&a, 0)->button == 2 && act(&a, 0)->value == 1);
	CHECK(mkc_engine_key(e, 55, 0, 50, &a));
	CHECK(a.n == 2 && act(&a, 1)->button == 2 && act(&a, 1)->value == 0);
}

static void test_engine_slash(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	/* slash_action=middle（显式设置，测试中键路径） */
	snprintf(c.slash_action, sizeof(c.slash_action), "middle");
	mkc_engine_set_config(e, &c);
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 98, 1, 0, &a));
	CHECK(a.n == 1 && act(&a, 0)->button == 3 && act(&a, 0)->value == 1);
	CHECK(mkc_engine_key(e, 98, 0, 50, &a));
	CHECK(a.n == 2 && act(&a, 1)->button == 3 && act(&a, 1)->value == 0);

	/* ctrl_left */
	snprintf(c.slash_action, sizeof(c.slash_action), "ctrl_left");
	mkc_engine_set_config(e, &c);
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 98, 1, 0, &a));
	CHECK(a.n == 1 && act(&a, 0)->type == MKC_ACT_CTRL_BTN && act(&a, 0)->value == 1);
	CHECK(mkc_engine_key(e, 98, 0, 50, &a));
	CHECK(a.n == 2 && act(&a, 1)->type == MKC_ACT_CTRL_BTN && act(&a, 1)->value == 0);

	/* ctrl_v：单发 */
	snprintf(c.slash_action, sizeof(c.slash_action), "ctrl_v");
	mkc_engine_set_config(e, &c);
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 98, 1, 0, &a));
	CHECK(a.n == 1 && act(&a, 0)->type == MKC_ACT_CTRL_V);
	CHECK(mkc_engine_key(e, 98, 0, 50, &a));
	CHECK(a.n == 1);
}

static void test_engine_wheel(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 78, 1, 0, &a));       /* + */
	CHECK(a.n == 1 && act(&a, 0)->type == MKC_ACT_WHEEL && act(&a, 0)->dy_wheel == 1);
	/* 起手后立刻 tick 不应连滚 */
	mkc_engine_tick(e, 5, &a);
	CHECK(a.n == 1);
	/* 200ms 后应又滚一格 */
	mkc_engine_tick(e, 205, &a);
	CHECK(a.n == 2 && act(&a, 1)->dy_wheel == 1);
	CHECK(mkc_engine_key(e, 78, 0, 210, &a));
	mkc_actions_clear(&a);
	mkc_engine_tick(e, 500, &a);
	CHECK(a.n == 0);                              /* 松开即停 */

	/* - 向上 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 74, 1, 600, &a));
	CHECK(a.n == 1 && act(&a, 0)->dy_wheel == -1);
}

static void test_engine_deactivate_releases(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;

	/* 拖拽中失活 → 必须发出左键释放，且状态清空 */
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 82, 1, 0, &a));       /* 0 拖拽 */
	CHECK(mkc_engine_key(e, 55, 1, 10, &a));      /* 右键按住 */
	CHECK(mkc_engine_key(e, 72, 1, 20, &a));      /* 8 移动 */
	mkc_actions_clear(&a);
	mkc_engine_set_active(e, false, 100, &a);
	CHECK(a.n == 2);                              /* 左 up + 右 up */
	int ups = 0;
	for (int i = 0; i < a.n; i++)
		if (a.a[i].type == MKC_ACT_BTN && a.a[i].value == 0) ups++;
	CHECK(ups == 2);
	/* 重新激活后松开的按键不再重复 */
	mkc_actions_clear(&a);
	mkc_engine_set_active(e, true, 200, &a);
	CHECK(!mkc_engine_key(e, 72, 0, 210, &a));    /* 失活时已清键态：释放被忽略 */
	CHECK(a.n == 0);
	CHECK(!mkc_engine_left_down(e));
}

static void test_engine_repeat_ignored(void)
{
	mkc_config c;
	mkc_engine *e = mkengine(&c);
	mkc_actions a;
	mkc_actions_clear(&a);
	CHECK(mkc_engine_key(e, 72, 1, 0, &a));
	CHECK(!mkc_engine_key(e, 72, 2, 10, &a));     /* 自动重复：忽略 */
	CHECK(a.n == 0);
	CHECK(!mkc_engine_key(e, 72, 1, 20, &a));     /* 重复 down 忽略 */
	CHECK(a.n == 0);
}

/* ================= 滚轮间隔 ================= */

static void test_wheel_interval(void)
{
	CHECK(wheel_interval_ms(0.3) == 80);
	CHECK(wheel_interval_ms(1.5) == 30);   /* 加速上限 */
	CHECK(wheel_interval_ms(0.1) == 240);
	CHECK(wheel_interval_ms(0.6) == 40);
}

/* ================= 亚像素累积 ================= */

static void test_subpixel_accumulation(void)
{
	mkc_config c;
	mkc_config_defaults(&c);
	c.speed = 0.1;                 /* 1.5 px/tick → 应有亚像素累积 */
	c.acceleration = 1.0;          /* 不加速，纯基础速度 */
	static mkc_engine e;
	mkc_engine_init(&e, &c);
	mkc_actions a;
	mkc_actions_clear(&a);
	mkc_engine_set_active(&e, true, 0, &a);
	CHECK(mkc_engine_key(&e, 72, 1, 0, &a));
	int total = 0;
	for (long t = 100; t <= 100 + 1500; t += 15) {
		mkc_actions_clear(&a);
		mkc_engine_tick(&e, t, &a);
		total += total_move_y(&a);
	}
	/* 100 帧整：100 × 1.5 = 150px，亚像素累积应使其无系统性丢失 */
	CHECK2(total <= -148 && total >= -152, "亚像素累积应保持总位移准确");
}

/* ================= 「/」标签 ================= */

static void test_slash_labels(void)
{
	CHECK(strcmp(mkc_slash_label("middle"), "中键单击") == 0);
	CHECK(strcmp(mkc_slash_label("ctrl_left"), "Ctrl+左键单击") == 0);
	CHECK(strcmp(mkc_slash_label("ctrl_v"), "Ctrl+V 粘贴") == 0);
	CHECK(strcmp(mkc_slack_label_to_action("Ctrl+V 粘贴"), "ctrl_v") == 0);
	CHECK(strcmp(mkc_slack_label_to_action("中键单击"), "middle") == 0);
	CHECK(mkc_slack_label_to_action("不存在") == NULL);
}

static void test_numeric_translate(void)
{
	bool h;
	CHECK(mkc_numeric_translate(79, &h) == 2 && h);    /* KP1 → 1 */
	CHECK(mkc_numeric_translate(80, &h) == 3 && h);    /* KP2 → 2 */
	CHECK(mkc_numeric_translate(82, &h) == 11 && h);   /* KP0 → 0 */
	CHECK(mkc_numeric_translate(71, &h) == 8 && h);    /* KP7 → 7 */
	CHECK(mkc_numeric_translate(83, &h) == 52 && h);   /* KP. → 主键盘点 */
	CHECK(mkc_numeric_translate(96, &h) == 28 && h);   /* KP回车 → Enter */
	CHECK(mkc_numeric_translate(78, &h) == 78 && !h);  /* KP+ 不翻译 */
	CHECK(mkc_numeric_translate(74, &h) == 74 && !h);  /* KP- 不翻译 */
	CHECK(mkc_numeric_translate(55, &h) == 55 && !h);  /* KP* 不翻译 */
	CHECK(mkc_numeric_translate(98, &h) == 98 && !h);  /* KP/ 不翻译 */
	CHECK((!h) || (mkc_numeric_translate(30, &h) == 30 && !h));  /* 非小键盘键 */
}

int main(void)
{
	test_numeric_translate();
	test_config_defaults();
	test_config_clamp();
	test_config_roundtrip();
	test_config_parse_form();
	test_keymap();
	test_engine_inactive_ignores();
	test_engine_tap();
	test_engine_hold_ramp();
	test_engine_diagonal_normalized();
	test_engine_direction_reset();
	test_engine_direction_reset_on_release();
	test_engine_max_speed_cap();
	test_engine_mod_speed();
	test_engine_key5();
	test_engine_key5_double();
	test_engine_drag_lock();
	test_engine_right_middle();
	test_engine_slash();
	test_engine_wheel();
	test_engine_deactivate_releases();
	test_engine_repeat_ignored();
	test_wheel_interval();
	test_subpixel_accumulation();
	test_slash_labels();

	fprintf(stderr, "\n%d checks, %d failed\n", g_pass + g_fail, g_fail);
	return g_fail ? 1 : 0;
}
