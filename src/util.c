/* util.c — 纯逻辑小工具（不得引入 IO 设备/总线依赖） */
#define _GNU_SOURCE
#include "mkc.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <limits.h>

int mkc_clampi(int v, int lo, int hi)
{
	if (v < lo) return lo;
	if (v > hi) return hi;
	return v;
}

double mkc_clampd(double v, double lo, double hi)
{
	if (!(v >= lo)) return lo;   /* NaN 也收敛 */
	if (v > hi) return hi;
	return v;
}

long mkc_monotonic_ms(void)
{
	struct timespec ts;
	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (long)ts.tv_sec * 1000L + ts.tv_nsec / 1000000L;
}

long mkc_interval_ms(long seconds, long lo, long hi)
{
	if (seconds <= 0) return lo;
	if (seconds > hi) return hi;
	return seconds;
}

void mkc_path_join(char *dst, size_t n, const char *dir, const char *name)
{
	snprintf(dst, n, "%s/%s", dir, name);
}

bool mkc_file_exists(const char *path)
{
	return access(path, F_OK) == 0;
}

bool mkc_dir_writable(const char *dir)
{
	return access(dir, W_OK | X_OK) == 0;
}

bool mkc_self_dir(char *dst, size_t n)
{
	char buf[PATH_MAX];
	ssize_t r = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
	if (r <= 0) return false;
	buf[r] = '\0';
	char *slash = strrchr(buf, '/');
	if (!slash) return false;
	if (slash == buf) {           /* 位于根目录 */
		snprintf(dst, n, "/");
		return true;
	}
	*slash = '\0';
	snprintf(dst, n, "%s", buf);
	return true;
}

bool mkc_read_file(const char *path, char *buf, size_t n)
{
	FILE *f = fopen(path, "rb");
	if (!f) return false;
	size_t got = fread(buf, 1, n - 1, f);
	fclose(f);
	buf[got] = '\0';
	return true;
}

bool mkc_write_file_atomic(const char *path, const char *data, bool keep_bak)
{
	char tmp[PATH_MAX], bak[PATH_MAX];
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	FILE *f = fopen(tmp, "wb");
	if (!f) return false;
	size_t len = strlen(data);
	bool ok = fwrite(data, 1, len, f) == len;
	if (fclose(f) != 0) ok = false;
	if (!ok) { unlink(tmp); return false; }

	if (keep_bak && mkc_file_exists(path)) {
		snprintf(bak, sizeof(bak), "%s.bak", path);
		rename(path, bak);          /* 旧版本留作备份 */
	}
	if (rename(tmp, path) != 0) { unlink(tmp); return false; }
	return true;
}
