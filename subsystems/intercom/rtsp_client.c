/*
 * rtsp_client.c - 极简 RTSP 客户端 (TCP interleaved)
 *
 * 设计目标: 体积最小 (MIPS 嵌入式, 无 live555/ffmpeg)。
 * 只支持: 单 TCP 连接, interleaved RTP (channel 0),
 * 状态行 + Session/CSeq 头的最低限度解析。
 */
#include "rtsp_client.h"
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <netdb.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>
#include <poll.h>

/* === URL 解析: rtsp://host[:port]/path === */
int rtsp_parse_url(const char *url, char *host, int host_cap,
		   int *port, char *path, int path_cap)
{
	const char *p, *slash, *colon;
	int hlen;

	if (!url || strncmp(url, "rtsp://", 7) != 0)
		return -1;
	p = url + 7;
	slash = strchr(p, '/');
	colon = strchr(p, ':');
	if (colon && (!slash || colon < slash)) {
		hlen = (int)(colon - p);
		*port = atoi(colon + 1);
		if (*port <= 0 || *port > 65535)
			return -1;
	} else {
		hlen = slash ? (int)(slash - p) : (int)strlen(p);
		*port = 554;
	}
	if (hlen <= 0 || hlen >= host_cap)
		return -1;
	memcpy(host, p, hlen);
	host[hlen] = 0;
	if (slash) {
		if (strlen(slash + 1) >= (size_t)path_cap)
			return -1;
		snprintf(path, path_cap, "/%s", slash + 1);
	} else {
		path[0] = '/';
		path[1] = 0;
	}
	return 0;
}

