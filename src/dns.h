#ifndef STEAM_IPV6_CDN_DNS_H
#define STEAM_IPV6_CDN_DNS_H

#include <stddef.h>

/* 返回 AAAA 数量；失败返回 0。结果有 TTL 缓存。 */
int dns_lookup(const char *host, char ips[][64], int max);

/* 轮询取一个地址，失败时 out 为空串 */
void dns_next(const char *host, char *out, size_t cap);

#endif
