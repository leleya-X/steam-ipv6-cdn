#include "util.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

void logmsg(const char *level, const char *fmt, ...)
{
    char ts[32];
    time_t now = time(NULL);
    strftime(ts, sizeof ts, "%Y-%m-%dT%H:%M:%S%z", localtime(&now));

    fprintf(stderr, "%s %-5s ", ts, level);
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

void log_info(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logmsg("INFO", "%s", buf);
}

void log_warn(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logmsg("WARN", "%s", buf);
}

void log_error(const char *fmt, ...)
{
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    logmsg("ERROR", "%s", buf);
}

void fmt_bytes(long long n, char *out, size_t cap)
{
    const char *u[] = { "B", "KB", "MB", "GB", "TB" };
    double v = (double)n;
    int i = 0;
    while (v >= 1024.0 && i < 4) {
        v /= 1024.0;
        i++;
    }
    snprintf(out, cap, i == 0 ? "%.0f%s" : "%.1f%s", v, u[i]);
}

void fmt_rate(double n, char *out, size_t cap)
{
    const char *u[] = { "B", "KB", "MB", "GB" };
    int i = 0;
    while (n >= 1024.0 && i < 3) {
        n /= 1024.0;
        i++;
    }
    snprintf(out, cap, i == 0 ? "%.0f%s" : "%.1f%s", n, u[i]);
}

void strip_port(const char *in, char *out, size_t cap)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%.*s", (int)(sizeof tmp - 1), in);

    size_t n = strlen(tmp);
    while (n > 0 && (tmp[n - 1] == '.' || tmp[n - 1] == ' ' || tmp[n - 1] == '\r' ||
                     tmp[n - 1] == '\n' || tmp[n - 1] == '\t'))
        tmp[--n] = '\0';
    for (size_t i = 0; i < n; i++)
        tmp[i] = (char)tolower((unsigned char)tmp[i]);

    if (tmp[0] == '[') {
        char *end = strchr(tmp, ']');
        if (end) {
            *end = '\0';
            snprintf(out, cap, "%.*s", (int)(cap - 1), tmp + 1);
            return;
        }
    }
    char *colon = strchr(tmp, ':');
    if (colon && strchr(colon + 1, ':') == NULL)
        *colon = '\0';
    snprintf(out, cap, "%.*s", (int)(cap - 1), tmp);
}

char *read_file(const char *path)
{
    FILE *f = fopen(path, "r");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n < 0) {
        fclose(f);
        return NULL;
    }
    char *buf = malloc((size_t)n + 1);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    size_t got = fread(buf, 1, (size_t)n, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

int str_ieq_prefix(const char *s, const char *prefix)
{
    return strncasecmp(s, prefix, strlen(prefix)) == 0;
}
