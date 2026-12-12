// steam_ipv6_cdn —— 让 Steam 下载 CDN 只走 IPv6
//
// Linux 复刻，对应 Dogfight360《下载CDN重定向IPV6/IPV4工具包》中的 Steam 部分
// （原版 steam_download2v6.go，Go/Windows 控制台程序）。
//
// 从原版 PE 里提取到的骨架：
//
//	main.updateHostsFile      写 <SystemRoot>\System32\drivers\etc\hosts
//	main.handleClientRequest  判断请求该往哪个 CDN 走
//	main.processTCPForward    把 TCP 连接转发到 CDN
//	main.transferData         双向搬运
//	main.getNextIP            多 IP 轮询
//	main.displayGlobalSpeed   控制台显示总速度
//	监听 "Listening on 127.0.0.19:80"
//
// 本实现同一条链路，另加：
//   - 每个连接的实时状态（当前 IPv6、状态、速率、已收/总量/剩余、重连次数）
//   - 断线重连（换 AAAA 地址 + Range 续传）
//
// 为什么不直接 301 到 http://[v6]/path：现在的 CDN 校验 Host，裸 IP 会 403：
//
//	$ curl -6 http://[240e:978:a0b:201::1a]/depot/731/chunk/aa..
//	HTTP/1.1 403 Forbidden
//	x-deny-reason: Host:depot-not-found-host-config
package main

import (
	"bufio"
	"bytes"
	"context"
	"crypto/rand"
	"encoding/binary"
	"errors"
	"flag"
	"fmt"
	"io"
	"net"
	"net/url"
	"os"
	"os/signal"
	"path/filepath"
	"sort"
	"strconv"
	"strings"
	"sync"
	"sync/atomic"
	"syscall"
	"time"
)

const (
	stateDir      = "/run/steam-ipv6-cdn"
	controlSocket = stateDir + "/control.sock"
	progName      = "steam_ipv6_cdn"
	version       = "1.0.0"
	listenIP      = "127.0.0.19" // 原版硬编码的回环地址，只用于 hosts 拦截
	listenPort    = 80           // hosts 不能带端口，必须 80
	defaultHosts  = "/etc/hosts"
	tagBegin      = "# >>> steam-ipv6-cdn (managed by steam_ipv6_cdn) >>>"
	tagEnd        = "# <<< steam-ipv6-cdn <<<"
	cdnPort       = 80
	dnsTTL        = 300 * time.Second
	dialTimeout   = 5 * time.Second
	headerTimeout = 30 * time.Second
	maxHeaderSize = 64 << 10
	copyBufSize   = 32 << 10
	maxRetries    = 4
	maxRedirects  = 0
)

// 域名表：取自原版 exe 的字符串池（steam_download2v6.go），按 CDN 厂商分组。
// 后几组是二级跳转域名 —— 原版 20250926 更新就是
// 「补全 Steam 白山云多个二级跳转域名防止 IPV4 流量泄露」。
var cdnGroups = []struct {
	name    string
	domains []string
}{
	{"aliyun", []string{"cdn-ali.content.steamchina.com"}},
	{"wangsu", []string{"cdn-ws.content.steamchina.com"}},
	{"tencent", []string{
		"cdn-qc.content.steamchina.com",
		"steampipe.steamcontent.tnkjmec.com",
	}},
	{"clngaa", []string{
		"dl.steam.clngaa.com",
		"dl.steam.clngaa.com.z.ngaagslb.net",
		"files.steam.nsclouds.cn",
	}},
	{"eccdnx", []string{"st.dl.eccdnx.com"}},
	{"baishan", []string{
		"st.dl.bscstorage.net",
		"zmxzw.bscgslb.com",
		"static-gslb-cm.sycontroller.com",
		"gstore.val.manlaxy.com",
		"gstore.val.manlaxy.com.ctot.baishangeek.cn",
		"f86a8fa9-rh.wanwang.space",
		"f86a8fa9-rh.wanwang.space.ctot.baishangeek.cn",
	}},
	{"volcengine", []string{
		"st-dl-eccdnx.tliveapp.com",
		"st-dl-eccdnx.tliveapp.com.cdn.dnsv1.com",
	}},
	{"huaweicloud", []string{
		"xz.pphimalayanrt.com",
		"xz.pphimalayanrt.com.m.alikunlun.com",
	}},
	{"steampowered", []string{
		"2cdn.mileweb.cs.steampowered.com",
		"2cdn.mileweb.cs.steampowered.com.8686c.com",
	}},
	{"misc", []string{"lv.queniujq.cn", "ztgdl.v.smogfly.cn"}},
}

var domainGroup = func() map[string]string {
	m := make(map[string]string)
	for _, g := range cdnGroups {
		for _, d := range g.domains {
			m[d] = g.name
		}
	}
	return m
}()

var verbose bool

// logger 非 nil 时日志交给面板统一渲染（TTY 下避免和原地重绘打架）。
var logger *display

// logf 统一日志格式：ISO8601 时间 + 级别 + 正文。
func logf(level, format string, a ...any) {
	line := fmt.Sprintf("%s %-5s %s", time.Now().Format("2006-01-02T15:04:05-07:00"), level,
		fmt.Sprintf(format, a...))
	if logger != nil {
		if level == "INFO" && !verbose {
			return // 面板模式下不刷屏，状态条已经说明了情况
		}
		logger.log(line)
		return
	}
	fmt.Fprintln(os.Stderr, line)
}

func infof(format string, a ...any) { logf("INFO", format, a...) }
func warnf(format string, a ...any) { logf("WARN", format, a...) }
func errf(format string, a ...any)  { logf("ERROR", format, a...) }

// fatal 统一错误出口：<prog>: error: <msg>，退出码 1。
func fatal(format string, a ...any) {
	fmt.Fprintf(os.Stderr, "%s: error: "+format+"\n", append([]any{progName}, a...)...)
	os.Exit(1)
}

// usageError 参数错误，退出码 2（GNU 惯例）。
func usageError(format string, a ...any) {
	fmt.Fprintf(os.Stderr, "%s: error: "+format+"\n", append([]any{progName}, a...)...)
	fmt.Fprintf(os.Stderr, "Try '%s --help' for more information.\n", progName)
	os.Exit(2)
}

