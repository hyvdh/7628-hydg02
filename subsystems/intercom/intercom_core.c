/*
 * intercom_core.c - 语音对讲 (V3.1.6 6.9 + A.9 2026-12-08)
 *
 * 媒体 (A.9 首版): Tag51=01 RTSP; Tag52 上行 ANNOUNCE 发布麦克风;
 * Tag53 下行 PLAY 拉取浏览器音频; 两路 RTP over TCP interleaved;
 * URL (含 token 查询参数) 原样使用; opus 48k/mono。
 *
 * 协议要点: 87 每条必带 Tag 4F; 暂停/恢复设备内部处理 (不报 07/08);
 * Tag 55 首次接受校验; 30s 建立超时; 600s 硬上限; 10s 断流→04/0A;
 * 10s 释放; 06 重复控制幂等反馈; 结束目标不匹配 0B+1B。
 * 线程模型: 网络 (拉流+解码+播放+看门狗), 采集 (mic+编码+推流)。
 */
#include <subsystems/intercom.h>
#include <subsystems/voice_seq.h>
#include <subsystems/audio.h>
#include <subsystems/clk_sync.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <pal/sysio.h>
#include <sal/initcall.h>

#include "intercom_priv.h"

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <sys/socket.h>

struct ic_session S;

/* 已结束会话的去重记录 (同 seq 重发幂等回终态) */
static struct {
	int valid;
	uint64_t start_seq;		/* 对应开始序列号 */
	uint64_t end_seq;
	uint32_t session_id;
	uint8_t finish_state;
	uint8_t finish_reason;
	uint64_t keep_until_ms;		/* 墙钟 */
} dedup;

/* === 0x87: 每条必带 Tag 4F (6.9.6) === */
static void report_0x87(uint8_t state, uint8_t rc, uint8_t reason,
			const uint8_t *extra, int extra_len)
{
	uint8_t msg[160];
	char topic[64];
	int off = 0;
	uint64_t seq;

	/* 序列号关联 (6.9.6): 01/02/03(开始拒绝) 与主动 04/06 带开始
	 * 序列号; 响应结束的 05/03(结束拒绝) 带结束请求序列号 */
	if (state == IC_ST_END ||
	    (state == IC_ST_REJECT && S.finishing && S.end_seq))
		seq = S.end_seq;
	else
		seq = S.req_seq;

	msg[off++] = 0x87;
	be64_put(msg + off, seq); off += 8;
	be32_put(msg + off, S.session_id); off += 4;
	msg[off++] = state;
	msg[off++] = rc;
	/* 参数区: 4F(3B) + 可选 1B(6B) */
	be16_put(msg + off, 3 + (extra ? extra_len : 0)); off += 2;
	msg[off++] = IC_TAG_REASON;
	msg[off++] = 0x01;
	msg[off++] = reason;
	if (extra && extra_len > 0 && off + extra_len < (int)sizeof(msg)) {
		memcpy(msg + off, extra, extra_len);
		off += extra_len;
	}
	if (S.mqtt_down)
		return;
	snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s", online_get_cid());
	mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
	mqtt_flush_tx(online_mqtt());
}

static void report_current_phase(void)
{
	/* 同 seq 重发的幂等反馈: 当前阶段或终态 */
	if (S.active)
		report_0x87(S.est_ok ? IC_ST_ESTABLISHED : IC_ST_RECVED,
			    PROTO_RC_OK, IC_RSN_NONE, NULL, 0);
}

/* 06 开始参数不完整: 可解析固定头 → 87/03+01+7F (不伪造会话) */
void intercom_handle_start_bad(uint64_t seq, uint32_t session_id)
{
	S.req_seq = seq;
	S.session_id = session_id;
	S.finishing = 0;
	report_0x87(IC_ST_REJECT, PROTO_RC_PARAM, IC_RSN_OTHER, NULL, 0);
}

