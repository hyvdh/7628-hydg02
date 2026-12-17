/*
 * app/proto.c - 协议报文分发 (协议 V3.0)
 *
 * 从 online.c 的 MQTT 回调接收下行报文, 按协议 ID 分发。
 * 当前实现: 0x01 注册回复 (提取 CID) + 0x04 下载指令 (转发 OTA)
 *           + 0x02 功能码 0x05 (固件版本查询 / OTA 激活, 6.5)
 * 后续: 0x02 其余功能码 (LED/语音/触发/485 等)
 */
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <common/tlv.h>
#include <common/msg_crypto.h>
#include <subsystems/clk_sync.h>
#include <subsystems/trigger.h>
#include <subsystems/audio.h>
#include <subsystems/n32_led.h>
#include <subsystems/timer.h>
#include <subsystems/rs485.h>
#include <subsystems/solar.h>
#include <subsystems/net_info.h>
#include <subsystems/status.h>
#include <subsystems/console.h>
#include <subsystems/intercom.h>
#include <subsystems/wg.h>
#include <subsystems/collect.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <string.h>

/* === Topic 构建 === */

static void topic_resp_msg(char *buf, int cap)
{
	snprintf(buf, cap, "raw/v1/resp/msg/%s", online_get_cid());
}

static void topic_resp_upgrade(char *buf, int cap)
{
	snprintf(buf, cap, "raw/v1/resp/upgrade/%s", online_get_cid());
}

/* === 发送接口 === */

int proto_send_progress(uint64_t seq, uint8_t file_type,
			uint8_t phase, uint8_t progress, uint8_t rc,
			const uint8_t *tlv, int tlv_len)
{
	uint8_t msg[64];
	char topic[64];
	int off = 0;

	msg[off++] = PROTO_ID_PROGRESS;
	be64_put(msg + off, seq); off += 8;
	msg[off++] = file_type;
	msg[off++] = phase;
	msg[off++] = progress;
	msg[off++] = rc;

	/* 可选 TLV 参数区 (如升级完成上报 Tag 0x0F 实际版本号) */
	if (tlv_len > 0 && tlv && off + tlv_len <= (int)sizeof(msg)) {
		memcpy(msg + off, tlv, tlv_len);
		off += tlv_len;
	}

	topic_resp_upgrade(topic, sizeof(topic));
	{
		int r = mqtt_publish(online_mqtt(), topic, msg, off, 0, 0);

		/* 实时冲刷: 0x84 常在阻塞操作(下载/校验/安装)期间
		 * 产生, 那时主循环卡住、正常 pump 不跑 — 立即把队
		 * 列写出, 平台才能看到实时进度 */
		mqtt_flush_tx(online_mqtt());
		return r;
	}
}

/* 修订5 6.4: 设备主动校时请求 (0x82, 功能码0x04/操作0x01, 结果码00占位)
 * 平台回复 0x02 带 Tag 0x16 → clk_apply_platform_time, 设备不再应答 */
int proto_send_time_req(void)
{
	uint8_t msg[16];
	char topic[64];
	int off = 0;
	uint64_t seq = sys_seq();

	msg[off++] = PROTO_ID_ACK;		/* 0x82 */
	be64_put(msg + off, seq); off += 8;
	msg[off++] = 0x04;			/* 功能码: 定位与校时 */
	msg[off++] = 0x01;			/* 操作码: 查询 */
	msg[off++] = 0x00;			/* 结果码: 00 占位 */
	msg[off++] = 0x00;			/* 参数长度 2B: 空 */
	msg[off++] = 0x00;

	topic_resp_msg(topic, sizeof(topic));
	printf("proto: timetimereqsent\n");
	return mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
}

/* 上行序列号 (2.2/3.3): 统一走 sys_seq (挂钟毫秒+严格递增) */
uint64_t proto_next_upseq(void)
{
	return sys_seq();
}