// ---------------------------------------------------------------------------
// DNS：只查 AAAA，带 TTL 缓存与轮询
// ---------------------------------------------------------------------------

type dnsCache struct {
	mu      sync.Mutex
	entries map[string]entry
	rr      map[string]int
	bad     map[string]time.Time // IP -> 冷却截止
	wire    *wireResolver
}

type entry struct {
	expire time.Time
	ips    []string
}

func newDNSCache() *dnsCache {
	return &dnsCache{
		entries: make(map[string]entry),
		rr:      make(map[string]int),
		bad:     make(map[string]time.Time),
		wire:    newWireResolver(),
	}
}

func (c *dnsCache) lookup(host string) []string {
	c.mu.Lock()
	if e, ok := c.entries[host]; ok && time.Now().Before(e.expire) {
		ips := e.ips
		c.mu.Unlock()
		return ips
	}
	c.mu.Unlock()

	ctx, cancel := context.WithTimeout(context.Background(), 3*time.Second)
	defer cancel()

	// 只走自带的 DNS 查询，绝不使用系统解析器：
	// hosts 把域名指到 127.0.0.19 之后，系统解析器只会返回那条 IPv4，
	// 代理自己就查不到 AAAA 了。
	ips, err := c.wire.queryAAAA(ctx, host)

	c.mu.Lock()
	if err != nil {
		c.entries[host] = entry{expire: time.Now().Add(30 * time.Second)}
		c.mu.Unlock()
		warnf("%s 域名解析失败: %v", host, err)
		return nil
	}
	c.entries[host] = entry{expire: time.Now().Add(dnsTTL), ips: ips}
	c.mu.Unlock()
	return ips
}

// markFail 让某个 IP 冷却一会儿，下一轮轮询先跳过它。
func (c *dnsCache) markFail(ip string) {
	c.mu.Lock()
	c.bad[ip] = time.Now().Add(30 * time.Second)
	c.mu.Unlock()
}

// next 多 IP 轮询，跳过冷却中的地址；全都冷却时按顺序返回。
func (c *dnsCache) next(host string) string {
	ips := c.lookup(host)
	if len(ips) == 0 {
		return ""
	}
	c.mu.Lock()
	defer c.mu.Unlock()
	n := len(ips)
	now := time.Now()
	for i := 0; i < n; i++ {
		idx := (c.rr[host] + i) % n
		if exp, ok := c.bad[ips[idx]]; ok && now.Before(exp) {
			continue
		}
		c.rr[host] = c.rr[host] + i + 1
		return ips[idx]
	}
	idx := c.rr[host] % n
	c.rr[host]++
	return ips[idx]
}

// ---------------------------------------------------------------------------
// 连接状态
// ---------------------------------------------------------------------------

const (
	stConnecting = "connect"
	stForwarding = "transfer"
	stRetrying   = "retry"
	stDone       = "done"
	stFailed     = "failed"
)

type session struct {
	id   int
	host string

	mu      sync.Mutex
	ip      string
	status  string
	attempt int
	total   int64 // 本次响应总长度，-1 未知
	start   time.Time

	down atomic.Int64 // 已写给客户端的 body 字节
	up   atomic.Int64
}

func (s *session) snapshot() (ip, status string, attempt int, total, down, up int64) {
	s.mu.Lock()
	defer s.mu.Unlock()
	return s.ip, s.status, s.attempt, s.total, s.down.Load(), s.up.Load()
}

func (s *session) setIP(ip string) {
	s.mu.Lock()
	s.ip = ip
	s.mu.Unlock()
}

func (s *session) setStatus(st string) {
	s.mu.Lock()
	s.status = st
	s.mu.Unlock()
}

func (s *session) setTotal(n int64) {
	s.mu.Lock()
	s.total = n
	s.mu.Unlock()
}

func (s *session) setAttempt(n int) {
	s.mu.Lock()
	s.attempt = n
	s.mu.Unlock()
}

type registry struct {
	mu   sync.Mutex
	next int
	m    map[int]*session
}

func newRegistry() *registry { return &registry{m: make(map[int]*session)} }

func (r *registry) add(host string) *session {
	r.mu.Lock()
	defer r.mu.Unlock()
	r.next++
	s := &session{id: r.next, host: host, status: stConnecting, total: -1, start: time.Now()}
	r.m[s.id] = s
	return s
}

func (r *registry) remove(s *session) {
	r.mu.Lock()
	delete(r.m, s.id)
	r.mu.Unlock()
	globalDown.Add(s.down.Load())
	globalUp.Add(s.up.Load())
	globalConns.Add(1)
	_, _, attempt, _, _, _ := s.snapshot()
	globalRetry.Add(int64(attempt))
}

func (r *registry) list() []*session {
	r.mu.Lock()
	defer r.mu.Unlock()
	out := make([]*session, 0, len(r.m))
	for _, s := range r.m {
		out = append(out, s)
	}
	sort.Slice(out, func(i, j int) bool { return out[i].id < out[j].id })
	return out
}

var (
	globalDown  atomic.Int64
	globalUp    atomic.Int64
	globalConns atomic.Int64
	globalRetry atomic.Int64
)

// display 只用一行原地刷新：速度在最前面，其余都是次要信息。
type display struct {
	mu       sync.Mutex
	interval time.Duration
	out      *os.File
	tty      bool
	reg      *registry
	timer    *time.Timer
	last     map[int]int64
	rate     map[int]float64
	lastTime time.Time
}

func newDisplay(interval time.Duration) *display {
	d := &display{
		interval: interval,
		out:      os.Stdout,
		last:     make(map[int]int64),
		rate:     make(map[int]float64),
		lastTime: time.Now(),
	}
	if st, err := os.Stdout.Stat(); err == nil {
		d.tty = st.Mode()&os.ModeCharDevice != 0
	}
	return d
}

// log 只用于真正需要用户注意的行（WARN/ERROR）；状态条会把它挤到下一行。
func (d *display) log(line string) {
	if !d.tty {
		fmt.Fprintln(os.Stderr, line)
		return
	}
	fmt.Fprintf(d.out, "\r\033[2K%s\n", line)
}

// kick 只在有活跃连接时挂一个单次定时器；没有连接就完全不占定时器。
func (d *display) kick() {
	d.mu.Lock()
	defer d.mu.Unlock()
	if d.timer != nil {
		return
	}
	d.timer = time.AfterFunc(d.interval, d.tick)
}

