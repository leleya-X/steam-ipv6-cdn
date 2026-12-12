#include "config.h"
#include "control.h"
#include "display.h"
#include "dns.h"
#include "hosts.h"
#include "proxy.h"
#include "util.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

static void usage(FILE *out)
{
    fprintf(out,
            "用法: %s <命令> [选项]\n\n"
            "服务只由 systemd 管理，没有第二条启动路径:\n"
            "  sudo systemctl start steam-ipv6-cdn\n"
            "  sudo systemctl stop steam-ipv6-cdn\n"
            "  systemctl status steam-ipv6-cdn\n\n"
            "诊断命令:\n"
            "  list                       列出受管域名\n"
            "  check                      检查域名 AAAA 与连通性\n"
            "  hosts on|off|show          查看/手工修复 hosts 拦截段\n"
            "  serve                      前台运行转发（由 systemd 调用，不要手动起）\n\n"
            "选项:\n"
            "  --port N        监听端口（默认 %d）\n",
            PROG, LISTEN_PORT);
}

static int probe_connect(const char *ip)
{
    int fd = socket(AF_INET6, SOCK_STREAM, 0);
    if (fd < 0)
        return -1;

    struct timeval tv = { 2, 0 };
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);

    struct sockaddr_in6 sa = { 0 };
    sa.sin6_family = AF_INET6;
    sa.sin6_port = htons(80);
    inet_pton(AF_INET6, ip, &sa.sin6_addr);

    int rc = connect(fd, (struct sockaddr *)&sa, sizeof sa);
    return rc == 0 ? fd : -1;
}

static void cmd_list(void)
{
    for (int i = 0; i < g_n_domains; i++)
        printf("%s\n", g_domains[i]);
    printf("\n%d domains total\n", g_n_domains);
}

static void cmd_check(void)
{
    printf("%-48s %-34s %s\n", "DOMAIN", "IPV6", "PROBE");
    printf("--------------------------------------------------------------------------"
           "--------------------\n");

    int ok = 0;
    for (int i = 0; i < g_n_domains; i++) {
        char ips[MAX_IPS][64];
        int n = dns_lookup(g_domains[i], ips, MAX_IPS);
        if (n <= 0) {
            printf("%-48s %-34s %s\n", g_domains[i], "-", "no-AAAA");
            continue;
        }

        int fd = probe_connect(ips[0]);
        if (fd < 0) {
            printf("%-48s %-34s %s\n", g_domains[i], ips[0], "connect-failed");
            continue;
        }

        char req[512];
        int rlen = snprintf(req, sizeof req,
                            "HEAD / HTTP/1.1\r\nHost: %s\r\nConnection: close\r\n\r\n",
                            g_domains[i]);
        (void)!write(fd, req, (size_t)rlen);

        char head[1024] = { 0 };
        ssize_t rn = read(fd, head, sizeof head - 1);
        close(fd);
        if (rn <= 0) {
            printf("%-48s %-34s %s\n", g_domains[i], ips[0], "read-failed");
            continue;
        }

        int status = 0;
        const char *sp = strchr(head, ' ');
        if (sp)
            status = atoi(sp + 1);
        printf("%-48s %-34s %d\n", g_domains[i], ips[0], status);
        ok++;
    }
    printf("\n%d/%d domains have IPv6 addresses\n", ok, g_n_domains);
}

static int cmd_hosts(const char *action)
{
    if (strcmp(action, "on") == 0) {
        if (hosts_write_block() != 0) {
            fprintf(stderr, "%s: error: 写 %s 失败\n", PROG, HOSTS_FILE);
            return 1;
        }
        log_info("wrote %d domain(s) -> %s in %s", g_n_domains, LISTEN_IP, HOSTS_FILE);
        return 0;
    }
    if (strcmp(action, "off") == 0) {
        if (hosts_remove_block() != 0) {
            fprintf(stderr, "%s: error: 写 %s 失败\n", PROG, HOSTS_FILE);
            return 1;
        }
        log_info("removed redirect block from %s", HOSTS_FILE);
        return 0;
    }
    if (strcmp(action, "show") == 0) {
        char *text = read_file(HOSTS_FILE);
        if (!text)
            return 1;
        char *copy = strdup(text);
        char *save = NULL;
        int inside = 0;
        for (char *line = strtok_r(copy, "\n", &save); line; line = strtok_r(NULL, "\n", &save)) {
            if (strcmp(line, TAG_BEGIN) == 0)
                inside = 1;
            if (inside)
                printf("%s\n", line);
            if (strcmp(line, TAG_END) == 0)
                inside = 0;
        }
        free(copy);
        free(text);
        return 0;
    }

    fprintf(stderr, "%s: error: hosts: 未知操作 %s\n", PROG, action);
    return 2;
}

