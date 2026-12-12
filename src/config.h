#ifndef STEAM_IPV6_CDN_CONFIG_H
#define STEAM_IPV6_CDN_CONFIG_H

#define PROG "steam_ipv6_cdn"
#define VERSION "1.0.0"

#define LISTEN_IP "127.0.0.19"
#define LISTEN_PORT 80

#ifndef STATE_DIR
#define STATE_DIR "/run/steam-ipv6-cdn"
#endif
#define CONTROL_SOCK STATE_DIR "/control.sock"

#define HOSTS_FILE "/etc/hosts"
#define TAG_BEGIN "# >>> steam-ipv6-cdn (managed by steam_ipv6_cdn) >>>"
#define TAG_END "# <<< steam-ipv6-cdn <<<"

#define MAX_IPS 8
#define MAX_HEAD (64 * 1024)
#define CONNECT_TIMEOUT 5
#define MAX_RETRY 4
#define DNS_TTL 300

extern const char *const g_domains[];
extern const int g_n_domains;

#endif