func (d *display) tick() {
	d.mu.Lock()
	d.timer = nil
	d.mu.Unlock()

	if len(d.reg.list()) == 0 {
		d.finish()
		return
	}
	d.render(d.reg)
	if len(d.reg.list()) > 0 {
		d.kick()
	}
}

func (d *display) render(reg *registry) {
	now := time.Now()
	dt := now.Sub(d.lastTime).Seconds()
	if dt <= 0 {
		dt = 1
	}
	d.lastTime = now

	active := reg.list()
	var totalRate float64
	var liveDown int64
	for _, s := range active {
		_, _, _, _, down, _ := s.snapshot()
		prev, ok := d.last[s.id]
		if !ok {
			prev = down
		}
		inst := float64(down-prev) / dt
		prevRate := d.rate[s.id]
		rate := 0.3*inst + 0.7*prevRate
		d.rate[s.id] = rate
		d.last[s.id] = down
		totalRate += rate
		liveDown += down
	}
	seen := make(map[int]bool, len(active))
	for _, s := range active {
		seen[s.id] = true
	}
	for id := range d.last {
		if !seen[id] {
			delete(d.last, id)
			delete(d.rate, id)
		}
	}

	if len(active) == 0 {
		lastStat.Store("")
		return
	}

	line := fmt.Sprintf("↓ %s/s   累计 %s   %d 连接", fmtRate(totalRate),
		fmtBytes(globalDown.Load()+liveDown), len(active))
	if n := globalRetry.Load(); n > 0 {
		line += fmt.Sprintf("   重连 %d", n)
	}

	lastStat.Store(fmt.Sprintf("rate=%s conn=%d", fmtRate(totalRate), len(active)))
	if d.tty {
		fmt.Fprintf(d.out, "\r\033[2K%s", line)
	} else {
		fmt.Fprintln(d.out, line)
	}
}

func (d *display) finish() {
	if d.tty {
		fmt.Fprint(d.out, "\n")
	}
}

func fmtBytes(n int64) string {
	if n < 0 {
		return "-"
	}
	const unit = 1024.0
	if n < 1024 {
		return fmt.Sprintf("%dB", n)
	}
	f := float64(n)
	for _, u := range []string{"KB", "MB", "GB", "TB"} {
		f /= unit
		if f < unit || u == "TB" {
			return fmt.Sprintf("%.1f%s", f, u)
		}
	}
	return fmt.Sprintf("%.1fTB", f)
}

func fmtRate(n float64) string {
	if n < 0 {
		return "0B"
	}
	const unit = 1024.0
	if n < unit {
		return fmt.Sprintf("%.0fB", n)
	}
	f := n
	for _, u := range []string{"KB", "MB", "GB"} {
		f /= unit
		if f < unit || u == "GB" {
			return fmt.Sprintf("%.1f%s", f, u)
		}
	}
	return fmt.Sprintf("%.1fGB", f)
}

// ---------------------------------------------------------------------------
// HTTP 头
// ---------------------------------------------------------------------------

func readHead(br *bufio.Reader) ([]byte, error) {
	var buf []byte
	for {
		line, err := br.ReadBytes('\n')
		if err != nil {
			return buf, err
		}
		buf = append(buf, line...)
		if len(buf) > maxHeaderSize {
			return buf, errors.New("header too large")
		}
		if len(line) == 2 && line[0] == '\r' && line[1] == '\n' {
			return buf, nil
		}
		if len(line) == 1 && line[0] == '\n' {
			return buf, nil
		}
	}
}

type reqInfo struct {
	method    string
	target    string
	proto     string
	host      string
	close     bool
	rangeFrom int64 // 客户端自带 Range 起点，-1 表示没有
	headers   [][]byte
}

func parseHead(head []byte) (*reqInfo, error) {
	lines := bytes.Split(head, []byte("\r\n"))
	if len(lines) < 2 {
		return nil, errors.New("incomplete header")
	}
	first := strings.Fields(string(lines[0]))
	if len(first) < 3 {
		return nil, errors.New("bad request line")
	}
	ri := &reqInfo{method: first[0], target: first[1], proto: first[2], rangeFrom: -1}
	for _, ln := range lines[1:] {
		if len(ln) == 0 {
			continue
		}
		ri.headers = append(ri.headers, ln)
		low := strings.ToLower(string(ln))
		switch {
		case strings.HasPrefix(low, "host:"):
			ri.host = stripPort(string(ln[5:]))
		case strings.HasPrefix(low, "connection:") && strings.Contains(low, "close"):
			ri.close = true
		case strings.HasPrefix(low, "range:"):
			if from, ok := parseRangeFrom(string(ln[6:])); ok {
				ri.rangeFrom = from
			}
		}
	}
	if ri.host == "" && (strings.HasPrefix(ri.target, "http://") || strings.HasPrefix(ri.target, "https://")) {
		if u, err := url.Parse(ri.target); err == nil {
			ri.host = u.Hostname()
		}
	}
	return ri, nil
}

func parseRangeFrom(v string) (int64, bool) {
	v = strings.TrimSpace(v)
	if !strings.HasPrefix(v, "bytes=") {
		return 0, false
	}
	v = strings.TrimPrefix(v, "bytes=")
	if i := strings.IndexByte(v, '-'); i > 0 {
		n, err := strconv.ParseInt(strings.TrimSpace(v[:i]), 10, 64)
		if err == nil {
			return n, true
		}
	}
	return 0, false
}

func stripPort(host string) string {
	host = strings.TrimSpace(strings.ToLower(host))
	host = strings.TrimSuffix(host, ".")
	if strings.HasPrefix(host, "[") {
		if end := strings.IndexByte(host, ']'); end > 0 {
			return host[1:end]
		}
		return host
	}
	if strings.Count(host, ":") == 1 {
		return host[:strings.IndexByte(host, ':')]
	}
	return host
}

func originPath(target string) string {
	if strings.HasPrefix(target, "http://") || strings.HasPrefix(target, "https://") {
		if u, err := url.Parse(target); err == nil {
			p := u.EscapedPath()
			if p == "" {
				p = "/"
			}
			if u.RawQuery != "" {
				p += "?" + u.RawQuery
			}
			return p
		}
	}
	return target
}

