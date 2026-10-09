/* config.c — config.json 的读取/保存/钳制（纯逻辑，可测试）
 *
 * 字段与范围以 README「配置文件」表为准；未知字段忽略；超范围值收敛到区间。
 * 保存为原子写（tmp → rename），旧文件保留为 .bak。
 */
#define _GNU_SOURCE
#include "mkc.h"

#include <ctype.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void mkc_config_defaults(mkc_config *c)
{
	memset(c, 0, sizeof(*c));
	c->enabled          = true;
	c->speed            = MKC_SPEED_DEFAULT;
	c->acceleration     = MKC_ACCEL_DEFAULT;
	c->max_move_speed   = MKC_MMS_DEFAULT;
	c->show_tray_icon   = true;
	c->ignore_num_lock  = false;
	c->accept_injected_keys = false;
	c->debug_log        = false;
	snprintf(c->slash_action, sizeof(c->slash_action), "middle");
	c->nudge_pixels     = MKC_NUDGE_DEFAULT;
	c->tap_threshold_ms = MKC_TAP_DEFAULT_MS;
}

bool mkc_config_clamp(mkc_config *c)
{
	bool changed = false;
	double s = mkc_clampd(c->speed, MKC_SPEED_MIN, MKC_SPEED_MAX);
	if (s != c->speed) { c->speed = s; changed = true; }
	double a = mkc_clampd(c->acceleration, MKC_ACCEL_MIN, MKC_ACCEL_MAX);
	if (a != c->acceleration) { c->acceleration = a; changed = true; }
	double m = mkc_clampd(c->max_move_speed, MKC_MMS_MIN, MKC_MMS_MAX);
	if (m != c->max_move_speed) { c->max_move_speed = m; changed = true; }
	int n = mkc_clampi(c->nudge_pixels, MKC_NUDGE_MIN, MKC_NUDGE_MAX);
	if (n != c->nudge_pixels) { c->nudge_pixels = n; changed = true; }
	int t = mkc_clampi(c->tap_threshold_ms, MKC_TAP_MIN_MS, MKC_TAP_MAX_MS);
	if (t != c->tap_threshold_ms) { c->tap_threshold_ms = t; changed = true; }

	const char *valid[] = { "middle", "ctrl_left", "ctrl_v" };
	bool ok = false;
	for (size_t i = 0; i < sizeof(valid) / sizeof(valid[0]); i++)
		if (strcmp(c->slash_action, valid[i]) == 0) ok = true;
	if (!ok) {
		snprintf(c->slash_action, sizeof(c->slash_action), "middle");
		changed = true;
	}
	return changed;
}

/* ---------- 极简扁平 JSON 扫描 ---------- */

typedef struct jscan {
	const char *s;
	bool ok;
} jscan;

static void js_ws(jscan *j)
{
	while (*j->s && isspace((unsigned char)*j->s)) j->s++;
}

static bool js_char(jscan *j, char ch)
{
	js_ws(j);
	if (*j->s == ch) { j->s++; return true; }
	return false;
}

/* 解析 "key" 字符串字面量到 out（n 为容量）。 */
static bool js_string(jscan *j, char *out, size_t n)
{
	js_ws(j);
	if (*j->s != '"') return false;
	j->s++;
	size_t w = 0;
	while (*j->s && *j->s != '"') {
		char ch = *j->s++;
		if (ch == '\\' && *j->s) {
			char esc = *j->s++;
			switch (esc) {
			case 'n': ch = '\n'; break;
			case 't': ch = '\t'; break;
			case 'r': ch = '\r'; break;
			case '"': ch = '"';  break;
			case '\\': ch = '\\'; break;
			default: ch = esc; break;   /* \uXXXX 不支持，够用 */
			}
		}
		if (w + 1 < n) out[w++] = ch;
	}
	if (*j->s != '"') return false;
	j->s++;
	out[w] = '\0';
	return true;
}

static bool js_number(jscan *j, double *out)
{
	js_ws(j);
	char *end;
	double v = strtod(j->s, &end);
	if (end == j->s) return false;
	j->s = end;
	*out = v;
	return true;
}

static bool js_bool(jscan *j, bool *out)
{
	js_ws(j);
	if (strncmp(j->s, "true", 4) == 0)  { j->s += 4; *out = true;  return true; }
	if (strncmp(j->s, "false", 5) == 0) { j->s += 5; *out = false; return true; }
	return false;
}

static void set_num(mkc_config *c, const char *key, double v)
{
	if      (strcmp(key, "speed") == 0)        c->speed = v;
	else if (strcmp(key, "acceleration") == 0) c->acceleration = v;
	else if (strcmp(key, "max_move_speed") == 0) c->max_move_speed = v;
	else if (strcmp(key, "nudge_pixels") == 0)
		c->nudge_pixels = (int)lround(v);
	else if (strcmp(key, "tap_threshold_ms") == 0)
		c->tap_threshold_ms = (int)lround(v);
	/* 其余数字键未知 → 忽略 */
}

static void set_bool(mkc_config *c, const char *key, bool v)
{
	if      (strcmp(key, "enabled") == 0)              c->enabled = v;
	else if (strcmp(key, "show_tray_icon") == 0)       c->show_tray_icon = v;
	else if (strcmp(key, "ignore_num_lock") == 0)      c->ignore_num_lock = v;
	else if (strcmp(key, "accept_injected_keys") == 0) c->accept_injected_keys = v;
	else if (strcmp(key, "debug_log") == 0)            c->debug_log = v;
}

