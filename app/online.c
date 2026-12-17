/*
 * app/online.c - 设备上线模块 (协议 V3.0 第 4 章)
 *
 * 状态机: FETCH_ACCESS -> MQTT_WAIT -> AUTH_WAIT -> ONLINE
 * 任何失败 -> BACKOFF (30s/60s/300s 递增) -> FETCH_ACCESS 重来
 *
 * 接入信息 (4.1): HTTPS GET {base_url}/api/v1/mqtt/access?imei={IMEI}
 * 返回 JSON: hostPrimary/hostBackup/domain/port/clientId/username/password
 *
 * 注册 (4.2): 0x81 -> raw/v1/resp/auth/{IMEI}
 * 回复 (4.3): 0x01 <- raw/v1/cmd/auth/{IMEI}, code=0x00 携带 CID
 *
 * will (3.4): 遗嘱 = 0x83/type 0x09 (CONNECT 时设置)
 * 在线消息: 0x83/type 0x00 -> raw/v1/will/{IMEI} (retained)
 */
#include <app/online.h>
#include <app/proto.h>
#include <subsystems/intercom.h>
#include <subsystems/wg.h>
#include <subsystems/solar.h>
#include <subsystems/collect.h>
#include <subsystems/fault.h>
#include <net/mqtt.h>
#include <net/https.h>
#include <net/net.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <common/tlv.h>
#include <common/msg_crypto.h>
#include <sal/initcall.h>
#include <sal/evbus.h>
#include <sys/time.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* === 状态 === */

static enum online_state st = ONLINE_INIT;

/* 4.1.1 接入候选: [0]=主用IP [1]=备用IP [2]=域名; MQTT_WAIT 超时切换 */
static char cand[3][48];
static int cand_idx;
static int cand_fail_streak;
static uint64_t cand_wait_start_ms;
static char g_cid[32];			/* 平台分配的业务标识 */
static uint64_t backoff_until_ms;

/* AUTH 退让阶梯 (云端无回复/注册被拒): 300s ±15% 起,
 * 10 次后 600s ±15% 恒定, 成功清零。A: 60s 单次快重发覆盖
 * 回复丢失; B: 抖动防故障恢复期同步洪峰 */
static int auth_fail_count;
static int auth_resend_done;
static uint64_t auth_sent_ms;		/* 0x81 发出时刻 (重发计时) */
static int fail_count;
static uint64_t last_progress_ms;	/* 状态打印节流 */

static struct mqtt M;			/* 单实例 MQTT 连接 */

/* === 协议报文构造 === */

/* 0x81 注册上报 (4.2) */
static int build_reg_msg(uint8_t *buf, int cap)
{
	const char *imei = conf_get("imei", "000000000000001");
	const char *fw = conf_get("fw_version", "10.01.01");
	const char *iccid = conf_get("iccid", "");
	uint64_t seq = sys_seq();
	int off = 0, len;

	/* 每段上限 30: 1(len)+30*3 + 9(头) = 100 < 128 */
	len = strlen(imei);
	if (len > 30) len = 30;
	buf[off++] = 0x81;
	be64_put(buf + off, seq); off += 8;
	buf[off++] = (uint8_t)len;
	memcpy(buf + off, imei, len); off += len;

	len = strlen(fw);
	if (len > 30) len = 30;
	buf[off++] = (uint8_t)len;
	memcpy(buf + off, fw, len); off += len;

	len = strlen(iccid);
	if (len > 30) len = 30;
	buf[off++] = (uint8_t)len;
	memcpy(buf + off, iccid, len); off += len;

	if (off > cap)
		return -1;		/* 防御: 永不该发生 */
	return off;
}

/* 0x83 状态上报 (5.2): type + 参数区(TLV) */
static int build_status_msg(uint8_t *buf, int cap, uint8_t type,
			    const uint8_t *tlv, int tlv_len)
{
	uint64_t seq = sys_seq();
	int off = 0;

	buf[off++] = 0x83;
	be64_put(buf + off, seq); off += 8;
	buf[off++] = type;
	be16_put(buf + off, tlv_len); off += 2;
	if (tlv_len) {
		memcpy(buf + off, tlv, tlv_len);
		off += tlv_len;
	}
	(void)cap;
	return off;
}

/* === 4.1 接入信息解析 (极简 JSON 键提取) === */

