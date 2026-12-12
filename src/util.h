#ifndef STEAM_IPV6_CDN_UTIL_H
#define STEAM_IPV6_CDN_UTIL_H

#include <stddef.h>

void logmsg(const char *level, const char *fmt, ...);
void log_info(const char *fmt, ...);
void log_warn(const char *fmt, ...);
void log_error(const char *fmt, ...);

void fmt_bytes(long long n, char *out, size_t cap);
void fmt_rate(double n, char *out, size_t cap);

/* 去掉端口、末尾点，转小写 */
void strip_port(const char *in, char *out, size_t cap);

/* 读取整个文件，失败返回 NULL */
char *read_file(const char *path);

int str_ieq_prefix(const char *s, const char *prefix);

#endif