/* === 连接 === */
int rtsp_connect(struct rtsp_conn *c, const char *host, int port,
		 const char *url, int timeout_s)
{
	struct sockaddr_in sa;
	struct hostent *he;
	int flags, rv;
	struct pollfd pfd;

	memset(c, 0, sizeof(*c));
	c->fd = -1;
	snprintf(c->url, sizeof(c->url), "%s", url);

	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons((uint16_t)port);
	sa.sin_addr.s_addr = inet_addr(host);
	if (sa.sin_addr.s_addr == INADDR_NONE) {
		he = gethostbyname(host);
		if (!he || he->h_addrtype != AF_INET)
			return -1;
		memcpy(&sa.sin_addr, he->h_addr_list[0], 4);
	}

	c->fd = socket(AF_INET, SOCK_STREAM, 0);
	if (c->fd < 0)
		return -1;

	/* 非阻塞连接 */
	flags = fcntl(c->fd, F_GETFL, 0);
	fcntl(c->fd, F_SETFL, flags | O_NONBLOCK);
	rv = connect(c->fd, (struct sockaddr *)&sa, sizeof(sa));
	if (rv < 0 && errno != EINPROGRESS) {
		close(c->fd);
		c->fd = -1;
		return -1;
	}
	if (rv < 0) {
		pfd.fd = c->fd;
		pfd.events = POLLOUT;
		rv = poll(&pfd, 1, timeout_s * 1000);
		if (rv <= 0) {
			close(c->fd);
			c->fd = -1;
			return -1;
		}
		{
			int err = 0;
			socklen_t el = sizeof(err);

			getsockopt(c->fd, SOL_SOCKET, SO_ERROR, &err, &el);
			if (err != 0) {
				close(c->fd);
				c->fd = -1;
				return -1;
			}
		}
	}
	fcntl(c->fd, F_SETFL, flags);		/* 恢复阻塞 */

	{
		int one = 1;
		int sz = 256 * 1024;	/* 吸收 4G 上行突发, 减少应用阻塞 */

		setsockopt(c->fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(c->fd, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
	}
	return 0;
}

/* 推流方向切换非阻塞: 采集线程 send 永不阻塞 (配 TX 队列),
 * 网络抖动不再卡住麦克风采集 */
void rtsp_set_nonblock(struct rtsp_conn *c)
{
	if (c->fd >= 0) {
		int flags = fcntl(c->fd, F_GETFL, 0);

		if (flags >= 0)
			fcntl(c->fd, F_SETFL, flags | O_NONBLOCK);
	}
}

/* === 读响应: 直到 \r\n\r\n (+可选 body) === */
static int read_resp(struct rtsp_conn *c, char *buf, size_t cap,
		     int timeout_ms)
{
	size_t off = 0;

	while (off < cap - 1) {
		char *end;
		struct pollfd pfd;
		int r;

		pfd.fd = c->fd;
		pfd.events = POLLIN;
		r = poll(&pfd, 1, timeout_ms);
		if (r <= 0)
			return -1;		/* 超时 */
		r = recv(c->fd, buf + off, cap - 1 - off, 0);
		if (r <= 0)
			return -1;		/* 关闭/错误 */
		off += (size_t)r;
		buf[off] = 0;

		end = strstr(buf, "\r\n\r\n");
		if (end) {
			int clen = 0;
			char *cl = strstr(buf, "Content-Length:");

			if (cl && cl < end)
				clen = atoi(cl + 15);
			if (off >= (size_t)((end + 4 - buf) + clen))
				return (int)off;	/* 头+体齐了 */
		}
	}
	return -1;
}

/* === 请求 === */
int rtsp_request(struct rtsp_conn *c, const char *method, const char *url,
		 const char *extra_headers, const char *body,
		 char *resp_buf, size_t resp_cap)
{
	char req[768];
	char sess_hdr[80];
	int n, code;

	/* Session 头: SETUP 建立会话 (请求不带), 其后 RECORD/PLAY/ 带上 */
	sess_hdr[0] = 0;
	if (c->session[0] &&
	    (strcmp(method, "RECORD") == 0 ||
	     strcmp(method, "PLAY") == 0 ||
	     strcmp(method, "TEARDOWN") == 0))
		snprintf(sess_hdr, sizeof(sess_hdr),
			 "Session: %s\r\n", c->session);

	c->cseq++;
	n = snprintf(req, sizeof(req),
		     "%s %s RTSP/1.0\r\n"
		     "CSeq: %d\r\n"
		     "User-Agent: HY-DG02\r\n"
		     "%s"
		     "%s"
		     "Content-Length: %d\r\n"
		     "\r\n"
		     "%s",
		     method, url, c->cseq,
		     extra_headers ? extra_headers : "",
		     sess_hdr,
		     body ? (int)strlen(body) : 0,
		     body ? body : "");
	if (n <= 0 || n >= (int)sizeof(req))
		return -1;
	if (send(c->fd, req, n, 0) != n)
		return -1;

	{
		char resp[1024];
		int rlen = read_resp(c, resp, sizeof(resp), 5000);

		if (rlen < 0)
			return -1;
		if (resp_buf && resp_cap) {
			size_t cp = resp_cap - 1 < (size_t)rlen ?
				    resp_cap - 1 : (size_t)rlen;

			memcpy(resp_buf, resp, cp);
			resp_buf[cp] = 0;
		}

		/* 状态行: RTSP/1.0 200 OK */
		if (strncmp(resp, "RTSP/", 5) != 0)
			return -1;
		code = atoi(resp + 8);
		if (code < 200 || code < 0)
			return -1;
		if (code >= 300)
			return -1;

		/* Session 头提取 (SETUP 响应) */
		{
			char *ses = strstr(resp, "Session:");

			if (ses && c->session[0] == 0) {
				char *eol = strstr(ses, "\r\n");
				char *v = ses + 8;
				int len;

				while (*v == ' ')
					v++;
				len = eol ? (int)(eol - v) : (int)strlen(v);
				if (len > 0 && len < (int)sizeof(c->session)) {
					char *semi = memchr(v, ';', len);

					if (semi)
						len = (int)(semi - v);
					memcpy(c->session, v, len);
					c->session[len] = 0;
				}
			}
		}
		return code;
	}
}


/* === interleaved RTP 读写 === */
int rtsp_read_rtp(struct rtsp_conn *c, uint8_t *rtp_buf, size_t cap,
		  int timeout_ms)
{
	struct pollfd pfd;
	uint8_t pre[4];
	int r, len;

	pfd.fd = c->fd;
	pfd.events = POLLIN;
	r = poll(&pfd, 1, timeout_ms);
	if (r <= 0)
		return 0;			/* 超时 */

	/* 读 4 字节前导: '$' channel len16 */
	{
		int got = 0;

		while (got < 4) {
			r = recv(c->fd, pre + got, 4 - got, 0);
			if (r <= 0)
				return -1;
			got += r;
		}
	}
	if (pre[0] != '$') {
		/* 非 interleaved: 可能是 RTSP keep-alive/通知 — 诊断打印 */
		printf("rtsp: non-interleaved data %02x %02x %02x %02x\n",
		       pre[0], pre[1], pre[2], pre[3]);
		return -1;
	}
	len = (pre[2] << 8) | pre[3];
	if (len <= 0 || (size_t)len > cap)
		return -1;

	{
		int got = 0;

		while (got < len) {
			r = recv(c->fd, rtp_buf + got, len - got, 0);
			if (r <= 0)
				return -1;
			got += r;
		}
	}
	return len;
}

int rtsp_write_rtp(struct rtsp_conn *c, const uint8_t *pkt, size_t len)
{
	uint8_t pre[4] = { '$', 0, (uint8_t)(len >> 8), (uint8_t)len };
	size_t total = 4 + len;
	uint8_t out[1600];			/* 单包 < MTU+RTP */

	if (len + 4 > sizeof(out))
		return -1;
	memcpy(out, pre, 4);
	memcpy(out + 4, pkt, len);
	if (send(c->fd, out, total, 0) != (int)total)
		return -1;
	return 0;
}

void rtsp_close(struct rtsp_conn *c)
{
	if (c->fd >= 0) {
		close(c->fd);
		c->fd = -1;
	}
	c->session[0] = 0;
}
