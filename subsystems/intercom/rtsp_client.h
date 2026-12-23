/*
 * rtsp_client.h - 极简 RTSP 客户端 (TCP interleaved, 对讲专用)
 *
 * 推流: OPTIONS → ANNOUNCE(SDP) → SETUP(interleaved) → RECORD → RTP 发送
 * 拉流: OPTIONS → DESCRIBE → SETUP(interleaved) → PLAY → RTP 接收
 * 体积最小化: 只解析状态行 + Session 头, 不做完整 SDP/头域栈
 */
#ifndef INTERCOM_RTSP_H
#define INTERCOM_RTSP_H

#include <stdint.h>
#include <stddef.h>

struct rtsp_conn {
	int fd;
	char session[64];	/* SETUP 返回的 Session 头值 */
	int cseq;
	char url[256];
};

/* 连接 (host:port), 超时秒. 0=成功 */
int rtsp_connect(struct rtsp_conn *c, const char *host, int port,
		 const char *url, int timeout_s);

/* 发送请求并等待响应状态码 (2xx=成功).
 * url: 本次请求的目标 (DESCRIBE 主 URL / SETUP track URL)
 * extra_headers: 可选附加头 (以 \r\n 结尾, 可 NULL)
 * resp_buf/resp_cap: 可选, 拷出完整响应 (DESCRIBE 的 SDP 用) */
int rtsp_request(struct rtsp_conn *c, const char *method, const char *url,
		 const char *extra_headers, const char *body,
		 char *resp_buf, size_t resp_cap);

/* 收 interleaved RTP: 阻塞最多 timeout_ms.
 * 返回包长 (写入 rtp_buf), 0=超时, -1=错误/连接关闭 */
int rtsp_read_rtp(struct rtsp_conn *c, uint8_t *rtp_buf, size_t cap,
		  int timeout_ms);

/* 发送 interleaved RTP (channel 0) */
int rtsp_write_rtp(struct rtsp_conn *c, const uint8_t *pkt, size_t len);
void rtsp_set_nonblock(struct rtsp_conn *c);

void rtsp_close(struct rtsp_conn *c);

/* 从 URL 提取 host/port/路径. 返回 0 成功 */
int rtsp_parse_url(const char *url, char *host, int host_cap,
		   int *port, char *path, int path_cap);

#endif /* INTERCOM_RTSP_H */
