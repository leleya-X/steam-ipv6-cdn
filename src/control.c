#include "control.h"

#include "config.h"
#include "hosts.h"
#include "state.h"
#include "util.h"

#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

static void *control_loop(void *arg)
{
    (void)arg;

    mkdir(STATE_DIR, 0777);
    chmod(STATE_DIR, 0777);
    unlink(CONTROL_SOCK);

    int lfd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (lfd < 0) {
        log_warn("control socket 创建失败");
        return NULL;
    }

    struct sockaddr_un sa = { 0 };
    sa.sun_family = AF_UNIX;
    snprintf(sa.sun_path, sizeof sa.sun_path, "%s", CONTROL_SOCK);

    if (bind(lfd, (struct sockaddr *)&sa, sizeof sa) != 0 || listen(lfd, 8) != 0) {
        log_warn("control socket 监听失败: %s", strerror(errno));
        close(lfd);
        return NULL;
    }
    chmod(CONTROL_SOCK, 0666);

    for (;;) {
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0)
            break;

        char cmd[64] = { 0 };
        ssize_t r = read(cfd, cmd, sizeof cmd - 1);
        if (r > 0) {
            while (r > 0 && (cmd[r - 1] == '\n' || cmd[r - 1] == '\r'))
                cmd[--r] = '\0';

            if (strcmp(cmd, "on") == 0) {
                hosts_apply(1);
                g_intercepted = 1;
                (void)!write(cfd, "ok on\n", 6);
            } else if (strcmp(cmd, "off") == 0) {
                hosts_apply(0);
                g_intercepted = 0;
                (void)!write(cfd, "ok off\n", 7);
            } else if (strcmp(cmd, "status") == 0) {
                char out[256];
                if (g_intercepted) {
                    int active;
                    long long total;
                    state_snapshot(&active, &total);
                    char b[32];
                    fmt_rate(g_last_rate, b, sizeof b);
                    snprintf(out, sizeof out, "state on rate=%s conn=%d\n", b, active);
                } else {
                    snprintf(out, sizeof out, "state off\n");
                }
                (void)!write(cfd, out, strlen(out));
            } else {
                (void)!write(cfd, "err unknown\n", 12);
            }
        }
        close(cfd);
    }
    return NULL;
}

int control_start(void)
{
    pthread_t th;
    if (pthread_create(&th, NULL, control_loop, NULL) != 0)
        return -1;
    pthread_detach(th);
    return 0;
}
