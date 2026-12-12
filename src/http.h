#ifndef STEAM_IPV6_CDN_HTTP_H
#define STEAM_IPV6_CDN_HTTP_H

#include <stddef.h>

/* 读到空行，返回头部长度；失败 <=0 */
int http_read_head(int fd, char *buf, size_t cap);

/* 解析请求行与 Host/Range */
int http_parse_request(const char *head, char *method, size_t mcap, char *path, size_t pcap,
                       char *host, size_t hcap, int *range_from);

/* 解析响应头 */
int http_parse_response(const char *head, int *status, long long *clen, int *chunked,
                        int *conn_close, char *loc, size_t loccap);

/* 重建请求：Host 换成裸域名，Range 按需替换/追加 */
int http_build_request(const char *head, const char *method, const char *path,
                       const char *host, long long range_from, char *out, size_t cap);

const char *http_header_value(const char *head, const char *name, char *out, size_t cap);

#endif
