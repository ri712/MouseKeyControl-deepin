/* log.c — stderr 常规日志 + 可选 debug 文件 */
#define _GNU_SOURCE
#include "mkc.h"

#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static FILE *debug_fp;

void mkc_log_init(bool debug, const char *debug_path)
{
	mkc_log_close();
	if (debug && debug_path) {
		debug_fp = fopen(debug_path, "a");
		if (debug_fp) setvbuf(debug_fp, NULL, _IOLBF, 0);
	}
}

void mkc_log_close(void)
{
	if (debug_fp) { fclose(debug_fp); debug_fp = NULL; }
}

void mkc_log(const char *fmt, ...)
{
	va_list ap;

	struct timespec ts;
	clock_gettime(CLOCK_REALTIME, &ts);
	struct tm tm;
	localtime_r(&ts.tv_sec, &tm);
	char stamp[32];
	strftime(stamp, sizeof(stamp), "%m-%d %H:%M:%S", &tm);

	va_start(ap, fmt);
	fprintf(stderr, "[%s] ", stamp);
	vfprintf(stderr, fmt, ap);
	fputc('\n', stderr);
	va_end(ap);

	if (debug_fp) {
		va_start(ap, fmt);
		fprintf(debug_fp, "[%s.%03ld] ", stamp, ts.tv_nsec / 1000000L);
		vfprintf(debug_fp, fmt, ap);
		fputc('\n', debug_fp);
		va_end(ap);
	}
}