// buildRequest 重写请求行、Host 头，并按需替换 Range（续传用）。
func buildRequest(ri *reqInfo, path, name, rangeVal string) []byte {
	var b bytes.Buffer
	fmt.Fprintf(&b, "%s %s %s\r\n", ri.method, path, ri.proto)
	wroteHost, wroteRange := false, false
	for _, ln := range ri.headers {
		low := strings.ToLower(string(ln))
		switch {
		case strings.HasPrefix(low, "host:"):
			fmt.Fprintf(&b, "Host: %s\r\n", name)
			wroteHost = true
		case strings.HasPrefix(low, "range:"):
			wroteRange = true
			if rangeVal != "" {
				fmt.Fprintf(&b, "Range: %s\r\n", rangeVal)
			} else {
				b.Write(ln)
				b.WriteString("\r\n")
			}
		default:
			b.Write(ln)
			b.WriteString("\r\n")
		}
	}
	if !wroteHost {
		fmt.Fprintf(&b, "Host: %s\r\n", name)
	}
	if rangeVal != "" && !wroteRange {
		fmt.Fprintf(&b, "Range: %s\r\n", rangeVal)
	}
	b.WriteString("\r\n")
	return b.Bytes()
}

// ---------------------------------------------------------------------------
// 响应
// ---------------------------------------------------------------------------

type respHead struct {
	raw           []byte
	reader        *bufio.Reader
	status        int
	contentLength int64
	chunked       bool
	connClose     bool
	location      string
}

func parseRespHead(raw []byte) (*respHead, error) {
	lines := bytes.Split(raw, []byte("\r\n"))
	if len(lines) == 0 {
		return nil, errors.New("empty response")
	}
	f := strings.Fields(string(lines[0]))
	if len(f) < 2 {
		return nil, errors.New("bad status line")
	}
	code, err := strconv.Atoi(f[1])
	if err != nil {
		return nil, errors.New("bad status code")
	}
	rh := &respHead{raw: raw, status: code, contentLength: -1}
	for _, ln := range lines[1:] {
		s := string(ln)
		if s == "" {
			continue
		}
		k, v, ok := strings.Cut(s, ":")
		if !ok {
			continue
		}
		switch strings.ToLower(strings.TrimSpace(k)) {
		case "content-length":
			if n, err := strconv.ParseInt(strings.TrimSpace(v), 10, 64); err == nil {
				rh.contentLength = n
			}
		case "transfer-encoding":
			if strings.Contains(strings.ToLower(v), "chunked") {
				rh.chunked = true
			}
		case "connection":
			if strings.Contains(strings.ToLower(v), "close") {
				rh.connClose = true
			}
		case "location":
			rh.location = strings.TrimSpace(v)
		}
	}
	return rh, nil
}

// ---------------------------------------------------------------------------
// 拷贝
// ---------------------------------------------------------------------------

func copyFixed(dst io.Writer, src io.Reader, n int64, s *session) (int64, error) {
	buf := make([]byte, copyBufSize)
	var written int64
	for written < n {
		want := int64(len(buf))
		if n-written < want {
			want = n - written
		}
		r, err := src.Read(buf[:want])
		if r > 0 {
			if _, werr := dst.Write(buf[:r]); werr != nil {
				return written, werr
			}
			written += int64(r)
			s.down.Add(int64(r))
		}
		if err != nil {
			if written >= n {
				return written, nil
			}
			return written, err
		}
	}
	return written, nil
}

func copyUntilEOF(dst io.Writer, src io.Reader, s *session) (int64, error) {
	buf := make([]byte, copyBufSize)
	var written int64
	for {
		r, err := src.Read(buf)
		if r > 0 {
			if _, werr := dst.Write(buf[:r]); werr != nil {
				return written, werr
			}
			written += int64(r)
			s.down.Add(int64(r))
		}
		if err != nil {
			if errors.Is(err, io.EOF) {
				return written, nil
			}
			return written, err
		}
	}
}

func copyChunked(dst io.Writer, src *bufio.Reader, s *session) (int64, error) {
	var written int64
	for {
		line, err := src.ReadBytes('\n')
		if err != nil {
			return written, err
		}
		if _, werr := dst.Write(line); werr != nil {
			return written, werr
		}
		size, err := strconv.ParseInt(strings.TrimSpace(string(line)), 16, 64)
		if err != nil {
			return written, errors.New("bad chunk size")
		}
		if size == 0 {
			for {
				l, err := src.ReadBytes('\n')
				if err != nil {
					return written, err
				}
				if _, werr := dst.Write(l); werr != nil {
					return written, werr
				}
				if strings.TrimSpace(string(l)) == "" {
					return written, nil
				}
			}
		}
		n, err := copyFixed(dst, src, size+2, s) // data + CRLF
		written += n
		if err != nil {
			return written, err
		}
	}
}

// ---------------------------------------------------------------------------
// 转发 + 断线重连
// ---------------------------------------------------------------------------

type proxyOpts struct {
	listen      string
	port        int
	hostsFile   string
	keepHosts   bool
	statusEvery time.Duration
}

var errNoAAAA = errors.New("no AAAA record")

func dialUpstream(cache *dnsCache, name string) (net.Conn, string, error) {
	port := strconv.Itoa(cdnPort)
	var lastErr error
	for attempt := 0; attempt < 3; attempt++ {
		ip := cache.next(name)
		if ip == "" {
			return nil, "", errNoAAAA
		}
		d := net.Dialer{Timeout: dialTimeout}
		conn, err := d.Dial("tcp6", net.JoinHostPort(ip, port))
		if err == nil {
			return conn, ip, nil
		}
		lastErr = err
		warnf("连不上 [%s]:%s: %v，换下一个地址", ip, port, err)
	}
	return nil, "", lastErr
}

func handleConn(c net.Conn, cache *dnsCache, reg *registry, opts proxyOpts, disp *display) {
	defer c.Close()
	br := bufio.NewReaderSize(c, copyBufSize)
	var sess *session
	defer func() {
		if sess != nil {
			reg.remove(sess)
		}
	}()

	for {
		c.SetReadDeadline(time.Now().Add(headerTimeout))
		head, err := readHead(br)
		if err != nil || len(head) == 0 {
			return
		}
		c.SetReadDeadline(time.Time{})

		ri, err := parseHead(head)
		if err != nil {
			reply(c, 400, "bad request")
			return
		}
		name := stripPort(ri.host)
		if name == "" {
			reply(c, 400, "missing host")
			return
		}

		if sess == nil {
			sess = reg.add(name)
			if disp != nil {
				disp.kick()
			}
		}
		keep := forwardOne(c, br, ri, name, cache, sess, opts)
		if !keep {
			return
		}
	}
}

