#include "dns.h"

#include "config.h"

#include <arpa/inet.h>
#include <arpa/nameser.h>
#include <pthread.h>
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

static int query_uncached(const char *host, char ips[][64], int max)
{
    unsigned char buf[4096];
    int len = res_query(host, C_IN, T_AAAA, buf, sizeof buf);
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
