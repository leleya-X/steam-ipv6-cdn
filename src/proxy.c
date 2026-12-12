#include "proxy.h"

#include "config.h"
#include "dns.h"
#include "http.h"
#include "state.h"
#include "util.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static volatile sig_atomic_t g_stop = 0;

static void on_signal(int sig)
{
    (void)sig;
    g_stop = 1;
}

static int connect_v6(const char *ip, int timeout)
{
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    struct timeval tv = { timeout, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in6 sa = { 0 };
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(80);
    if (inet_pton(AF_INET6, ip, &sa.sin6_addr) != 1) {
        close(fd);
        return -1;
    }
    if (connect(fd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int copy_body(int cfd, int ufd, session_t *s, long long *sent, long long total)
{
    char buf[32768];
    long long left = total;

    while (left > 0) {
        size_t want = sizeof buf;
        if ((long long)want > left)
            want = (size_t)left;
        ssize_t r = read(ufd, buf, want);
        if (r <= 0)
            return -1;
        if (write(cfd, buf, (size_t)r) != r)
            return -1;
        *sent += r;
        left -= r;

        pthread_mutex_lock(&g_lock);
        s->down = *sent;
        pthread_mutex_unlock(&g_lock);
    }
    return 0;
}

static void reply_error(int cfd, int code, const char *body)
{
    char msg[256];
    int n = snprintf(msg, sizeof msg,
                     "HTTP/1.1 %d Error\r\nContent-Length: %zu\r\nConnection: close\r\n\r\n%s",
                     code, strlen(body), body);
    (void)!write(cfd, msg, (size_t)n);
}

static void *handle_conn(void *arg)
{
    int cfd = (int)(intptr_t)arg;
    char head[MAX_HEAD];
    char method[16], path[2048], host[256];
    int range_from = -1;

    int n = http_read_head(cfd, head, sizeof head);
    if (n <= 0) {
        close(cfd);
        return NULL;
    }
    if (http_parse_request(head, method, sizeof method, path, sizeof path, host, sizeof host,
                           &range_from) != 0) {
        reply_error(cfd, 400, "bad request");
        close(cfd);
        return NULL;
    }
    if (!host[0]) {
        reply_error(cfd, 400, "missing host");
        close(cfd);
        return NULL;
    }

    session_t *s = state_session_add(host);
    if (!s) {
        close(cfd);
        return NULL;
    }

    long long sent = 0;
    long long total = -1;
    int header_sent = 0;
    int ok = 0;

    for (int attempt = 0; attempt <= MAX_RETRY; attempt++) {
        char ip[64] = { 0 };
        dns_next(host, ip, sizeof ip);
        if (!ip[0]) {
            log_error("%s 没有 IPv6 地址，这条线路走不通", host);
            reply_error(cfd, 502, "no AAAA");
            break;
        }

        pthread_mutex_lock(&g_lock);
        snprintf(s->ip, sizeof s->ip, "%s", ip);
        s->attempt = attempt;
        pthread_mutex_unlock(&g_lock);

        int ufd = connect_v6(ip, CONNECT_TIMEOUT);
        if (ufd < 0) {
            log_warn("连不上 [%s]:80，换下一个地址", ip);
            continue;
        }

        char req[2048];
        int rlen = http_build_request(head, method, path, host, header_sent ? sent : 0, req,
                                      sizeof req);
        if (rlen < 0 || write(ufd, req, (size_t)rlen) != rlen) {
            close(ufd);
            continue;
        }

        char rhead[MAX_HEAD];
        int rn = http_read_head(ufd, rhead, sizeof rhead);
        if (rn <= 0) {
            close(ufd);
            continue;
        }

        int status = 0, chunked = 0, conn_close = 0;
        long long clen = -1;
        char loc[1024];
        if (http_parse_response(rhead, &status, &clen, &chunked, &conn_close, loc, sizeof loc) != 0) {
            close(ufd);
            continue;
        }

        if (header_sent && status != 206) {
            log_error("%s 拒绝续传（HTTP %d）", host, status);
            close(ufd);
            break;
        }

        if (!header_sent) {
            if (write(cfd, rhead, (size_t)rn) != rn) {
                close(ufd);
                break;
            }
            header_sent = 1;
            total = chunked ? -1 : clen;

            pthread_mutex_lock(&g_lock);
            s->status = status;
            s->total = total;
            pthread_mutex_unlock(&g_lock);
        }

        if (total < 0) {
            char buf[32768];
            ssize_t r;
            while ((r = read(ufd, buf, sizeof buf)) > 0) {
                if (write(cfd, buf, (size_t)r) != r)
                    break;
                sent += r;
                pthread_mutex_lock(&g_lock);
                s->down = sent;
                pthread_mutex_unlock(&g_lock);
            }
            close(ufd);
            ok = 1;
            break;
        }

        if (copy_body(cfd, ufd, s, &sent, total) == 0) {
            close(ufd);
            ok = 1;
            pthread_mutex_lock(&g_lock);
            s->down = sent;
            pthread_mutex_unlock(&g_lock);
            break;
        }

        close(ufd);
        pthread_mutex_lock(&g_lock);
        s->down = sent;
        pthread_mutex_unlock(&g_lock);

        if (total >= 0 && sent >= total) {
            ok = 1;
            break;
        }
        log_warn("%s 断开于 %lld / %lld，准备续传", host, sent, total);
    }

    if (!ok && !header_sent)
        reply_error(cfd, 502, "upstream unreachable");

    close(cfd);
    state_session_remove(s);
    return NULL;
}

int proxy_run(int port)
{
    int lfd = socket(AF_INET, SOCK_STREAM, 0);
    if (lfd < 0) {
        fprintf(stderr, "%s: error: socket: %s\n", PROG, strerror(errno));
        return 1;
    }

    int one = 1;
    setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);

    struct sockaddr_in sa = { 0 };
    sa.sin_family = AF_INET;
    sa.sin_port = htons((uint16_t)port);
    inet_pton(AF_INET, LISTEN_IP, &sa.sin_addr);

    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0) {
        fprintf(stderr, "%s: error: bind %s:%d: %s\n", PROG, LISTEN_IP, port, strerror(errno));
        close(lfd);
        return 1;
    }
    if (listen(lfd, 64) != 0) {
        close(lfd);
        return 1;
    }

    /* 不用 signal()：它带 SA_RESTART，accept 不会被 SIGTERM 打断，
       服务不退出，systemd 只能等超时后 SIGKILL。 */
    struct sigaction sa_term;
    memset(&sa_term, 0, sizeof sa_term);
    sa_term.sa_handler = on_signal;
    sigemptyset(&sa_term.sa_mask);
    sa_term.sa_flags = 0;
    sigaction(SIGTERM, &sa_term, NULL);
    sigaction(SIGINT, &sa_term, NULL);
    signal(SIGPIPE, SIG_IGN);

    while (!g_stop) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) {
            if (errno == EINTR)
                break;
            continue;
        }

        pthread_t th;
        if (pthread_create(&th, NULL, handle_conn, (void *)(intptr_t)cfd) == 0)
            pthread_detach(th);
        else
            close(cfd);
    }

    close(lfd);
    return 0;
}