// forwardOne 转发一个请求；上游中途断开时自动换 IP + Range 续传。
func forwardOne(c net.Conn, br *bufio.Reader, ri *reqInfo, name string, cache *dnsCache, sess *session, opts proxyOpts) bool {
	path := originPath(ri.target)
	var sent int64
	var total int64 = -1
	headerSent := false
	sess.setTotal(-1)

	for attempt := 0; attempt <= maxRetries; attempt++ {
		if attempt > 0 {
			sess.setStatus(stRetrying)
			sess.setAttempt(attempt)
			warnf("%s 断开，第 %d/%d 次重连（已收 %s）", name, attempt, maxRetries, fmtBytes(sent))
		}
		if attempt == 0 {
			sess.setStatus(stConnecting)
		}
		up, ip, err := dialUpstream(cache, name)
		if err != nil {
			if errors.Is(err, errNoAAAA) {
				errf("%s 没有 IPv6 地址，这条线路走不通", name)
				reply(c, 502, "no AAAA record")
			} else {
				errf("%s: %v", name, err)
				reply(c, 502, "upstream unreachable")
			}
			sess.setStatus(stFailed)
			return false
		}
		sess.setIP(ip)

		rangeVal := ""
		if headerSent {
			base := int64(0)
			if ri.rangeFrom >= 0 {
				base = ri.rangeFrom
			}
			rangeVal = fmt.Sprintf("bytes=%d-", base+sent)
		}
		if _, err := up.Write(buildRequest(ri, path, name, rangeVal)); err != nil {
			up.Close()
			continue
		}

		up.SetReadDeadline(time.Now().Add(headerTimeout))
		rh, err := readResponse(up)
		if err != nil {
			up.Close()
			warnf("%s 响应头读取失败: %v", name, err)
			continue
		}
		up.SetReadDeadline(time.Time{})

		if headerSent && rh.status != 206 {
			errf("%s 拒绝续传（HTTP %d）", name, rh.status)
			up.Close()
			sess.setStatus(stFailed)
			return false
		}
		if !headerSent && rh.location != "" {
			if u, err := url.Parse(rh.location); err == nil && u.Hostname() != "" {
				if _, managed := domainGroup[strings.ToLower(u.Hostname())]; !managed {
					warnf("%s 跳转到 %s（不在列表里），Steam 会直接走 IPv4", name, u.Hostname())
				}
			}
		}
		if !headerSent {
			if _, err := c.Write(rh.raw); err != nil {
				up.Close()
				return false
			}
			headerSent = true
			total = rh.contentLength
			if rh.chunked {
				total = -1
			}
			sess.setTotal(total)
			if ri.method == "HEAD" || rh.status == 204 || rh.status == 304 {
				up.Close()
				sess.setStatus(stDone)
				return !rh.connClose && !ri.close
			}
		}

		sess.setStatus(stForwarding)
		n, err := copyBody(c, up, rh, sess)
		sent += n
		up.Close()

		if err == nil {
			sess.setStatus(stDone)
			infof("%s -> [%s] %d done, %s received in %s", name, ip, rh.status,
				fmtBytes(sent), time.Since(sess.start).Round(time.Millisecond))
			return !rh.connClose && !ri.close
		}
		if total >= 0 && sent >= total {
			sess.setStatus(stDone)
			return !rh.connClose && !ri.close
		}
		if rh.chunked || total < 0 {
			errf("%s 长度未知，无法续传", name)
			sess.setStatus(stFailed)
			return false
		}
		warnf("%s 断开于 %s / %s，准备续传", name, fmtBytes(sent), fmtBytes(total))
	}
	sess.setStatus(stFailed)
	errf("%s 重试 %d 次仍失败", name, maxRetries)
	return false
}

func readResponse(conn net.Conn) (*respHead, error) {
	br := bufio.NewReaderSize(conn, copyBufSize)
	raw, err := readHead(br)
	if err != nil {
		return nil, err
	}
	rh, err := parseRespHead(raw)
	if err != nil {
		return nil, err
	}
	rh.reader = br
	return rh, nil
}

func copyBody(dst io.Writer, conn net.Conn, rh *respHead, s *session) (int64, error) {
	switch {
	case rh.chunked:
		return copyChunked(dst, rh.reader, s)
	case rh.contentLength >= 0:
		return copyFixed(dst, rh.reader, rh.contentLength, s)
	default:
		return copyUntilEOF(dst, rh.reader, s)
	}
}

func reply(c net.Conn, code int, body string) {
	reason := map[int]string{400: "Bad Request", 404: "Not Found", 502: "Bad Gateway"}[code]
	msg := fmt.Sprintf("HTTP/1.1 %d %s\r\nContent-Length: %d\r\nContent-Type: text/plain\r\nConnection: close\r\n\r\n%s",
		code, reason, len(body), body)
	_, _ = c.Write([]byte(msg))
}

// ---------------------------------------------------------------------------
// 服务
// ---------------------------------------------------------------------------

// 拦截状态由服务自己保存，GUI 通过 /run/steam-ipv6-cdn/control.sock 直接对话。
var intercepted atomic.Bool

var lastStat atomic.Value // "rate=12.3MB/s conn=3"，供 status 命令返回

func applyHosts(on bool) {
	if on {
		if err := writeHosts(defaultHosts, allHostLines()); err != nil {
			errf("写 hosts 失败: %v", err)
			return
		}
		infof("interception on")
		return
	}
	data, err := os.ReadFile(defaultHosts)
	if err != nil {
		return
	}
	if err := os.WriteFile(defaultHosts, []byte(stripBlock(string(data))), 0o644); err != nil {
		errf("还原 hosts 失败: %v", err)
		return
	}
	infof("interception off")
}