static const char *unit_text =
    "[Unit]\n"
    "Description=Steam IPv6 CDN redirect\n"
    "After=network-online.target\n"
    "Wants=network-online.target\n"
    "\n"
    "[Service]\n"
    "Type=simple\n"
    "RuntimeDirectory=steam-ipv6-cdn\n"
    "RuntimeDirectoryMode=0777\n"
    "ExecStart=/usr/local/bin/steam_ipv6_cdn serve\n"
    "ExecStopPost=/usr/local/bin/steam_ipv6_cdn hosts off\n"
    "TimeoutStopSec=5\n"
    "Restart=always\n"
    "RestartSec=2\n"
    "\n"
    "[Install]\n"
    "WantedBy=multi-user.target\n";

static int copy_self(const char *dst)
{
    char exe[4096];
    ssize_t n = readlink("/proc/self/exe", exe, sizeof exe - 1);
    if (n <= 0)
        return -1;
    exe[n] = '\0';

    FILE *in = fopen(exe, "rb");
    if (!in)
        return -1;
    FILE *out = fopen(dst, "wb");
    if (!out) {
        fclose(in);
        return -1;
    }

    char buf[65536];
    size_t r;
    while ((r = fread(buf, 1, sizeof buf, in)) > 0)
        fwrite(buf, 1, r, out);

    fclose(in);
    fclose(out);
    chmod(dst, 0755);
    return 0;
}

/* 由 GUI 通过 pkexec 调用：装 CLI 到 /usr/local/bin，写 unit 并启用 */
static int cmd_install_service(void)
{
    if (geteuid() != 0) {
        fprintf(stderr, "%s: error: 需要 root，请用 pkexec 调用\n", PROG);
        return 1;
    }

    if (copy_self("/usr/local/bin/steam_ipv6_cdn") != 0) {
        fprintf(stderr, "%s: error: 复制 CLI 失败\n", PROG);
        return 1;
    }

    FILE *f = fopen("/etc/systemd/system/steam-ipv6-cdn.service", "w");
    if (!f) {
        fprintf(stderr, "%s: error: 写 unit 失败\n", PROG);
        return 1;
    }
    fputs(unit_text, f);
    fclose(f);

    int rc = system("systemctl daemon-reload");
    if (rc != 0)
        return 1;
    rc = system("systemctl enable --now steam-ipv6-cdn.service");
    if (rc != 0)
        return 1;

    printf("installed /usr/local/bin/steam_ipv6_cdn\n");
    printf("enabled steam-ipv6-cdn.service\n");
    return 0;
}

static int cmd_serve(int port)
{
    if (control_start() != 0) {
        fprintf(stderr, "%s: error: 无法启动 control 线程\n", PROG);
        return 1;
    }
    display_start();
    return proxy_run(port);
}

int main(int argc, char **argv)
{
    if (argc < 2) {
        usage(stderr);
        return 2;
    }

    const char *cmd = argv[1];
    int port = LISTEN_PORT;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--port") == 0 && i + 1 < argc)
            port = atoi(argv[++i]);
    }

    if (strcmp(cmd, "-h") == 0 || strcmp(cmd, "--help") == 0) {
        usage(stdout);
        return 0;
    }
    if (strcmp(cmd, "-V") == 0 || strcmp(cmd, "--version") == 0) {
        printf("%s %s\n", PROG, VERSION);
        return 0;
    }
    if (strcmp(cmd, "list") == 0) {
        cmd_list();
        return 0;
    }
    if (strcmp(cmd, "check") == 0) {
        cmd_check();
        return 0;
    }
    if (strcmp(cmd, "hosts") == 0) {
        if (argc < 3) {
            fprintf(stderr, "%s: error: hosts: 缺少操作 (on|off|show)\n", PROG);
            return 2;
        }
        return cmd_hosts(argv[2]);
    }
    if (strcmp(cmd, "serve") == 0)
        return cmd_serve(port);
    if (strcmp(cmd, "install-service") == 0)
        return cmd_install_service();

    fprintf(stderr, "%s: error: unknown command \"%s\"\n", PROG, cmd);
    fprintf(stderr, "Try '%s --help' for more information.\n", PROG);
    return 2;
}
