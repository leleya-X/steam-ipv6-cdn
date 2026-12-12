# steam-ipv6-cdn

让 Steam 下载只走 IPv6。复刻 [Dogfight360](https://www.dogfight360.com/blog/)《下载CDN重定向IPV6/IPV4工具包》的 Steam 部分，纯 C 实现，附 GTK4 前端。

## 组成

```
steam-ipv6-cdn.service（常驻，systemd 管）
  └─ steam_ipv6_cdn serve
       ├─ 监听 127.0.0.19:80
       ├─ control.sock：GUI 发 on/off/status，服务自己写/还原 hosts
       └─ 按 Host 查 AAAA，转发到 [IPv6]:80

steam-ipv6-cdn-gui（GTK4 / libadwaita）
  └─ 只通过 control.sock 和服务对话，外加 systemctl is-enabled/enable 管理应用服务
```

## 结构

```
src/
  main.c        CLI 入口与子命令
  config.h      常量、域名表声明
  domains.c     23 个 Steam 下载 CDN 域名
  util.c        日志、字节/速率格式化、strip_port
  state.c       会话表、计数器、互斥锁
  dns.c         AAAA 解析（res_query + IPv6 公共 DNS 兜底 + TTL 缓存 + 轮询）
  hosts.c       标记段读写（临时文件 + rename）
  http.c        请求/响应头解析、请求重建
  proxy.c       监听 127.0.0.19:80、转发、Range 续传
  control.c     control.sock
  display.c     状态行
gui/
  steam_ipv6_cdn_gui.c           GTK4 / libadwaita 前端
  steam-ipv6-cdn-gui.desktop
steam-ipv6-cdn.service           systemd unit
packaging/                       AUR 包定义
Makefile
```

## 安装

AUR：

```bash
yay -S steam-ipv6-cdn
```

本地构建（先把 `packaging/PKGBUILD` 的 `url` 改成实际仓库地址）：

```bash
cd packaging
makepkg -si
```

## AppImage

不装包也能先试 GUI：

```bash
./packaging/appimage/build.sh
./dist/steam-ipv6-cdn-x86_64.AppImage
```

产物 `dist/steam-ipv6-cdn-x86_64.AppImage` 自带 CLI 和 GUI，不依赖发行版包管理器（GUI 仍用宿主机的 GTK4 / libadwaita）。

同一份 AppImage 也是 CLI：

```bash
./steam-ipv6-cdn-x86_64.AppImage list
./steam-ipv6-cdn-x86_64.AppImage check
```

AppImage 里不含 systemd unit：

- 打开「应用服务」时如果系统没有 unit，会用 `pkexec` 把 CLI 装到 `/usr/local/bin/steam_ipv6_cdn`、写入 `/etc/systemd/system/steam-ipv6-cdn.service`，然后 `daemon-reload` + `enable --now`。
- 系统连 systemd 都没有时，退回直接由 GUI 拉起 `serve`（`pkexec` 一次），首选项整体置灰并提示「未找到 systemd，无法调整服务属性」。

## 使用

```bash
sudo systemctl start steam-ipv6-cdn
sudo systemctl stop steam-ipv6-cdn
systemctl status steam-ipv6-cdn
```

或者打开应用菜单里的 **Steam IPv6 CDN**，拨开关。

首选项：状态刷新间隔、打开时检查域名、界面展示日志、应用服务（enable/disable）、打开/关闭界面时自动开启/关闭拦截、清空日志、检查域名。

改完 hosts 需要重启 Steam。

## 诊断

```bash
steam_ipv6_cdn list      # 受管域名
steam_ipv6_cdn check     # 每个域名的 AAAA 与连通性
steam_ipv6_cdn hosts show
```

## 实现要点

**只走 IPv6。** 下载链路只有 `socket(AF_INET6)` + `connect`：DNS 只查 AAAA，302 跳转目标没有 AAAA 时直接返回 502，不会回落到 IPv4。整个 `src/` 里唯一的 `AF_INET` 是本地监听 `127.0.0.19:80`。

**DNS 不读 hosts。** 先走系统 resolver（`res_query`，只查 AAAA，不碰 `/etc/hosts`），本地不返回记录时用 IPv6 直连公共 DNS（`2400:3200::1`、`2402:4e00::`）再问一次，结果缓存 300 秒。

**断线续传。** 上游中途断开时换下一个 AAAA 地址，带 `Range: bytes=<已收>-` 重发，最多 4 次。

**空闲零开销。** 没有连接时不轮询、不写盘、不输出；状态行只在有传输时刷新。

## 许可

MIT
