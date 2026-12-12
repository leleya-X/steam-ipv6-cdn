#ifndef STEAM_IPV6_CDN_HOSTS_H
#define STEAM_IPV6_CDN_HOSTS_H

/* 写入/移除标记段，成功返回 0 */
int hosts_write_block(void);
int hosts_remove_block(void);

/* on=1 写拦截，on=0 还原 */
void hosts_apply(int on);

#endif
