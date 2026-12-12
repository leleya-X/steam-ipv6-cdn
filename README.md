# steam-ipv6-cdn

让 Steam 下载只走 IPv6。复刻 [Dogfight360](https://www.dogfight360.com/blog/)《下载CDN重定向IPV6/IPV4工具包》的 Steam 部分。

## 结构

```
src/
  main.c        CLI 入口与子命令
  config.h      常量与域名表声明
  domains.c     23 个 CDN 域名
  util.c        日志、格式化、strip_port
  state.c       会话表与计数器
  dns.c         AAAA 解析（res_query + TTL 缓存 + 轮询）
  hosts.c       hosts 标记段读写
  http.c        HTTP 头解析与重建
  proxy.c       监听 127.0.0.19:80、转发、Range 续传
  control.c     control.sock（on/off/status）
  display.c     状态行
gui/steam_ipv6_cdn_gui.c       GTK4 / libadwaita 前端
gui/steam-ipv6-cdn-gui.desktop
steam-ipv6-cdn.service         systemd unit
packaging/PKGBUILD             AUR 包定义
packaging/steam-ipv6-cdn.install
Makefile
LICENSE                        MIT
```

## 组成

```
steam-ipv6-cdn.service（常驻，systemd 管）
  └─ steam_ipv6_cdn serve
       ├─ 监听 127.0.0.19:80
       ├─ control.sock：GUI 发 on/off/status，服务自己写/还原 hosts
       └─ 按 Host 查 AAAA，转发到 [IPv6]:80（保留 Host、多 IP 轮询、Range 续传）

steam-ipv6-cdn-gui（GTK4）
  └─ 只和服务对话 + systemctl is-enabled / enable 管理应用服务本身
```

## 安装

AUR：

```bash
yay -S steam-ipv6-cdn
```

本地构建（先把仓库地址改到 `packaging/PKGBUILD` 的 `url`）：

```bash
cd packaging
makepkg -si
```

PKGBUILD 用 `git+${url}.git` 作源，提交 AUR 前把 `url` 换成实际仓库地址，
然后 `makepkg --printsrcinfo > .SRCINFO`。

## 使用

```bash
sudo systemctl start steam-ipv6-cdn
sudo systemctl stop steam-ipv6-cdn
systemctl status steam-ipv6-cdn
```

或者打开应用菜单里的 **Steam IPv6 CDN**，拨开关。

首选项里有：状态刷新间隔、打开时检查域名、界面展示日志、应用服务、打开/关闭界面时自动开启/关闭拦截、清空日志、检查域名。

## 诊断

```bash
steam_ipv6_cdn list      # 受管域名
steam_ipv6_cdn check     # 每个域名的 AAAA 与连通性
```

## 说明

- hosts 全量写入 23 个 Steam 下载 CDN 域名，指向 `127.0.0.19`
- 转发保留 Host，多 IP 轮询，上游断开按 `Range` 续传
- DNS 自己查（本地 DNS + 公共 DNS 兜底），不受 hosts 干扰
- 没有 AAAA 的 CDN（如 `files.steam.nsclouds.cn`）请求会直接失败，不会回落到 IPv4
