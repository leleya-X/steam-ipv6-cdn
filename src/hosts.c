#include "hosts.h"

#include "config.h"
#include "util.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

static char *strip_block(const char *text)
{
    size_t cap = strlen(text) + 1;
    char *out = calloc(1, cap);
    if (!out)
        return NULL;

    char *copy = strdup(text);
    if (!copy) {
        free(out);
        return NULL;
    }

    char *save = NULL;
    int skipping = 0;
    for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
        char *t = line;
        while (*t == ' ' || *t == '\t')
            t++;
        if (strcmp(t, TAG_BEGIN) == 0) {
            skipping = 1;
            continue;
        }
        if (strcmp(t, TAG_END) == 0) {
            skipping = 0;
            continue;
        }
        if (!skipping) {
            strcat(out, line);
            strcat(out, "\n");
        }
    }
    free(copy);
    return out;
}

static int replace_file(const char *path, const char *content)
{
    char tmp[512];
    snprintf(tmp, sizeof tmp, "%s.tmpXXXXXX", path);

    int fd = mkstemp(tmp);
    if (fd < 0)
        return -1;

    FILE *f = fdopen(fd, "w");
    if (!f) {
        close(fd);
        unlink(tmp);
        return -1;
    }
    fputs(content, f);
    fclose(f);
    chmod(tmp, 0644);

    if (rename(tmp, path) != 0) {
        unlink(tmp);
        return -1;
    }
    return 0;
}

int hosts_write_block(void)
{
    char *old = read_file(HOSTS_FILE);
    if (!old)
        return -1;

    char *base = strip_block(old);
    free(old);
    if (!base)
        return -1;

    size_t cap = strlen(base) + (size_t)g_n_domains * 128 + 512;
    char *content = calloc(1, cap);
    if (!content) {
        free(base);
        return -1;
    }

    strcat(content, base);
    strcat(content, TAG_BEGIN "\n");
    char line[512];
    for (int i = 0; i < g_n_domains; i++) {
        snprintf(line, sizeof line, "%s %s\n", LISTEN_IP, g_domains[i]);
        strcat(content, line);
    }
    strcat(content, TAG_END "\n");

    int rc = replace_file(HOSTS_FILE, content);
    free(base);
    free(content);
    return rc;
}

int hosts_remove_block(void)
{
    char *old = read_file(HOSTS_FILE);
    if (!old)
        return -1;
    char *base = strip_block(old);
    free(old);
    if (!base)
        return -1;

    int rc = replace_file(HOSTS_FILE, base);
    free(base);
    return rc;
}

void hosts_apply(int on)
{
    if (on) {
        if (hosts_write_block() == 0)
            log_info("interception on");
        else
            log_error("写 hosts 失败");
    } else {
        if (hosts_remove_block() == 0)
            log_info("interception off");
        else
            log_error("还原 hosts 失败");
    }
}