static void json_get_str(const char *json, const char *key,
			 char *out, int cap)
{
	char pattern[64];
	const char *p;

	snprintf(pattern, sizeof(pattern), "\"%s\"", key);
	p = strstr(json, pattern);
	if (!p) {
		out[0] = '\0';
		return;
	}
	p = strchr(p + strlen(pattern), ':');
	if (!p) {
		out[0] = '\0';
		return;
	}
	p++;
	while (*p == ' ' || *p == '\t')
		p++;
	if (*p == '"') {
		p++;
		{
			int n = 0;

			while (p[n] && p[n] != '"' && n < cap - 1)
				n++;
			memcpy(out, p, n);
			out[n] = '\0';
		}
	} else {
		/* 数值/字面量 (无引号): 取到 , 或 } */
		int n = 0;

		while (p[n] && p[n] != ',' && p[n] != '}' &&
		       p[n] != ' ' && n < cap - 1)
			n++;
		memcpy(out, p, n);
		out[n] = '\0';
	}
}

static int json_get_int(const char *json, const char *key, int def)
{
	char s[16];

	json_get_str(json, key, s, sizeof(s));
	return s[0] ? atoi(s) : def;
}

/* === MQTT 回调 === */

static void on_mqtt_connected(void *ctx)
{
	(void)ctx;
	printf("online: MQTT connectedaccept, startregister\n");
	st = ONLINE_AUTH_WAIT;

	/* 4.4: 先订阅 auth 再发 0x81 */
	{
		char topic[64];
		const char *imei = conf_get("imei", "000000000000001");

		snprintf(topic, sizeof(topic), "raw/v1/cmd/auth/%s", imei);
		mqtt_subscribe(&M, topic);
	}

	/* 发 0x81 */
	{
		char topic[64];
		uint8_t msg[128];
		uint8_t tx[160];
		int len, txlen;
		const char *imei = conf_get("imei", "000000000000001");
		int i;

		len = build_reg_msg(msg, sizeof(msg));
		snprintf(topic, sizeof(topic), "raw/v1/resp/auth/%s", imei);

		/* 联调对拍输出 (与 MQTTX 模拟器同格式) */
		txlen = msg_crypto_uplink(msg, len, tx, sizeof(tx));
		printf("subscribe=raw/v1/cmd/auth/%s\n", imei);
		printf("publishTopic=raw/v1/resp/auth/%s\n", imei);
		printf("payloadHex=");
		for (i = 0; i < txlen; i++)
			printf("%02x", tx[i]);
		printf("\nbusinessHex=");
		for (i = 0; i < len; i++)
			printf("%02x", msg[i]);
		printf("\nwillTopic=raw/v1/will/%s\nwillPayloadHex=", imei);
		for (i = 0; i < M.will_len; i++)
			printf("%02x", M.will_payload[i]);
		printf("\n");

		mqtt_publish(&M, topic, msg, len, 1, 0);
		auth_sent_ms = sys_ms();
		auth_resend_done = 0;	/* 新一轮 0x81: 重发窗口重新可用 */
		printf("online: 0x81 sent (IMEI=%s)\n", imei);
	}
}

static void on_mqtt_disconnected(void *ctx)
{
	(void)ctx;
	/* 6.9.1: MQTT 掉线时中断对讲并自动恢复播报 */
	intercom_on_mqtt_offline();
	if (st == ONLINE_ONLINE) {
		printf("online: disconnectline, renewupline\n");
		st = ONLINE_MQTT_WAIT;
		fail_count = 0;
	}
}

static void on_mqtt_msg(void *ctx, const char *topic,
			const uint8_t *payload, int len)
{
	(void)ctx;
	/* 协议解析转发到 proto.c */
	proto_on_mqtt_msg(topic, payload, len);
}

/* proto.c 解析到 0x01 成功时调用 */
/* AUTH 失败退让: 干净断开 (无遗嘱) + 抖动退避 + 完整流程重启 */
static void auth_fail_enter(const char *reason)
{
	uint32_t base = auth_fail_count >= 10 ? 600000u : 300000u;
	/* ±15% 抖动: 300s→255~345s, 600s→510~690s */
	uint32_t delay = base * (85u + (uint32_t)(rand() % 31)) / 100u;

	auth_fail_count++;
	mqtt_disconnect(&M);
	M.host[0] = 0;		/* 阻止 MQTT 层退让期自重连空转 */
	st = ONLINE_BACKOFF;
	backoff_until_ms = sys_ms() + delay;
	printf("online: authfail(%s) backoff %us (n=%d)\n",
	       reason, delay / 1000, auth_fail_count);
}