int proto_send_ack(uint64_t seq, uint8_t func, uint8_t op,
		   uint8_t rc, const uint8_t *tlv, int tlv_len)
{
	uint8_t msg[280];
	char topic[64];
	int off = 0;

	if (tlv_len > 255)
		return -1;

	msg[off++] = PROTO_ID_ACK;
	be64_put(msg + off, seq); off += 8;
	msg[off++] = func;
	msg[off++] = op;
	msg[off++] = rc;
	be16_put(msg + off, tlv_len); off += 2;
	if (tlv_len) {
		memcpy(msg + off, tlv, tlv_len);
		off += tlv_len;
	}

	topic_resp_msg(topic, sizeof(topic));
	return mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
}

/* 6.9: 0x87 对讲状态上报 (QoS1, 按序列号+会话ID去重由平台负责) */
int proto_send_0x87(uint64_t seq, uint32_t session_id, uint8_t state,
		    uint8_t rc, const uint8_t *tlv, int tlv_len)
{
	uint8_t msg[128];
	char topic[64];
	int off = 0;

	if (tlv_len > 100)
		return -1;

	msg[off++] = PROTO_ID_INTERCOM_STAT;
	be64_put(msg + off, seq); off += 8;
	be32_put(msg + off, session_id); off += 4;
	msg[off++] = state;
	msg[off++] = rc;
	be16_put(msg + off, tlv_len); off += 2;
	if (tlv_len) {
		memcpy(msg + off, tlv, tlv_len);
		off += tlv_len;
	}

	topic_resp_msg(topic, sizeof(topic));
	return mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
}

/* === 下行解析 === */

/* 0x01 注册回复 (4.3) */
static void handle_reg_reply(const uint8_t *p, int len)
{
	uint64_t seq;
	uint8_t code;
	char cid[32];
	int cid_len;

	if (len < 11)
		return;

	seq = be64_get(p + 1);
	code = p[9];
	if (code != 0x00) {
		printf("proto: registerfailed code=%02x\n", code);
		/* 4.3: 拒绝 → 退让 (300s/600s 阶梯) 重走完整流程 */
		online_register_rejected();
		return;
	}

	cid_len = p[10];
	if (cid_len > 30 || 11 + cid_len > len)
		return;
	memcpy(cid, p + 11, cid_len);
	cid[cid_len] = '\0';
	(void)seq;

	online_registered(cid);
}

/* 0x04 文件下载指令 (8.1) */
static void handle_download(const uint8_t *p, int len)
{
	uint64_t seq;
	uint8_t file_type;
	uint16_t param_len;
	const uint8_t *tlv;

	if (len < 12)
		return;

	seq = be64_get(p + 1);
	file_type = p[9];
	param_len = be16_get(p + 10);
	if (12 + param_len > len)
		return;
	tlv = p + 12;

	{
		const uint8_t *url;
		uint16_t url_len;
		const uint8_t *sm3;
		const uint8_t *sig;
		const uint8_t *ver;
		uint16_t ver_len;
		char url_s[256], ver_s[32];

		if (tlv_find(tlv, param_len, 0x10, &url, &url_len) != 0) {
			printf("proto: 0x04 missing URL\n");
			return;
		}
		if (url_len >= sizeof(url_s))
			return;
		memcpy(url_s, url, url_len);
		url_s[url_len] = '\0';

		sm3 = NULL;
		url_len = 0;
		tlv_find(tlv, param_len, 0x11, &sm3, &url_len);	/* SM3 32B */
		if (sm3 && url_len != 32)
			sm3 = NULL;			/* 长度异常按缺失处理 */
		sig = NULL;
		url_len = 0;
		tlv_find(tlv, param_len, 0x24, &sig, &url_len);	/* SM2 64B */
		if (sig && url_len != 64)
			sig = NULL;
		ver = NULL;
		ver_len = 0;
		if (tlv_find_subtype(tlv, param_len, 0x0F, 0x01,
				     &ver, &ver_len) == 0 && ver_len < 30) {
			memcpy(ver_s, ver, ver_len);
			ver_s[ver_len] = '\0';
		} else {
			ver_s[0] = '\0';
		}

		printf("proto: 0x04 download type=%02x ver=%s\n",
		       file_type, ver_s);
		printf("  URL: %s\n", url_s);
		if (sm3)
			printf("  SM3: yes\n");
		if (sig)
			printf("  SM2: yes\n");

		/* 语音走音频槽位通道 (V3.1.6 6.2.1: 必带 Tag 0x66), 固件走 OTA */
		if (file_type == PROTO_FILE_MP3) {
			const uint8_t *sv;
			uint16_t sl;
			int slot = -1;

			if (tlv_find(tlv, param_len, 0x66, &sv, &sl) == 0 &&
			    sl == 1)
				slot = sv[0];
			audio_handle_download(seq, url_s, sm3, slot);
			return;
		}
		/* 算法包 (0x02 人车 / 0x03 烟火): 视频处理器未接入,
		 * 拒绝执行 (结果码 0x02 功能不支持), 不入固件安装路径 */
		if (file_type == PROTO_FILE_ALGO_HUMAN ||
		    file_type == PROTO_FILE_ALGO_FIRE) {
			printf("proto: algopkgupgradenot yetunsupported (type=%02x)\n",
			       file_type);
			proto_send_progress(seq, file_type,
					    PROTO_PHASE_FAIL, 0,
					    PROTO_RC_UNSUP, NULL, 0);
			return;
		}

		/* 转发到 OTA 模块 */
		extern int ota_start(uint64_t seq, uint8_t file_type,
				     const char *url, const char *ver,
				     const uint8_t *sm3, const uint8_t *sig);
		if (ota_start(seq, file_type, url_s, ver_s, sm3, sig) != 0)
			printf("proto: OTA rejected (busyorparamerror)\n");
	}
}

