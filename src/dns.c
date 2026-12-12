#include "dns.h"

#include "config.h"

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <pthread.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <unistd.h>
#include <resolv.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

typedef struct {
    char host[256];
    char ips[MAX_IPS][64];
    int n;
    time_t expire;
} cache_entry_t;

static cache_entry_t g_cache[64];
static int g_cache_n = 0;
static int g_rr = 0;
static pthread_mutex_t g_dns_lock = PTHREAD_MUTEX_INITIALIZER;

static int parse_rr(const unsigned char *buf, int len, char ips[][64], int max)
{
    if (len <= 0)
        return 0;

    ns_msg msg;
    if (ns_initparse(buf, len, &msg) < 0)
        return 0;

    int an = ns_msg_count(msg, ns_s_an);
    int n = 0;
    for (int i = 0; i < an && n < max; i++) {
        ns_rr rr;
        if (ns_parserr(&msg, ns_s_an, i, &rr) < 0)
            continue;
        if (ns_rr_type(rr) == ns_t_aaaa && ns_rr_rdlen(rr) == 16)
            inet_ntop(AF_INET6, ns_rr_rdata(rr), ips[n++], 64);
    }
    return n;
}

/* 本地 DNS 不给 AAAA 时，用 IPv6 直连公共 DNS 再问一次 */
static int build_query(const char *host, unsigned char *buf, int *len, unsigned short *id)
{
    static unsigned short seq = 0;
    *id = ++seq;

    int p = 0;
    buf[p++] = (unsigned char)(*id >> 8);
    buf[p++] = (unsigned char)(*id & 0xff);
    buf[p++] = 0x01;
    buf[p++] = 0x00;
    buf[p++] = 0;
    buf[p++] = 1;
    for (int i = 0; i < 6; i++)
        buf[p++] = 0;

    const char *s = host;
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t n = dot ? (size_t)(dot - s) : strlen(s);
        if (n == 0 || n > 63)
            return -1;
        buf[p++] = (unsigned char)n;
        memcpy(buf + p, s, n);
        p += (int)n;
        if (!dot)
            break;
        s = dot + 1;
    }
    buf[p++] = 0;
    buf[p++] = 0;
    buf[p++] = 28;
    buf[p++] = 0;
    buf[p++] = 1;

    *len = p;
    return 0;
}

static int query_public_v6(const char *server, const char *host, char ips[][64], int max)
{
    unsigned char q[512];
    int qlen = 0;
    unsigned short id = 0;
    if (build_query(host, q, &qlen, &id) != 0)
        return 0;

    int fd = socket(AF_INET6, SOCK_DGRAM, 0);
    if (fd < 0)
        return 0;

    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in6 sa = { 0 };
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(53);
    if (inet_pton(AF_INET6, server, &sa.sin6_addr) != 1) {
        close(fd);
        return 0;
    }

    if (sendto(fd, q, qlen, 0, (struct sockaddr *)&sa, sizeof sa) != qlen) {
        close(fd);
        return 0;
    }

    unsigned char resp[4096];
    int rn = (int)recv(fd, resp, sizeof resp, 0);
    close(fd);
    if (rn <= 0)
        return 0;
    if (((resp[0] << 8) | resp[1]) != id)
        return 0;

    return parse_rr(resp, rn, ips, max);
}

static int query_uncached(const char *host, char ips[][64], int max)
{
    unsigned char buf[4096];
    int len = res_query(host, C_IN, T_AAAA, buf, sizeof buf);
    int n = parse_rr(buf, len, ips, max);
    if (n > 0)
        return n;

    static const char *fallback[] = { "2400:3200::1", "2402:4e00::" };
    for (int i = 0; i < 2; i++) {
        n = query_public_v6(fallback[i], host, ips, max);
        if (n > 0)
            return n;
    }
    return 0;
}

int dns_lookup(const char *host, char ips[][64], int max)
{
    time_t now = time(NULL);

    pthread_mutex_lock(&g_dns_lock);
    for (int i = 0; i < g_cache_n; i++) {
        if (strcmp(g_cache[i].host, host) == 0 && g_cache[i].expire > now) {
            int n = g_cache[i].n < max ? g_cache[i].n : max;
            for (int j = 0; j < n; j++)
                snprintf(ips[j], 64, "%s", g_cache[i].ips[j]);
            pthread_mutex_unlock(&g_dns_lock);
            return n;
        }
    }
    pthread_mutex_unlock(&g_dns_lock);

    char tmp[MAX_IPS][64];
    int n = query_uncached(host, tmp, MAX_IPS);
    if (n <= 0)
        return 0;

    pthread_mutex_lock(&g_dns_lock);
    int slot = -1;
    for (int i = 0; i < g_cache_n; i++)
        if (strcmp(g_cache[i].host, host) == 0)
            slot = i;
    if (slot < 0 && g_cache_n < (int)(sizeof g_cache / sizeof g_cache[0]))
        slot = g_cache_n++;
    if (slot >= 0) {
        snprintf(g_cache[slot].host, sizeof g_cache[slot].host, "%s", host);
        g_cache[slot].n = n;
        g_cache[slot].expire = now + DNS_TTL;
        for (int j = 0; j < n; j++)
            memcpy(g_cache[slot].ips[j], tmp[j], 64);
    }
    pthread_mutex_unlock(&g_dns_lock);

    int k = n < max ? n : max;
    for (int j = 0; j < k; j++)
        memcpy(ips[j], tmp[j], 64);
    return k;
}

void dns_next(const char *host, char *out, size_t cap)
{
    char ips[MAX_IPS][64];
    int n = dns_lookup(host, ips, MAX_IPS);
    if (n <= 0) {
        out[0] = '\0';
        return;
    }

    pthread_mutex_lock(&g_dns_lock);
    int idx = g_rr++ % n;
    pthread_mutex_unlock(&g_dns_lock);

    snprintf(out, cap, "%s", ips[idx]);
}