/* proto.c: 注册被拒 (0x01 code!=00) → 立即退让 */
void online_register_rejected(void)
{
	if (st == ONLINE_AUTH_WAIT)
		auth_fail_enter("rejected");
}

void online_registered(const char *cid)
{
	strncpy(g_cid, cid, sizeof(g_cid) - 1);
	g_cid[sizeof(g_cid) - 1] = '\0';
	st = ONLINE_ONLINE;
	fail_count = 0;
	auth_fail_count = 0;
	auth_resend_done = 0;

	printf("online: registerOK CID=%s\n", g_cid);

	/* V3.1.6 6.15: 注册成功后主动上报 WireGuard 公钥 (83/08) */
	wg_on_registered();

	/* 6.14.5: 注册成功后太阳能电源数据首报 (83/05 Tag73=01) */
	solar_report_first();

	/* 6.16.3: 重注册后定时采集最新结果补报 (每任务一条) */
	collect_report_backlog();

	/* 6.17.4: 重注册后故障段补发 + 快照对账 */
	fault_report_online();

	/* 4.4: 订阅业务 Topic */
	{
		char topic[64];

		snprintf(topic, sizeof(topic), "raw/v1/cmd/msg/%s", g_cid);
		mqtt_subscribe(&M, topic);
		snprintf(topic, sizeof(topic), "raw/v1/cmd/upgrade/%s", g_cid);
		mqtt_subscribe(&M, topic);
		snprintf(topic, sizeof(topic), "raw/v1/cmd/console/%s", g_cid);
		mqtt_subscribe(&M, topic);
	}

	/* 3.4: 发布在线消息 (retained) */
	{
		char topic[64];
		uint8_t msg[16];
		int len;
		const char *imei = conf_get("imei", "000000000000001");

		len = build_status_msg(msg, sizeof(msg), 0x00, NULL, 0);
		snprintf(topic, sizeof(topic), "raw/v1/will/%s", imei);
		mqtt_publish(&M, topic, msg, len, 1, 1);
		printf("online: will onlinesent\n");
	}
}

/* === 状态机 pump === */