// controlListen 在 unix socket 上接受 GUI 的 on/off/status 命令。
func controlListen() {
	_ = os.MkdirAll(stateDir, 0o777)
	_ = os.Remove(controlSocket)

	ln, err := net.Listen("unix", controlSocket)
	if err != nil {
		warnf("控制 socket 监听失败: %v", err)
		return
	}
	_ = os.Chmod(controlSocket, 0o666)

	for {
		conn, err := ln.Accept()
		if err != nil {
			return
		}
		go func(c net.Conn) {
			defer c.Close()
			sc := bufio.NewScanner(c)
			for sc.Scan() {
				switch strings.TrimSpace(sc.Text()) {
				case "on":
					applyHosts(true)
					intercepted.Store(true)
					fmt.Fprintln(c, "ok on")
				case "off":
					applyHosts(false)
					intercepted.Store(false)
					fmt.Fprintln(c, "ok off")
				case "status":
					state := "off"
					if intercepted.Load() {
						state = "on"
					}
					extra, _ := lastStat.Load().(string)
					if state == "on" && extra != "" {
						fmt.Fprintf(c, "state on %s\n", extra)
					} else {
						fmt.Fprintf(c, "state %s\n", state)
					}
				default:
					fmt.Fprintln(c, "err unknown")
				}
			}
		}(conn)
	}
}

func runServer(opts proxyOpts) error {
	addr := net.JoinHostPort(opts.listen, strconv.Itoa(opts.port))
	ln, err := net.Listen("tcp", addr)
	if err != nil {
		if errors.Is(err, syscall.EACCES) || errors.Is(err, syscall.EPERM) {
			return fmt.Errorf("bind %s: permission denied (ports <1024 need root, or use --port 8080)", addr)
		}
		return fmt.Errorf("listen %s: %w", addr, err)
	}
	defer ln.Close()

	go controlListen()

	reg := newRegistry()
	var disp *display
	if opts.statusEvery > 0 {
		disp = newDisplay(opts.statusEvery)
		disp.reg = reg
		logger = disp
		defer func() { logger = nil }()
	}

	cache := newDNSCache()

	sig := make(chan os.Signal, 1)
	signal.Notify(sig, syscall.SIGINT, syscall.SIGTERM)
	go func() {
		<-sig
		_ = ln.Close()
	}()

	var wg sync.WaitGroup
	for {
		conn, err := ln.Accept()
		if err != nil {
			break
		}
		wg.Add(1)
		go func(c net.Conn) {
			defer wg.Done()
			handleConn(c, cache, reg, opts, disp)
		}(conn)
	}
	wg.Wait()
	return nil
}

// ---------------------------------------------------------------------------
// hosts 管理
// ---------------------------------------------------------------------------

func readHosts(path string) string {
	b, err := os.ReadFile(path)
	if err != nil {
		return ""
	}
	return string(b)
}

func stripBlock(text string) string {
	var b strings.Builder
	skipping := false
	for _, line := range strings.SplitAfter(text, "\n") {
		trimmed := strings.TrimSpace(line)
		switch {
		case trimmed == tagBegin:
			skipping = true
		case trimmed == tagEnd:
			skipping = false
		case !skipping:
			b.WriteString(line)
		}
	}
	return b.String()
}

func writeHosts(path string, lines []string) error {
	text := stripBlock(readHosts(path))
	if text != "" && !strings.HasSuffix(text, "\n") {
		text += "\n"
	}
	var b strings.Builder
	b.WriteString(text)
	b.WriteString(tagBegin + "\n")
	for _, l := range lines {
		b.WriteString(l + "\n")
	}
	b.WriteString(tagEnd + "\n")

	dir := filepath.Dir(path)
	tmp, err := os.CreateTemp(dir, ".hosts.")
	if err != nil {
		return err
	}
	tmpName := tmp.Name()
	if _, err := tmp.WriteString(b.String()); err != nil {
		tmp.Close()
		os.Remove(tmpName)
		return err
	}
	if err := tmp.Close(); err != nil {
		os.Remove(tmpName)
		return err
	}
	_ = os.Chmod(tmpName, 0o644)
	return os.Rename(tmpName, path)
}

// allHostLines 把全部内置域名写成 hosts 行（原版行为：全拦，不做筛选）。
func allHostLines() []string {
	lines := make([]string, 0, len(domainGroup))
	for d := range domainGroup {
		lines = append(lines, listenIP+" "+d)
	}
	sort.Strings(lines)
	return lines
}

func requireRoot(path string) {
	if os.Geteuid() == 0 {
		return
	}
	if abs, err := filepath.Abs(path); err == nil && abs != defaultHosts {
		return
	}
	fatal("%s is not writable without root; re-run with sudo", defaultHosts)
}

// ---------------------------------------------------------------------------
// check / list
// ---------------------------------------------------------------------------

type probeResult struct {
	domain string
	group  string
	ip     string
	extra  string
}

func probeDomain(cache *dnsCache, domain string, timeout time.Duration) probeResult {
	r := probeResult{domain: domain, group: domainGroup[domain]}
	ips := cache.lookup(domain)
	if len(ips) == 0 {
		r.ip = "-"
		r.extra = "no-AAAA"
		return r
	}
	r.ip = ips[0]
	start := time.Now()
	conn, err := net.DialTimeout("tcp6", net.JoinHostPort(ips[0], strconv.Itoa(cdnPort)), timeout)
	if err != nil {
		r.extra = "connect-failed"
		return r
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(timeout))
	_, _ = conn.Write([]byte("HEAD / HTTP/1.1\r\nHost: " + domain + "\r\nConnection: close\r\n\r\n"))
	line, err := bufio.NewReader(conn).ReadString('\n')
	if err != nil {
		r.extra = "read-failed"
		return r
	}
	f := strings.Fields(line)
	status := "?"
	if len(f) >= 2 {
		status = f[1]
	}
	r.extra = fmt.Sprintf("%s %dms", status, time.Since(start).Milliseconds())
	return r
}