/* === 开始 (V3.1.6+A.9: TLV 51/52/53/55) === */
void intercom_handle_start(uint64_t seq, uint32_t session_id,
			   const char *push_url, const char *pull_url,
			   uint64_t expire_ms)
{
	/* 同 seq 同 ID: 幂等反馈当前阶段 (6.9.9 #1) */
	if (S.active && seq == S.req_seq && session_id == S.session_id) {
		report_current_phase();
		return;
	}
	/* 已结束会话的迟到重发 → 终态 */
	if (dedup.valid && seq == dedup.start_seq &&
	    session_id == dedup.session_id) {
		S.req_seq = dedup.start_seq;
		S.session_id = dedup.session_id;
		S.end_seq = dedup.end_seq;
		S.finishing = 1;
		report_0x87(dedup.finish_state, PROTO_RC_OK,
			    dedup.finish_reason, NULL, 0);
		S.finishing = 0;
		return;
	}
	/* 会话占用 (6.9.2): 忙 + 4F=01 + 1B 当前会话 */
	if (S.active) {
		uint8_t extra[9];
		struct tlv_writer w;

		tlv_writer_init(&w, extra + 3, sizeof(extra) - 3);
		be32_put(extra, S.session_id);	/* 87 头回显被拒 ID */
		/* TLV 1B: 实际占用会话 */
		{
			uint8_t v[4];

			be32_put(v, S.session_id);
			/* 1B 在参数区: extra 前 3B 是 4F, 后接 1B TLV */
		}
		{
			/* 组合参数区: 4F + 1B — 直接手工拼 */
			uint8_t msg_extra[12];
			struct tlv_writer w2;
			uint8_t full[128];

			tlv_writer_init(&w2, msg_extra, sizeof(msg_extra));
			tlv_add_u8(&w2, IC_TAG_REASON, IC_RSN_BUSY);
			{
				uint8_t v[4];

				be32_put(v, S.session_id);
				tlv_add(&w2, IC_TAG_CUR_SESSION, v, 4);
			}
			/* 手工组 0x87 (report_0x87 不支持双 TLV — 内联) */
			{
				uint8_t m[96];
				char topic[64];
				int off = 0;

				m[off++] = 0x87;
				be64_put(m + off, seq); off += 8;
				be32_put(m + off, session_id); off += 4;
				m[off++] = IC_ST_REJECT;
				m[off++] = PROTO_RC_BUSY;
				be16_put(m + off, w2.len); off += 2;
				memcpy(m + off, msg_extra, w2.len);
				off += w2.len;
				snprintf(topic, sizeof(topic),
					 "raw/v1/resp/msg/%s",
					 online_get_cid());
				mqtt_publish(online_mqtt(), topic, m, off,
					     1, 0);
				mqtt_flush_tx(online_mqtt());
			}
			(void)full;
		}
		return;
	}

	/* Tag 55: 首次接受校验 (6.9.9) — 过期 0D / 时钟不可信 0E */
	if (!clk_time_valid()) {
		S.req_seq = seq;
		S.session_id = session_id;
		report_0x87(IC_ST_REJECT, PROTO_RC_OTHER,
			    IC_RSN_NO_TRUSTED_CLK, NULL, 0);
		proto_send_time_req();		/* 自愈: 触发校时 */
		return;
	}
	{
		uint64_t now = clk_wall_ms();

		if (expire_ms == 0 || now >= expire_ms) {
			S.req_seq = seq;
			S.session_id = session_id;
			report_0x87(IC_ST_REJECT, PROTO_RC_TIMEOUT,
				    IC_RSN_EXPIRED, NULL, 0);
			return;
		}
	}

	/* 接受: 建立会话 */
	memset(&S, 0, sizeof(S));
	S.session_id = session_id;
	S.req_seq = seq;
	S.expire_ms = expire_ms;
	snprintf(S.push_url, sizeof(S.push_url), "%s", push_url);
	snprintf(S.pull_url, sizeof(S.pull_url), "%s", pull_url);
	S.push_c.fd = -1;
	S.pull_c.fd = -1;
	printf("intercom: start sid=%u push=%s pull=%s\n",
	       session_id, push_url, pull_url);

	/* T0: 首次接受 → 30s 建立窗 + 600s 会话上限 (单调时钟) */
	S.t0_ms = sys_ms();
	S.est_deadline_ms = S.t0_ms + IC_EST_TIMEOUT_MS;
	S.session_deadline_ms = S.t0_ms + IC_SESSION_MS;

	/* 抢占: 内部暂停播报 (不上报 07, Tag 31 停用) */
	S.paused_broadcast = (voice_seq_pause(&S.bp) == 0);

	/* 0x87/01 + 4F=00 */
	report_0x87(IC_ST_RECVED, PROTO_RC_OK, IC_RSN_NONE, NULL, 0);

	S.active = 1;
	S.threads_run = 1;
	if (pthread_create(&S.net_th, NULL, net_thread_fn, NULL) != 0) {
		printf("intercom: net thread create failed\n");
		S.active = 0;
		S.threads_run = 0;
		S.finishing = 1;
		report_0x87(IC_ST_REJECT, PROTO_RC_OTHER, IC_RSN_OTHER,
			    NULL, 0);
		S.finishing = 0;
		if (S.paused_broadcast)
			voice_seq_resume(0, &S.bp, NULL);
	}
}

