#include "display.h"

#include "state.h"
#include "util.h"

#include <pthread.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

static void *display_loop(void *arg)
{
    (void)arg;

    int is_tty = isatty(STDOUT_FILENO);

    for (;;) {
        /* 没有连接就睡在条件变量上，不占任何定时器 */
        state_wait_active();

        long long last = 0;
        int printed = 0;

        for (;;) {
            struct timespec ts = { 0, 500 * 1000 * 1000 };
            nanosleep(&ts, NULL);

            int active;
            long long total;
            state_snapshot(&active, &total);

            if (active == 0) {
                g_last_rate = 0;
                if (printed) {
                    if (is_tty)
                        fputs("\r\033[2K", stdout);
                    else
                        fputc('\n', stdout);
                    fflush(stdout);
                }
                break;
            }

            double rate = (double)(total - last) / 0.5;
            last = total;
            g_last_rate = rate;
            printed = 1;

            char rbuf[32], tbuf[32];
            fmt_rate(rate, rbuf, sizeof rbuf);
            fmt_bytes(total, tbuf, sizeof tbuf);

            if (is_tty)
                printf("\r\033[2K↓ %s/s   累计 %s   %d 连接", rbuf, tbuf, active);
            else
                printf("↓ %s/s   累计 %s   %d 连接\n", rbuf, tbuf, active);
            fflush(stdout);
        }
    }
    return NULL;
}

int display_start(void)
{
    pthread_t th;
    if (pthread_create(&th, NULL, display_loop, NULL) != 0)
        return -1;
    pthread_detach(th);
    return 0;
}
