#include "http.h"

#include "config.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

const char *http_header_value(const char *head, const char *name, char *out, size_t cap)
{
    size_t namelen = strlen(name);
    const char *p = head;

    while (p && *p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol)
            break;
        if (strncasecmp(p, name, namelen) == 0 && p[namelen] == ':') {
            const char *v = p + namelen + 1;
            while (*v == ' ')
                v++;
            size_t n = (size_t)(eol - v);
            if (n >= cap)
                n = cap - 1;
            memcpy(out, v, n);
            out[n] = '\0';
            return out;
        }
        p = eol + 2;
    }
    return NULL;
}

int http_read_head(int fd, char *buf, size_t cap)
{
    size_t n = 0;
    while (n + 1 < cap) {
        ssize_t r = read(fd, buf + n, 1);
        if (r <= 0)
            return (int)n;
        n++;
        if (n >= 4 && memcmp(buf + n - 4, "\r\n\r\n", 4) == 0) {
            buf[n] = '\0';
            return (int)n;
        }
    }
    buf[n] = '\0';
    return (int)n;
}

int http_parse_request(const char *head, char *method, size_t mcap, char *path, size_t pcap,
                       char *host, size_t hcap, int *range_from)
{
    const char *eol = strstr(head, "\r\n");
    if (!eol)
        return -1;

    size_t n = (size_t)(eol - head);
    char line[MAX_HEAD];
    if (n >= sizeof line)
        return -1;
    memcpy(line, head, n);
    line[n] = '\0';

    char target[2048] = { 0 };
    if (sscanf(line, "%15s %2047s", method, target) != 2)
        return -1;
    (void)mcap;

    const char *t = target;
    if (strncmp(t, "http://", 7) == 0 || strncmp(t, "https://", 8) == 0) {
        const char *slash = strchr(t + 8, '/');
        t = slash ? slash : "/";
    }
    snprintf(path, pcap, "%s", t);

    char hv[512];
    if (http_header_value(head, "Host", hv, sizeof hv))
        strip_port(hv, host, hcap);
    else
        host[0] = '\0';

    *range_from = -1;
    if (http_header_value(head, "Range", hv, sizeof hv)) {
        long long from = 0;
        if (sscanf(hv, "bytes=%lld-", &from) == 1)
            *range_from = (int)from;
    }
    return 0;
}

int http_parse_response(const char *head, int *status, long long *clen, int *chunked,
                        int *conn_close, char *loc, size_t loccap)
{
    *clen = -1;
    *chunked = 0;
    *conn_close = 0;
    loc[0] = '\0';

    const char *sp = strchr(head, ' ');
    if (!sp)
        return -1;
    *status = atoi(sp + 1);

    char hv[1024];
    if (http_header_value(head, "Content-Length", hv, sizeof hv))
        *clen = atoll(hv);
    if (http_header_value(head, "Transfer-Encoding", hv, sizeof hv) && strcasestr(hv, "chunked"))
        *chunked = 1;
    if (http_header_value(head, "Connection", hv, sizeof hv) && strcasestr(hv, "close"))
        *conn_close = 1;
    if (http_header_value(head, "Location", hv, sizeof hv))
        snprintf(loc, loccap, "%s", hv);
    return 0;
}

int http_build_request(const char *head, const char *method, const char *path,
                       const char *host, long long range_from, char *out, size_t cap)
{
    size_t used = 0;
    int wrote_host = 0, wrote_range = 0;

    used += (size_t)snprintf(out + used, cap - used, "%s %s HTTP/1.1\r\n", method, path);

    const char *p = strstr(head, "\r\n");
    if (!p)
        return -1;
    p += 2;

    while (*p) {
        const char *eol = strstr(p, "\r\n");
        if (!eol || eol == p)
            break;

        size_t n = (size_t)(eol - p);
        if (n >= 512)
            n = 511;

        char line[512];
        memcpy(line, p, n);
        line[n] = '\0';

        if (str_ieq_prefix(line, "Host:")) {
            used += (size_t)snprintf(out + used, cap - used, "Host: %s\r\n", host);
            wrote_host = 1;
        } else if (str_ieq_prefix(line, "Range:")) {
            wrote_range = 1;
            if (range_from > 0)
                used += (size_t)snprintf(out + used, cap - used, "Range: bytes=%lld-\r\n", range_from);
            else
                used += (size_t)snprintf(out + used, cap - used, "%s\r\n", line);
        } else {
            used += (size_t)snprintf(out + used, cap - used, "%s\r\n", line);
        }
        p = eol + 2;
    }

    if (!wrote_host)
        used += (size_t)snprintf(out + used, cap - used, "Host: %s\r\n", host);
    if (range_from > 0 && !wrote_range)
        used += (size_t)snprintf(out + used, cap - used, "Range: bytes=%lld-\r\n", range_from);
    used += (size_t)snprintf(out + used, cap - used, "\r\n");
    return (int)used;
}