/* === 结束 (6.9.5/6.9.9): 只结束对应会话 === */
void intercom_handle_stop(uint64_t seq, uint32_t session_id)
{
	/* 同结束 seq 重发 → 幂等 05 */
	if (dedup.valid && seq == dedup.end_seq &&
	    session_id == dedup.session_id && !S.active) {
		S.req_seq = dedup.start_seq;
		S.end_seq = dedup.end_seq;
		S.session_id = dedup.session_id;
		S.finishing = 1;
		report_0x87(IC_ST_END, PROTO_RC_OK, IC_RSN_NONE, NULL, 0);
		S.finishing = 0;
		return;
	}

	if (!S.active) {
		/* 无会话: 87/05 幂等确认无该会话 (6.9.9 #2) */
		S.req_seq = seq;
		S.end_seq = seq;
		S.session_id = session_id;
		S.finishing = 1;
		report_0x87(IC_ST_END, PROTO_RC_OK, IC_RSN_NONE, NULL, 0);
		S.finishing = 0;
		return;
	}

	if (session_id == S.session_id) {
		/* 匹配: 结束当前会话 (10s 释放) */
		S.end_seq = seq;
		S.finishing = 1;
		if (!S.finish_state)
			S.finish_state = IC_ST_END;
		if (!S.finish_reason)
			S.finish_reason = IC_RSN_NONE;
		printf("intercom: stop sid=%u\n", session_id);
		return;
	}

	/* 目标不匹配 (0B): 不动当前会话, 87 头回显目标 ID + 1B 当前 */
	{
		uint8_t msg_extra[12];
		struct tlv_writer w2;
		uint8_t m[96];
		char topic[64];
		int off = 0;

		tlv_writer_init(&w2, msg_extra, sizeof(msg_extra));
		tlv_add_u8(&w2, IC_TAG_REASON, IC_RSN_TARGET_MISMATCH);
		{
			uint8_t v[4];

			be32_put(v, S.session_id);
			tlv_add(&w2, IC_TAG_CUR_SESSION, v, 4);
		}
		m[off++] = 0x87;
		be64_put(m + off, seq); off += 8;
		be32_put(m + off, session_id); off += 4;
		m[off++] = IC_ST_REJECT;
		m[off++] = PROTO_RC_BUSY;
		be16_put(m + off, w2.len); off += 2;
		memcpy(m + off, msg_extra, w2.len); off += w2.len;
		snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s",
			 online_get_cid());
		mqtt_publish(online_mqtt(), topic, m, off, 1, 0);
		mqtt_flush_tx(online_mqtt());
	}
}

/* === 0x09 查询 (6.9.4): 4E + 1B + 4F === */
void intercom_handle_query(uint64_t seq)
{
	uint8_t tlv[24];
	struct tlv_writer w;
	uint8_t state4e = IC_QS_IDLE;
	uint8_t reason = IC_RSN_NONE;
	uint32_t cur = 0;

	if (S.active) {
		cur = S.session_id;
		if (S.finishing) {
			state4e = IC_QS_RELEASING;
			reason = IC_RSN_INIT;
		} else if (S.est_ok) {
			state4e = IC_QS_TALKING;
			reason = IC_RSN_BUSY;	/* 新申请不能进入 */
		} else {
			state4e = IC_QS_BUILDING;
			reason = IC_RSN_INIT;
		}
	}

	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add_u8(&w, IC_TAG_STATE, state4e);
	{
		uint8_t v[4];

		be32_put(v, cur);
		tlv_add(&w, IC_TAG_CUR_SESSION, v, 4);
	}
	tlv_add_u8(&w, IC_TAG_REASON, reason);
	proto_send_ack(seq, 0x09, 0x01, PROTO_RC_OK, tlv, w.len);
}