void online_pump(void)
{
	uint64_t now = sys_ms();

	switch (st) {
	case ONLINE_INIT:
		st = ONLINE_FETCH_ACCESS;
		break;

	case ONLINE_FETCH_ACCESS: {
		/* 4.1: HTTPS 获取接入信息
		 * 也可直接配置 mqtt_host 跳过 HTTPS (测试/本地模式) */
		const char *mqtt_host_cfg = conf_get("mqtt_host", "");
		const char *base_url = conf_get("ota_server", "");
		char url[192], json[1024];
		char host[48], user[48], pass[64], tls_domain[64];
		int port, body_len = 0, ret;
		const char *imei = conf_get("imei", "000000000000001");
		const char *ca = conf_get("ca_cert", "");

		/* 启动就绪门: 首个 access 前等 4G 附着 + 真实 IMEI
		 * (原启动即发 → 占位 IMEI + 无路由必败 → 硬等 30s,
		 *   实测拖慢注册 ~30s)。门限 20s, 超时降级直发;
		 * 重试再入 (gate 已老) 直接过 — 不影响退避节奏 */
		{
			static uint64_t gate_start_ms, gate_log_ms;
			const char *im = conf_get("imei", "");
			int imei_bad = !im[0] ||
				       !strcmp(im, "666666666666666") ||
				       !strcmp(im, "000000000000001");

			if (!gate_start_ms)
				gate_start_ms = now;
			if (now - gate_start_ms < 20000 &&
			    (imei_bad || !net_uplink_online())) {
				if (now - gate_log_ms > 5000) {
					gate_log_ms = now;
					printf("online: gating 4g/imei %us\n",
					       (unsigned)((now - gate_start_ms) /
							  1000));
				}
				return;
			}
		}

		/* TLS 时钟保护: 4G NITZ 偏差可达数天, 时钟早于证书
		 * notBefore 时 mbedtls 必拒 — 强制设为安全下限 */
		{
			struct timeval tv;
			/* 2026-12-01 00:00:00 UTC (证书 notBefore 前一天) */
			const time_t tls_min = 1796169600;

			gettimeofday(&tv, NULL);
			if (tv.tv_sec < tls_min) {
				tv.tv_sec = tls_min;
				tv.tv_usec = 0;
				settimeofday(&tv, NULL);
				printf("online: clockover, set TLS cert"
				       "yes\n");
			}
		}

		if (mqtt_host_cfg[0]) {
			/* 本地模式: 直接用 mqtt_host 配置 */
			strncpy(host, mqtt_host_cfg, sizeof(host) - 1);
			port = conf_get_int("mqtt_port", 1883);
			strncpy(user, conf_get("mqtt_username", "device"),
				sizeof(user) - 1);
			strncpy(pass, conf_get("mqtt_password", "pass"),
				sizeof(pass) - 1);
			goto mqtt_config;
		}

		if (!base_url[0]) {
			printf("online: ota_server not configured, noupline\n");
			st = ONLINE_BACKOFF;
			backoff_until_ms = now + 30000;
			return;
		}

		snprintf(url, sizeof(url), "%s/mqttv3/api/v1/mqtt/access?imei=%s",
			 base_url, imei);
		printf("online: HTTPS req: %s (ca=%s)\n", url,
		       ca[0] ? ca : "none");
		ret = https_get_mem(url, ca, json, sizeof(json), &body_len);
		printf("online: HTTPS ret=%d body=%d [%s]\n", ret, body_len,
		       body_len > 0 ? json : "empty");
		if (ret != 200) {
			printf("online: accessgetfailed (%d)\n", ret);
			goto retry;
		}
		json[body_len] = '\0';

		json_get_str(json, "hostPrimary", host, sizeof(host));
		port = json_get_int(json, "port", 8883);
		/* domain 存局部变量 (mqtt_init 的 memset 会清掉 M 字段) */
		json_get_str(json, "domain", tls_domain, sizeof(tls_domain));
		json_get_str(json, "username", user, sizeof(user));
		json_get_str(json, "password", pass, sizeof(pass));
		/* 4.1.1 接入候选: 主用 IP → 备用 IP → 域名 */
		json_get_str(json, "hostBackup", cand[1], sizeof(cand[1]));
		snprintf(cand[0], sizeof(cand[0]), "%s", host);
		snprintf(cand[1] + strnlen(cand[1], sizeof(cand[1])),
			 0, "%s", "");	/* nop: cand[1] 已填 */
		snprintf(cand[2], sizeof(cand[2]), "%s",
			 tls_domain[0] ? tls_domain : "");
		cand_idx = 0;
		cand_fail_streak = 0;

		if (!host[0]) {
			printf("online: accessmissing hostPrimary\n");
			goto retry;
		}

mqtt_config:

		/* 配置 MQTT 连接 */
		mqtt_init(&M);
		strncpy(M.host, host, sizeof(M.host) - 1);
		M.port = port;
		M.use_tls = conf_get_bool("mqtt_tls", 1);
		M.clean_session = conf_get_int("mqtt_clean_session", 0);
		M.keep_alive = conf_get_int("mqtt_keep_alive", 60);
		strncpy(M.client_id, imei, sizeof(M.client_id) - 1);
		strncpy(M.username, user, sizeof(M.username) - 1);
		strncpy(M.password, pass, sizeof(M.password) - 1);
		strncpy(M.ca_cert_path, ca, sizeof(M.ca_cert_path) - 1);
		strncpy(M.tls_hostname, tls_domain,
			sizeof(M.tls_hostname) - 1);	/* SNI 域名 */
		printf("online: MQTT %s:%d tls=%d cs=%d ka=%d\n",
		       host, port, M.use_tls, M.clean_session, M.keep_alive);
		snprintf(M.will_topic, sizeof(M.will_topic),
			 "raw/v1/will/%s", imei);
	{
		uint8_t plain[16];
		int wl = build_status_msg(plain, sizeof(plain), 0x09, NULL, 0);

		/* 联调包规则: 遗嘱为设备上行加密, 必须在
		 * CONNECT 前生成密文 (C1C3C2, 无 IMEI 尾部) */
		M.will_len = msg_crypto_uplink(plain, wl, M.will_payload,
					       sizeof(M.will_payload));
		if (M.will_len <= 0) {
			memcpy(M.will_payload, plain, wl);
			M.will_len = wl;
		}
	}
		M.on_msg = on_mqtt_msg;
		M.on_connected = on_mqtt_connected;
		M.on_disconnected = on_mqtt_disconnected;

		printf("online: access %s:%d user=%s\n", host, port, user);
		st = ONLINE_MQTT_WAIT;
		break;
	}

	case ONLINE_MQTT_WAIT:
		/* mqtt_pump 驱动连接, 连上后回调进入 AUTH_WAIT */
		if (now - last_progress_ms > 10000) {
			last_progress_ms = now;
			printf("online: waiting for MQTT connection...\n");
		}
		/* 4.1.1: 单候选 60s 未连上 → 切下一候选 (重配置 M);
		 * 三候选全败 → retry (重新 4.1 取接入信息) */
		if (!cand_wait_start_ms)
			cand_wait_start_ms = now;
		if (now - cand_wait_start_ms > 60000) {
			cand_wait_start_ms = now;
			cand_fail_streak++;
			{
				int next = -1;
				int i;

				for (i = 0; i < 3; i++) {
					int try_i = (cand_idx + 1 + i) % 3;

					if (cand[try_i][0]) {
						next = try_i;
						break;
					}
				}
				if (next >= 0 && cand_fail_streak < 3) {
					cand_idx = next;
					strncpy(M.host, cand[cand_idx],
						sizeof(M.host) - 1);
					printf("online: switch candidate %d: %s\n",
					       cand_idx, cand[cand_idx]);
				} else {
					printf("online: all candidates failed, re-fetch\n");
					goto retry;
				}
			}
		}
		break;

	case ONLINE_AUTH_WAIT:
		/* 等待 0x01 (proto.c 解析后调 online_registered)。
		 * A: 60s 无回复先原连接重发一次 0x81 (覆盖 QoS1
		 * PUBACK 但回复丢失); 仍无回复 → auth_fail_enter
		 * (300s/600s 抖动退让, 干净断开重走全流程) */
		if (now - last_progress_ms > 10000) {
			last_progress_ms = now;
			printf("online: waiting forregisterreply 0x01...\n");
		}
		if (now - auth_sent_ms > 60000) {
			if (!auth_resend_done) {
				printf("online: registerreplytimeout, resend 0x81\n");
				auth_resend_done = 1;
				auth_sent_ms = now;
				{
					char topic[64];
					uint8_t msg[128];
					int len;
					const char *imei =
						conf_get("imei",
							 "000000000000001");

					len = build_reg_msg(msg, sizeof(msg));
					if (len > 0) {
						snprintf(topic, sizeof(topic),
							 "raw/v1/resp/auth/%s",
							 imei);
						mqtt_publish(&M, topic, msg,
							     len, 1, 0);
					}
				}
			} else {
				/* 重发后仍无回复: 云端无应答 → 退让 */
				auth_fail_enter("noreply");
			}
		}
		break;

	case ONLINE_ONLINE:
		/* 业务就绪, proto.c 处理报文 */
		break;

	case ONLINE_BACKOFF:
		if (now >= backoff_until_ms) {
			printf("online: retryupline ( %d failedafter)\n",
			       fail_count);
			st = ONLINE_FETCH_ACCESS;
		}
		break;
	}

	/* MQTT 驱动 (FETCH_ACCESS 之后的阶段) */
	if (st >= ONLINE_MQTT_WAIT)
		mqtt_pump(&M);

	return;

retry:
	fail_count++;
	/* 路由在但 access 连败 = 模组数据路径半死 (热重启典型):
	 * 主动 hangup+dial 重建 PDP (内部 30s 节流) */
	if (net_uplink_online())
		net_uplink_recover();
	{
		int delay = (fail_count >= 10) ? 300000 :
			    (fail_count >= 5) ? 60000 :
			    (fail_count >= 3) ? 30000 : 8000;

		st = ONLINE_BACKOFF;
		backoff_until_ms = now + delay;
		printf("online: %ds afterretry\n", delay / 1000);
	}
}

/* === 查询接口 === */

const char *online_get_cid(void)
{
	return g_cid;
}

/* MQTT 连接句柄: proto.c 等模块发上行报文用
 * (proto 的 0x82/0x84 由此取实例, 不能传 NULL) */
struct mqtt *online_mqtt(void)
{
	return &M;
}

enum online_state online_get_state(void)
{
	return st;
}

const char *online_state_name(enum online_state s)
{
	switch (s) {
	case ONLINE_INIT:		return "INIT";
	case ONLINE_FETCH_ACCESS:	return "FETCH_ACCESS";
	case ONLINE_MQTT_WAIT:		return "MQTT_WAIT";
	case ONLINE_AUTH_WAIT:		return "AUTH_WAIT";
	case ONLINE_ONLINE:		return "ONLINE";
	case ONLINE_BACKOFF:		return "BACKOFF";
	}
	return "?";
}

/* === initcall + pumpcall 注册 === */

static int online_sysinit(void)
{
	/* 抖动随机源播种 (auth 退让 ±15%) */
	srand((unsigned)sys_ms());
	return 0;
}
initcall_app(online_sysinit);

static void online_syspump(void)
{
	online_pump();
}
pumpcall(online_syspump);