func cmdCheck(args []string) {
	fs := flag.NewFlagSet("check", flag.ExitOnError)
	fs.SetOutput(os.Stderr)
	timeout := fs.Duration("timeout", 2*time.Second, "per-domain probe timeout")
	_ = fs.Parse(args)

	cache := newDNSCache()
	results := make([]probeResult, len(domainGroup))
	var wg sync.WaitGroup
	sem := make(chan struct{}, 8)
	i := 0
	for d := range domainGroup {
		wg.Add(1)
		sem <- struct{}{}
		go func(idx int, domain string) {
			defer wg.Done()
			defer func() { <-sem }()
			results[idx] = probeDomain(cache, domain, *timeout)
		}(i, d)
		i++
	}
	wg.Wait()

	sort.Slice(results, func(i, j int) bool {
		if results[i].group != results[j].group {
			return results[i].group < results[j].group
		}
		return results[i].domain < results[j].domain
	})

	fmt.Printf("%-48s %-12s %-34s %s\n", "DOMAIN", "CDN", "IPV6", "PROBE")
	fmt.Println(strings.Repeat("-", 110))
	ok := 0
	for _, r := range results {
		if r.ip != "-" {
			ok++
		}
		fmt.Printf("%-48s %-12s %-34s %s\n", r.domain, r.group, r.ip, r.extra)
	}
	fmt.Printf("\n%d/%d domains have IPv6 addresses\n", ok, len(results))
	if ok == 0 {
		os.Exit(1)
	}
}

func cmdList() {
	for _, g := range cdnGroups {
		fmt.Printf("[%s]\n", g.name)
		for _, d := range g.domains {
			fmt.Printf("  %s\n", d)
		}
	}
	fmt.Printf("\n%d domains total\n", len(domainGroup))
}

// ---------------------------------------------------------------------------
// 子命令
// ---------------------------------------------------------------------------

func cmdHosts(args []string) {
	var action string
	rest := make([]string, 0, len(args))
	for _, a := range args {
		switch a {
		case "on", "off", "show", "static":
			if action == "" {
				action = a
				continue
			}
		}
		rest = append(rest, a)
	}
	fs := flag.NewFlagSet("hosts", flag.ExitOnError)
	fs.SetOutput(os.Stderr)
	hostsFile := fs.String("hosts-file", defaultHosts, "hosts file path")
	_ = fs.Parse(rest)
	if action == "" {
		usageError("hosts: missing action (on|off|show|static)")
	}
	path := *hostsFile

	switch action {
	case "show":
		inside, found := false, false
		for _, line := range strings.Split(readHosts(path), "\n") {
			if strings.TrimSpace(line) == tagBegin {
				inside = true
			}
			if inside {
				fmt.Println(line)
				found = true
			}
			if strings.TrimSpace(line) == tagEnd {
				inside = false
			}
		}
		if !found {
			fmt.Printf("%s: no steam-ipv6-cdn block\n", path)
		}

	case "on":
		requireRoot(path)
		lines := allHostLines()
		if err := writeHosts(path, lines); err != nil {
			fatal("write %s: %v", path, err)
		}
		infof("wrote %d domain(s) -> %s in %s", len(lines), listenIP, path)

	case "off":
		requireRoot(path)
		if err := writeHosts(path, nil); err != nil {
			fatal("write %s: %v", path, err)
		}
		if err := os.WriteFile(path, []byte(stripBlock(readHosts(path))), 0o644); err != nil {
			fatal("write %s: %v", path, err)
		}
		infof("removed redirect block from %s", path)

	case "static":
		requireRoot(path)
		cache := newDNSCache()
		var lines, missing []string
		for d := range domainGroup {
			ips := cache.lookup(d)
			if len(ips) > 0 {
				lines = append(lines, ips[0]+" "+d)
			} else {
				missing = append(missing, d)
			}
		}
		if len(lines) == 0 {
			fatal("no domain resolved to an AAAA record; check network/DNS")
		}
		sort.Strings(lines)
		if err := writeHosts(path, lines); err != nil {
			fatal("write %s: %v", path, err)
		}
		infof("pinned %d domain(s) to their IPv6 addresses in %s", len(lines), path)
		if len(missing) > 0 {
			warnf("skipped (no AAAA): %s", strings.Join(missing, ", "))
		}

	default:
		usageError("hosts: unknown action %q", action)
	}
}

func serveFlags(fs *flag.FlagSet) *proxyOpts {
	opts := &proxyOpts{}
	fs.StringVar(&opts.listen, "listen", listenIP, "listen address")
	fs.IntVar(&opts.port, "port", listenPort, "listen port")
	fs.StringVar(&opts.hostsFile, "hosts-file", defaultHosts, "hosts file path")
	fs.DurationVar(&opts.statusEvery, "status", 500*time.Millisecond, "状态刷新间隔，0 关闭")
	fs.BoolVar(&verbose, "v", false, "打印详细信息")
	return opts
}

func cmdServe(args []string) {
	fs := flag.NewFlagSet("serve", flag.ExitOnError)
	fs.SetOutput(os.Stderr)
	opts := serveFlags(fs)
	_ = fs.Parse(args)
	if err := runServer(*opts); err != nil {
		fatal("%v", err)
	}
}

func usage(w io.Writer) {
	fmt.Fprintf(w, `用法: steam_ipv6_cdn <命令> [选项]

服务只由 systemd 管理，没有第二条启动路径:
  sudo systemctl start steam-ipv6-cdn
  sudo systemctl stop steam-ipv6-cdn
  systemctl status steam-ipv6-cdn

诊断命令:
  list                       列出受管域名
  check                      检查域名 AAAA 与连通性
  hosts on|off|show|static   查看/手工修复 hosts 拦截段
  serve                      前台运行转发（由 systemd 调用，不要手动起）

选项:
  --port N        监听端口（默认 %d）
  --hosts-file    指定 hosts 文件（默认 %s）
  --status D      状态刷新间隔，0 关闭（默认 500ms）
  -v              打印详细信息
`, listenPort, defaultHosts)
}

func main() {
	if len(os.Args) < 2 {
		usage(os.Stderr)
		os.Exit(2)
	}
	switch os.Args[1] {
	case "-h", "--help", "help":
		usage(os.Stdout)
	case "-V", "--version", "version":
		fmt.Printf("%s %s\n", progName, version)
	case "list":
		cmdList()
	case "check":
		cmdCheck(os.Args[2:])
	case "hosts":
		cmdHosts(os.Args[2:])
	case "serve":
		cmdServe(os.Args[2:])
	default:
		usageError("unknown command %q", os.Args[1])
	}
}

// ---------------------------------------------------------------------------
// 直接发 DNS AAAA 查询（绕过 /etc/hosts）
// ---------------------------------------------------------------------------