/* === MQTT 掉线: 静默收尾 + 自动恢复播报 (6.9.9 #7) === */
void intercom_on_mqtt_offline(void)
{
	if (!S.active || S.finishing)
		return;
	S.mqtt_down = 1;
	if (!S.finish_state) {
		S.finish_state = IC_ST_BROKEN;	/* 本地退出 */
		S.finish_reason = IC_RSN_LINK_LOST;
	}
	printf("intercom: mqtt offline, teardown silently\n");
}

uint8_t intercom_active(void)
{
	return S.active ? 1 : 0;
}

/* === 主线程 pump: 建立超时 / 600s / 收尾 (10s 释放) === */
static void intercom_pump(void)
{
	if (!S.active)
		return;

	if (S.est_ok && !S.reported_est) {
		S.reported_est = 1;
		report_0x87(IC_ST_ESTABLISHED, PROTO_RC_OK, IC_RSN_NONE,
			    NULL, 0);
	}

	/* 30s 建立超时 (6.9.9 #3): 取消建链 + 06/09 */
	if (!S.est_ok && !S.finish_state &&
	    sys_ms() > S.est_deadline_ms) {
		printf("intercom: establish timeout 30s\n");
		S.finish_state = IC_ST_TIMEOUT;
		S.finish_reason = IC_RSN_EST_TIMEOUT;
	}

	/* 600s 硬上限 (6.9.9): 不等 MQTT, 到期立即退出 (06/0C) */
	if (!S.finish_state && sys_ms() >= S.session_deadline_ms) {
		printf("intercom: session 600s expired\n");
		S.finish_state = IC_ST_TIMEOUT;
		S.finish_reason = IC_RSN_TIMEUP;
	}

	if (!S.finish_state)
		return;

	/* 收尾: 通知线程退出 */
	if (!S.finishing) {
		S.finishing = 1;
		S.threads_run = 0;
		S.fin_start_ms = sys_ms();
	}
	{
		int net_ok = S.net_done || !S.est_ok;
		int cap_ok = S.cap_done || !S.cap_started;

		if (!net_ok || !cap_ok) {
			if (S.pull_c.fd >= 0)
				shutdown(S.pull_c.fd, SHUT_RDWR);
			if (S.push_c.fd >= 0)
				shutdown(S.push_c.fd, SHUT_RDWR);
			/* 10s 释放上限 (6.9.9 #4) */
			if (sys_ms() - S.fin_start_ms < IC_RELEASE_MS)
				return;
			printf("intercom: release timeout, force\n");
		}
	}

	/* 媒体清理 */
	if (S.pull_c.fd >= 0) {
		rtsp_request(&S.pull_c, "TEARDOWN", S.pull_url, NULL, NULL,
			     NULL, 0);
		rtsp_close(&S.pull_c);
	}
	if (S.push_c.fd >= 0) {
		rtsp_request(&S.push_c, "TEARDOWN", S.push_url, NULL, NULL,
			     NULL, 0);
		rtsp_close(&S.push_c);
	}
	if (S.dec) {
		opus_decoder_destroy(S.dec);
		S.dec = NULL;
	}
	audio_intercom_done();

	/* 终态上报 (掉线静默) */
	if (!S.mqtt_down)
		report_0x87(S.finish_state, PROTO_RC_OK, S.finish_reason,
			    NULL, 0);

	/* 恢复播报 (6.9: 内部处理, 不上报 08; 无暂停内容不新开) */
	if (S.paused_broadcast)
		voice_seq_resume(0, &S.bp, NULL);

	/* 去重记录 (≥600s): 同 seq 重发幂等回终态 */
	dedup.valid = 1;
	dedup.start_seq = S.req_seq;
	dedup.end_seq = S.end_seq;
	dedup.session_id = S.session_id;
	dedup.finish_state = S.finish_state;
	dedup.finish_reason = S.finish_reason;
	dedup.keep_until_ms = clk_wall_ms() + IC_DEDUP_KEEP_MS;

	S.active = 0;
	S.mqtt_down = 0;
	printf("intercom: session done (state=%02x rsn=%02x)\n",
	       S.finish_state, S.finish_reason);
}

static int intercom_sysinit(void)
{
	memset(&S, 0, sizeof(S));
	memset(&dedup, 0, sizeof(dedup));
	S.push_c.fd = -1;
	S.pull_c.fd = -1;
	return 0;
}
initcall_core(intercom_sysinit);
pumpcall(intercom_pump);
