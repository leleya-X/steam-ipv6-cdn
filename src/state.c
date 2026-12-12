#include "state.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

volatile double g_last_rate = 0;
volatile int g_intercepted = 0;
volatile long long g_total_down = 0;
volatile int g_active = 0;
pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
pthread_cond_t g_cond = PTHREAD_COND_INITIALIZER;
session_t *g_sessions = NULL;

session_t *state_session_add(const char *host)
{
    session_t *s = calloc(1, sizeof *s);
    if (!s)
        return NULL;

    snprintf(s->host, sizeof s->host, "%s", host);
    s->start = time(NULL);
    s->total = -1;

    pthread_mutex_lock(&g_lock);
    s->next = g_sessions;
    g_sessions = s;
    g_active++;
    pthread_cond_signal(&g_cond);
    pthread_mutex_unlock(&g_lock);
    return s;
}

void state_session_remove(session_t *s)
{
    pthread_mutex_lock(&g_lock);
    session_t **pp = &g_sessions;
    while (*pp && *pp != s)
        pp = &(*pp)->next;
    if (*pp)
        *pp = s->next;
    g_active--;
    g_total_down += s->down;
    pthread_mutex_unlock(&g_lock);
    free(s);
}

void state_wait_active(void)
{
    pthread_mutex_lock(&g_lock);
    while (g_active == 0)
        pthread_cond_wait(&g_cond, &g_lock);
    pthread_mutex_unlock(&g_lock);
}

void state_snapshot(int *active, long long *total)
{
    pthread_mutex_lock(&g_lock);
    *active = g_active;
    long long t = g_total_down;
    for (session_t *s = g_sessions; s; s = s->next)
        t += s->down;
    *total = t;
    pthread_mutex_unlock(&g_lock);
}