bool mkc_config_load(const char *path, mkc_config *c)
{
	mkc_config_defaults(c);
	char buf[4096];
	if (!mkc_read_file(path, buf, sizeof(buf))) return false;   /* 缺失 → 默认 */

	jscan j = { buf, true };
	if (!js_char(&j, '{')) return true;                          /* 坏文件 → 默认 */

	for (;;) {
		char key[64];
		if (!js_string(&j, key, sizeof(key))) break;
		if (!js_char(&j, ':')) break;
		js_ws(&j);
		if (*j.s == '"') {
			char val[64];
			if (!js_string(&j, val, sizeof(val))) break;
			if (strcmp(key, "slash_action") == 0)
				snprintf(c->slash_action, sizeof(c->slash_action), "%.15s", val);
		} else if (strncmp(j.s, "true", 4) == 0 || strncmp(j.s, "false", 5) == 0) {
			bool b;
			if (!js_bool(&j, &b)) break;
			set_bool(c, key, b);
		} else {
			double v;
			if (!js_number(&j, &v)) break;
			set_num(c, key, v);
		}
		if (js_char(&j, ',')) continue;
		if (js_char(&j, '}')) break;
		break;                                                    /* 语法残缺：到此为止 */
	}
	mkc_config_clamp(c);
	return true;
}

bool mkc_config_save(const char *path, const mkc_config *c)
{
	mkc_config cc = *c;
	mkc_config_clamp(&cc);
	char buf[1024];
	snprintf(buf, sizeof(buf),
		"{\n"
		"  \"enabled\": %s,\n"
		"  \"speed\": %.2f,\n"
		"  \"acceleration\": %.2f,\n"
		"  \"max_move_speed\": %.2f,\n"
		"  \"show_tray_icon\": %s,\n"
		"  \"ignore_num_lock\": %s,\n"
		"  \"accept_injected_keys\": %s,\n"
		"  \"debug_log\": %s,\n"
		"  \"slash_action\": \"%s\",\n"
		"  \"nudge_pixels\": %d,\n"
		"  \"tap_threshold_ms\": %d\n"
		"}\n",
		cc.enabled ? "true" : "false",
		cc.speed, cc.acceleration, cc.max_move_speed,
		cc.show_tray_icon ? "true" : "false",
		cc.ignore_num_lock ? "true" : "false",
		cc.accept_injected_keys ? "true" : "false",
		cc.debug_log ? "true" : "false",
		cc.slash_action,
		cc.nudge_pixels, cc.tap_threshold_ms);
	return mkc_write_file_atomic(path, buf, true);
}

/* ---------- 「/」键功能：内部值 ↔ 中文标签 ---------- */

static const struct { const char *action, *label; } SLASH[] = {
	{ "middle",    "中键单击" },
	{ "ctrl_left", "Ctrl+左键单击" },
	{ "ctrl_v",    "Ctrl+V 粘贴" },
};

const char *mkc_slash_label(const char *action)
{
	for (size_t i = 0; i < sizeof(SLASH) / sizeof(SLASH[0]); i++)
		if (strcmp(action, SLASH[i].action) == 0) return SLASH[i].label;
	return SLASH[0].label;
}

const char *mkc_slack_label_to_action(const char *label)
{
	for (size_t i = 0; i < sizeof(SLASH) / sizeof(SLASH[0]); i++)
		if (strcmp(label, SLASH[i].label) == 0) return SLASH[i].action;
	return NULL;
}

/* ---------- 设置对话框输出解析 ----------
 * 顺序由对话框定义：速度 | 加速度 | 步进 | 阈值 | 「/」键功能
 * 任一字段非法 → 保持原值；整体无有效内容 → false。
 */
bool mkc_config_parse_form(mkc_config *c, const char *line)
{
	char fields[7][128] = { "", "", "", "", "", "", "" };
	int f = 0;
	const char *p = line;
	while (*p && f < 7) {
		size_t w = 0;
		while (*p && *p != '|' && *p != '\n' && *p != '\r') {
			if (w + 1 < sizeof(fields[0])) fields[f][w++] = *p;
			p++;
		}
		fields[f][w] = '\0';
		f++;
		if (*p == '|') p++;
	}
	if (f < 5) return false;

	mkc_config cc = *c;
	bool any = false;

	if (fields[0][0]) {
		char *end;
		double v = strtod(fields[0], &end);
		if (end != fields[0]) { cc.speed = v; any = true; }
	}
	if (fields[1][0]) {
		char *end;
		double v = strtod(fields[1], &end);
		if (end != fields[1]) { cc.acceleration = v; any = true; }
	}
	if (fields[2][0]) {
		char *end;
		double v = strtod(fields[2], &end);
		if (end != fields[2]) { cc.max_move_speed = v; any = true; }
	}
	if (fields[3][0]) {
		char *end;
		long v = strtol(fields[3], &end, 10);
		if (end != fields[3]) { cc.nudge_pixels = (int)v; any = true; }
	}
	if (fields[4][0]) {
		char *end;
		long v = strtol(fields[4], &end, 10);
		if (end != fields[4]) { cc.tap_threshold_ms = (int)v; any = true; }
	}
	if (fields[5][0]) {
		const char *a = mkc_slack_label_to_action(fields[5]);
		if (a) { snprintf(cc.slash_action, sizeof(cc.slash_action), "%s", a); any = true; }
	}
	if (!any) return false;
	mkc_config_clamp(&cc);
	*c = cc;
	return true;
}