/* 0x02 通用指令 (2.3) */
static void handle_cmd(const uint8_t *p, int len)
{
	uint64_t seq;
	uint8_t func, op;
	uint16_t param_len;

	if (len < 13)
		return;

	seq = be64_get(p + 1);
	func = p[9];
	op = p[10];
	param_len = be16_get(p + 11);

	printf("proto: cmd func=%02x op=%02x len=%u\n",
	       func, op, param_len);

	if (13 + (int)param_len > len) {
		printf("proto: 0x02 param_len out of range\n");
		return;
	}

	(void)seq;

	/* 各功能码路由到业务子系统 */
	switch (func) {
	case 0x01:
		trigger_handle_cmd(seq, op, p + 13, param_len);
		break;
	case 0x02:
		audio_handle_cmd(seq, op, p + 13, param_len);
		break;
	case 0x03:
		led_handle_cmd(seq, op, p + 13, param_len);
		break;
	case 0x04: {
		if (op == 0x01) {
			const uint8_t *tlv = p + 13;
			const uint8_t *tv;
			uint16_t tv_len;

			/* 修订5 6.4: 带 Tag 0x16 = 平台校时回复 (不回 0x82)
			 * 完整回复 = 16 08 <8B> 共 10 字节 (历史 >=11 恒假,
			 * 平台校时从未被应用 — 2026-12-08 修复) */
			if (param_len >= 10 &&
			    tlv_find(tlv, param_len, 0x16, &tv, &tv_len) == 0 &&
			    tv_len == 8) {
				uint64_t plat_ms = 0;
				int i;

				for (i = 0; i < 8; i++)
					plat_ms = (plat_ms << 8) | tv[i];
				clk_apply_platform_time(plat_ms);
				return;		/* 校时回复: 不再应答 */
			}

			/* 空参数 = 时间查询: 应答设备当前墙钟时间
			 * (sys_ms 是开机毫秒, 会被平台当成 1970 纪元) */
			{
				uint8_t tlv_buf[32];
				struct tlv_writer w;
				uint8_t vb[8];
				uint64_t now = clk_wall_ms();

				for (int i = 0; i < 8; i++)
					vb[i] = (uint8_t)(now >> (56 - i * 8));
				tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
				tlv_add(&w, 0x16, vb, 8);
				proto_send_ack(seq, 0x04, 0x01, PROTO_RC_OK,
					       tlv_buf, w.len);
			}
		}
		break;
	}
	case 0x05:
		if (op == 0x03) {
			const uint8_t *tlv = p + 13;
			const uint8_t *ver;
			uint16_t ver_len;
			char ver_s[32];
			int ret;

			if (13 + (int)param_len > len ||
			    tlv_find_subtype(tlv, param_len, 0x0F, 0x01,
					     &ver, &ver_len) != 0 ||
			    ver_len >= sizeof(ver_s)) {
				printf("proto: activatecommandparamerror\n");
				proto_send_ack(seq, 0x05, 0x03,
					       PROTO_RC_PARAM, NULL, 0);
				break;
			}
			memcpy(ver_s, ver, ver_len);
			ver_s[ver_len] = '\0';
			printf("proto: OTA activatecommand ver=%s\n", ver_s);

			extern int ota_activate(const char *version);

			ret = ota_activate(ver_s);
			proto_send_ack(seq, 0x05, 0x03,
				       ret == 0 ? PROTO_RC_OK
						: PROTO_RC_PARAM,
				       NULL, 0);
		} else if (op == 0x01) {
			const char *fw = conf_get("fw_version", "0.0.0");
			uint8_t tlv_buf[64];
			uint8_t vbuf[40];
			struct tlv_writer w;
			int fw_len = strlen(fw);

			if (fw_len > (int)sizeof(vbuf) - 1)
				fw_len = sizeof(vbuf) - 1;
			vbuf[0] = 0x01;
			memcpy(vbuf + 1, fw, fw_len);
			tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
			tlv_add(&w, 0x0F, vbuf, fw_len + 1);
			proto_send_ack(seq, 0x05, 0x01, PROTO_RC_OK,
				       tlv_buf, w.len);
		}
		break;

	case 0x07:
		timer_handle_cmd(seq, op, p + 13, param_len);
		break;
	case 0x08:
		rs485_handle_cmd(seq, op, p + 13, param_len);
		break;

	case 0x09:	/* 6.9.4: 对讲可用性查询 (4E/1B/4F) */
		if (op == 0x01)
			intercom_handle_query(seq);
		else
			proto_send_ack(seq, func, op, PROTO_RC_UNSUP,
				       NULL, 0);
		break;
	case 0x0A:	/* 人车事件参数: 摄像头未接入, 暂不支持 */
	case 0x0B:	/* 火情事件参数 */
	case 0x11:	/* 断网缓存补传参数: 事件链未实现 */
		proto_send_ack(seq, func, op, PROTO_RC_UNSUP, NULL, 0);
		break;

	case 0x12:
		/* 业务确认 (3.3.1): 通知类不回 0x82; Tag 37 被确认序列号
		 * → 清除太阳能告警等待 (其他待确认链路随事件链扩展) */
		{
			const uint8_t *v;
			uint16_t vl;

			if (tlv_find(p + 13, param_len, 0x37, &v, &vl) == 0 &&
			    vl == 8)
				solar_on_ack(be64_get(v));
		}
		break;

	case 0x14:
		collect_handle_cmd(seq, op, p + 13, param_len);
		break;

	case 0x13:	/* V3.1.6 6.15 WireGuard 临时内网访问 */
		wg_handle_cmd(seq, op, p + 13, param_len);
		break;

	case 0x0C:
		net_info_handle_0x0C(seq, op, p + 13, param_len);
		break;
	case 0x0D:
		net_info_handle_0x0D(seq, op, p + 13, param_len);
		break;
	case 0x0E:
		solar_handle_cmd(seq, op, p + 13, param_len);
		break;

	case 0x10:
		if (op == 0x01) {
			uint8_t tlv_buf[32];
			struct tlv_writer w;
			uint8_t caps[16];

			memset(caps, 0, sizeof(caps));
			/* 如实位图: 支持才置位 (bit0=功能0x01, 类推)
			 * 0x01 播报 0x02 MP3 0x03 LED 0x04 校时 → 0x0F
			 * 0x05 固件OTA 0x07 时间段       → 0x50
			 * 0x08 RS485 0x0C 4G 0x0D 路由 0x0E 太阳能
			 * 0x10 设备状态                  → 0x91 */
			caps[0] = 0x5F;	/* 0x01,0x02,0x03,0x04,0x05,0x07 */
			caps[1] = 0xB9;	/* 0x09对讲 + 0x0C,0x0D,0x0E,0x10 (0x06算法包不支持) */
			caps[2] = 0x0C;	/* 0x13 WireGuard + 0x14 定时采集 */
			/* 0x09对讲 0x0A人车 0x0B火情 0x11缓存 0x12确认: 不支持 */
			tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
			tlv_add(&w, 0x25, caps, sizeof(caps));
			proto_send_ack(seq, 0x10, 0x01, PROTO_RC_OK,
				       tlv_buf, w.len);
		}
		break;

	default:
		printf("proto: code %02x not implemented, reply 0x02\n", func);
		proto_send_ack(seq, func, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
}

/* === MQTT 消息入口 === */

/* 平台下行 0x84: 状态查询 → 应答当前实际版本 (06/100% + Tag 0x0F) */
static void handle_progress_query(uint64_t seq)
{
	const char *fw = conf_get("fw_version", "0.0.0");
	uint8_t tlv[40];
	int n = strlen(fw), tlv_len;

	if (n > 30)
		n = 30;
	tlv[0] = 0x0F;				/* 版本 Tag */
	tlv[1] = (uint8_t)(n + 1);		/* Value = 子类型 + 版本串 */
	tlv[2] = 0x01;				/* 子类型: 固件 */
	memcpy(tlv + 3, fw, n);
	tlv_len = n + 3;

	printf("proto: 0x84 query, ackversion %s\n", fw);
	proto_send_progress(seq, PROTO_FILE_FW, PROTO_PHASE_SUCCESS,
			    100, PROTO_RC_OK, tlv, tlv_len);
}

/* 下行指令序列号去重 (最近 256, 修订5 3.3) */
static uint64_t dedup_ring[256];
static uint8_t dedup_idx;

static int seq_is_duplicate(uint64_t seq)
{
	int i;

	for (i = 0; i < 256; i++) {
		if (dedup_ring[i] == seq && seq != 0)
			return 1;
	}
	dedup_ring[dedup_idx++] = seq;
	return 0;
}

void proto_on_mqtt_msg(const char *topic, const uint8_t *payload, int len)
{
	uint8_t decrypted[512];
	uint8_t id;

	if (len < 1)
		return;

	/* 协议 V3 联调适配层: 下行整体 SM2 解密
	 * (C1C3C2 + 末尾 32B IMEI 摘要校验剥离, msg_encrypt=0 透传) */
	if (msg_crypto_enabled()) {
		const char *imei = conf_get("imei", "000000000000001");
		int plen = msg_crypto_downlink(payload, len, imei,
					       decrypted,
					       sizeof(decrypted));

		if (plen < 0) {
			printf("proto: downlinkdecryptfailed (%d)\n", plen);
			return;
		}
		payload = decrypted;
		len = plen;
	}

	id = payload[0];

	/* 3.3 传输层去重: 业务下行 (0x02/0x04/0x05/0x06) 按序列号,
	 * 最近 256 个; 重投直接丢弃 (平台 QoS1 重发不重复执行) */
	if ((id == PROTO_ID_CMD || id == PROTO_ID_DL ||
	     id == PROTO_ID_MODBUS || id == PROTO_ID_INTERCOM) &&
	    len >= 9) {
		static uint64_t seen[256];
		static int seen_idx;
		uint64_t dlseq = be64_get(payload + 1);
		int i;

		for (i = 0; i < 256; i++)
			if (seen[i] == dlseq && dlseq != 0) {
				printf("proto: dup downlink seq, drop\n");
				return;
			}
		seen[seen_idx] = dlseq;
		seen_idx = (seen_idx + 1) % 256;
	}

	/* 按方向位判断: 下行 bit7=0。
	 * 例外: 平台正常运行期间会下发 0x84 状态查询 → 应答实际版本 */
	if (id & 0x80) {
		if (id == PROTO_ID_PROGRESS) {
			uint64_t seq;

			if (len >= 9) {
				seq = be64_get(payload + 1);
				handle_progress_query(seq);
			}
			return;
		}
		printf("proto: recv uplink dirtext %02x (exception, ignored)\n", id);
		return;
	}

	switch (id) {
	case PROTO_ID_REG_REPLY:
		handle_reg_reply(payload, len);
		break;
	case PROTO_ID_CMD: {
		uint64_t seq;

		if (len < 10)
			break;
		seq = be64_get(payload + 1);
		if (seq_is_duplicate(seq)) {
			printf("proto: re seqcommand, dropped (%llu)\n",
			       (unsigned long long)seq);
			break;
		}
		handle_cmd(payload, len);
		break;
	}
	case PROTO_ID_DL:
		handle_download(payload, len);
		break;
	case PROTO_ID_MODBUS: {
		uint64_t seq;
		uint8_t channel;
		uint16_t data_len;

		if (len < 12)
			break;			/* 先验长度再解析 */
		seq = be64_get(payload + 1);
		channel = payload[9];
		data_len = be16_get(payload + 10);

		if (len >= 12 + data_len && channel < RS485_CH_MAX) {
			rs485_handle_passthrough(seq, channel,
						 payload + 12, data_len);
		}
		break;
	}
	case 0xC1:
		console_handle_msg(payload, len);
		break;
	case PROTO_ID_INTERCOM: {
		/* 6.9 V3.1.6+A.9 对讲控制 (TLV: 51/52/53/55 必带)
		 * op01: 06|seq8|01|sid4|param_len2|TLV
		 * op02: 06|seq8|02|sid4 (14B 固定) */
		uint64_t iseq;
		uint32_t sid;
		uint8_t iop;

		if (len < 14)
			break;
		iseq = be64_get(payload + 1);
		iop = payload[9];
		sid = be32_get(payload + 10);

		if (iop == IC_OP_START) {
			uint16_t plen;
			const uint8_t *tlv;
			const uint8_t *v;
			uint16_t vl;
			const uint8_t *push = NULL, *pull = NULL;
			uint16_t push_l = 0, pull_l = 0;
			uint64_t expire = 0;

			if (len < 16)
				break;
			plen = be16_get(payload + 14);
			if (16 + (int)plen > len) {
				intercom_handle_start_bad(iseq, sid);
				break;
			}
			tlv = payload + 16;
			if (tlv_find(tlv, plen, IC_TAG_PUSH_URL, &v,
				     &vl) == 0 && vl < 256 && vl > 0) {
				push = v;
				push_l = vl;
			}
			if (tlv_find(tlv, plen, IC_TAG_PULL_URL, &v,
				     &vl) == 0 && vl < 256 && vl > 0) {
				pull = v;
				pull_l = vl;
			}
			if (tlv_find(tlv, plen, IC_TAG_EXPIRE, &v,
				     &vl) == 0 && vl == 8) {
				int i;

				for (i = 0; i < 8; i++)
					expire = (expire << 8) | v[i];
			}
			if (!push || !pull || !expire) {
				intercom_handle_start_bad(iseq, sid);
				break;
			}
			{
				char push_s[256], pull_s[256];

				memcpy(push_s, push, push_l);
				push_s[push_l] = 0;
				memcpy(pull_s, pull, pull_l);
				pull_s[pull_l] = 0;
				intercom_handle_start(iseq, sid, push_s,
						      pull_s, expire);
			}
		} else if (iop == IC_OP_STOP) {
			intercom_handle_stop(iseq, sid);
		}
		break;
	}
	default:
		printf("proto: not downlink %02x\n", id);
		break;
	}
}

/* === initcall === */

static int proto_sysinit(void)
{
	/* 注册到 online 的 MQTT 回调链 (后续: online 调 proto_on_mqtt_msg) */
	return 0;
}
initcall_app(proto_sysinit);