type wireResolver struct {
	servers []string
}

// 公共 DNS 兜底：校园网/家宽的 DNS 经常不返回 AAAA（原版 FAQ 也是让你换成 223.5.5.5）。
var publicDNS = []string{"223.5.5.5:53", "119.29.29.29:53"}

func newWireResolver() *wireResolver {
	servers := resolvServers("/etc/resolv.conf")
	seen := make(map[string]bool, len(servers))
	for _, s := range servers {
		seen[s] = true
	}
	for _, s := range publicDNS {
		if !seen[s] {
			servers = append(servers, s)
		}
	}
	return &wireResolver{servers: servers}
}

func resolvServers(path string) []string {
	data, err := os.ReadFile(path)
	if err != nil {
		return nil
	}
	var out []string
	for _, line := range strings.Split(string(data), "\n") {
		f := strings.Fields(line)
		if len(f) >= 2 && f[0] == "nameserver" {
			addr := f[1]
			if _, _, err := net.SplitHostPort(addr); err != nil {
				addr = net.JoinHostPort(addr, "53")
			}
			out = append(out, addr)
		}
	}
	return out
}

func (w *wireResolver) queryAAAA(ctx context.Context, host string) ([]string, error) {
	if len(w.servers) == 0 {
		return nil, errors.New("no nameserver in resolv.conf")
	}
	var lastErr error
	hadEmpty := false
	for _, srv := range w.servers {
		ips, err := queryServer(ctx, srv, host)
		if err != nil {
			lastErr = err
			continue
		}
		if len(ips) > 0 {
			return ips, nil
		}
		hadEmpty = true // 本地 DNS 回了 NODATA，继续问下一个
	}
	if hadEmpty {
		return nil, nil
	}
	return nil, lastErr
}

func buildQuery(host string) []byte {
	var b bytes.Buffer
	var idb [2]byte
	_, _ = rand.Read(idb[:])
	b.Write(idb[:])
	b.Write([]byte{0x01, 0x00})                                     // RD
	b.Write([]byte{0x00, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}) // QDCOUNT=1
	for _, part := range strings.Split(strings.TrimSuffix(host, "."), ".") {
		if part == "" {
			continue
		}
		b.WriteByte(byte(len(part)))
		b.WriteString(part)
	}
	b.WriteByte(0)
	b.Write([]byte{0x00, 0x1c, 0x00, 0x01}) // AAAA IN
	return b.Bytes()
}

func queryServer(ctx context.Context, server, host string) ([]string, error) {
	q := buildQuery(host)
	id := binary.BigEndian.Uint16(q[:2])

	d := net.Dialer{Timeout: 3 * time.Second}
	conn, err := d.DialContext(ctx, "udp", server)
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
	if _, err := conn.Write(q); err != nil {
		return nil, err
	}
	resp := make([]byte, 4096)
	n, err := conn.Read(resp)
	if err != nil {
		return queryServerTCP(ctx, server, q, id)
	}
	ips, truncated, perr := parseAnswer(resp[:n], id)
	if perr != nil {
		return nil, perr
	}
	if truncated {
		return queryServerTCP(ctx, server, q, id)
	}
	return ips, nil
}

func queryServerTCP(ctx context.Context, server string, q []byte, id uint16) ([]string, error) {
	d := net.Dialer{Timeout: 3 * time.Second}
	conn, err := d.DialContext(ctx, "tcp", server)
	if err != nil {
		return nil, err
	}
	defer conn.Close()
	_ = conn.SetDeadline(time.Now().Add(3 * time.Second))
	msg := append([]byte{byte(len(q) >> 8), byte(len(q))}, q...)
	if _, err := conn.Write(msg); err != nil {
		return nil, err
	}
	var lenBuf [2]byte
	if _, err := io.ReadFull(conn, lenBuf[:]); err != nil {
		return nil, err
	}
	n := int(binary.BigEndian.Uint16(lenBuf[:]))
	resp := make([]byte, n)
	if _, err := io.ReadFull(conn, resp); err != nil {
		return nil, err
	}
	ips, _, err := parseAnswer(resp, id)
	return ips, err
}

func parseAnswer(b []byte, id uint16) ([]string, bool, error) {
	if len(b) < 12 {
		return nil, false, errors.New("short DNS response")
	}
	if binary.BigEndian.Uint16(b[0:2]) != id {
		return nil, false, errors.New("DNS transaction ID mismatch")
	}
	flags := binary.BigEndian.Uint16(b[2:4])
	truncated := flags&0x0200 != 0
	if flags&0x8000 == 0 {
		return nil, truncated, errors.New("not a DNS response")
	}
	if flags&0x000f != 0 {
		return nil, truncated, nil // NXDOMAIN / SERVFAIL 等
	}
	qd := int(binary.BigEndian.Uint16(b[4:6]))
	an := int(binary.BigEndian.Uint16(b[6:8]))
	off := 12
	for i := 0; i < qd; i++ {
		var err error
		off, err = skipName(b, off)
		if err != nil {
			return nil, truncated, err
		}
		off += 4
	}
	var ips []string
	seen := make(map[string]bool)
	for i := 0; i < an; i++ {
		var err error
		off, err = skipName(b, off)
		if err != nil || off+10 > len(b) {
			break
		}
		typ := binary.BigEndian.Uint16(b[off:])
		class := binary.BigEndian.Uint16(b[off+2:])
		rdlen := int(binary.BigEndian.Uint16(b[off+8:]))
		off += 10
		if off+rdlen > len(b) {
			break
		}
		if typ == 28 && class == 1 && rdlen == 16 {
			ip := net.IP(b[off : off+16]).String()
			if !seen[ip] {
				seen[ip] = true
				ips = append(ips, ip)
			}
		}
		off += rdlen
	}
	return ips, truncated, nil
}

func skipName(b []byte, off int) (int, error) {
	for {
		if off >= len(b) {
			return 0, errors.New("name out of bounds")
		}
		l := int(b[off])
		if l == 0 {
			return off + 1, nil
		}
		if l&0xc0 == 0xc0 {
			if off+2 > len(b) {
				return 0, errors.New("compression pointer out of bounds")
			}
			return off + 2, nil
		}
		off += 1 + l
	}
}
