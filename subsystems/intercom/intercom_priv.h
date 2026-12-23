/*
 * intercom_priv.h - 对讲内部共享 (core 控制面 / media 媒体面)
 */
#ifndef INTERCOM_PRIV_H
#define INTERCOM_PRIV_H

#include <stdint.h>
#include <stddef.h>
#include <pthread.h>
#include <subsystems/voice_seq.h>
#include "rtsp_client.h"
#include <opus.h>

/* 媒体/时序参数 */
#define IC_OPUS_RATE		48000	/* opus 内部时钟恒 48k */
#define IC_OPUS_CH		1
#define IC_FRAME		960	/* 20ms @48k */
#define TXQ_CAP			150	/* TX 队列深度 ~3s @20ms */
#define IC_BITRATE		16000	/* 8-32k 联调可调 */
#define IC_MAX_DECODE		5760	/* 120ms @48k 解码上限 */
#define IC_CAP_PERIOD		1024	/* 与播放一致 (gdma 约束) */
#define IC_CAP_PERIOD_CNT	4
#define IC_NET_POLL_MS		100	/* 拉流循环 poll 粒度 */
#define IC_READ_TIMEOUT_MS	100
#define IC_RX_BREAK_MS		10000	/* 断流判定 (媒体链路, 非静音) */
#define IC_EST_TIMEOUT_MS	30000	/* 6.9.9: 建立超时 */
#define IC_SESSION_MS		600000	/* 6.9.9: 单次 600s 硬上限 */
#define IC_RELEASE_MS		10000	/* 结束/释放 10s 上限 */
#define IC_DEDUP_KEEP_MS	900000	/* 终态去重记录保留 */

/* 0x87 状态 (与 intercom.h 一致; media 面使用) */
#define IC_ST_RECVED		0x01
#define IC_ST_ESTABLISHED	0x02
#define IC_ST_REJECT		0x03
#define IC_ST_BROKEN		0x04
#define IC_ST_END		0x05
#define IC_ST_TIMEOUT		0x06

/* 4F 原因码 */
#define IC_RSN_NONE		0x00
#define IC_RSN_LINK_LOST	0x0A
#define IC_RSN_MEDIA_CONN	0x08

/* 会话状态 (全局唯一) */
struct ic_session {
	volatile int active;
	uint32_t session_id;
	uint64_t req_seq;		/* 开始序列号 */
	uint64_t end_seq;		/* 结束请求序列号 */
	uint64_t expire_ms;		/* Tag 55 */

	char push_url[256];		/* Tag 52 (上行 ANNOUNCE) */
	char pull_url[256];		/* Tag 53 (下行 PLAY) */

	int paused_broadcast;		/* 抢占: 内部暂停 (不上报) */
	struct seq_breakpoint bp;

	volatile int est_ok;
	volatile int threads_run;
	volatile uint8_t finish_state;
	volatile uint8_t finish_reason;
	volatile int net_done, cap_done;
	volatile int reported_est;
	volatile int finishing;
	volatile int mqtt_down;
	pthread_t net_th, cap_th;
	int cap_started;
	uint64_t t0_ms;
	uint64_t est_deadline_ms;
	uint64_t session_deadline_ms;
	uint64_t fin_start_ms;
	uint64_t last_rx_ms;
	uint64_t start_ms;
	volatile int got_first_rx;
	volatile uint64_t last_play_ms;	/* AEC 抑制: 最近下行播放时刻 */
	volatile int aes_cnt;		/* AES 触发: 连续过阈帧计数 */

	/* 推流 (采集线程私有) */
	struct rtsp_conn push_c;
	OpusEncoder *enc;
	uint16_t rtp_seq;
	uint32_t rtp_ts;

	/* 拉流 (网络线程私有) */
	struct rtsp_conn pull_c;
	OpusDecoder *dec;
};

extern struct ic_session S;

void *net_thread_fn(void *arg);
void *cap_thread_fn(void *arg);

#endif /* INTERCOM_PRIV_H */
