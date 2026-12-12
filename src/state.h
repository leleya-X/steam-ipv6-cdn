#ifndef STEAM_IPV6_CDN_STATE_H
#define STEAM_IPV6_CDN_STATE_H

#include <pthread.h>
#include <time.h>

typedef struct session {
    char host[256];
    char ip[64];
    int status;
    long long down;
    long long total;
    int attempt;
    time_t start;
    struct session *next;
} session_t;

extern volatile double g_last_rate;
extern volatile int g_intercepted;
extern volatile long long g_total_down;
extern volatile int g_active;
extern pthread_mutex_t g_lock;
extern pthread_cond_t g_cond;
extern session_t *g_sessions;

session_t *state_session_add(const char *host);
void state_session_remove(session_t *s);
void state_snapshot(int *active, long long *total);

/* 没有活跃连接时阻塞在条件变量上，零唤醒 */
void state_wait_active(void);

#endif
