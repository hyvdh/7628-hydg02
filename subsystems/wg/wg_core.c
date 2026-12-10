/*
 * wg_core.c - WireGuard 临时内网页面访问 (V3.1.6 6.15, 功能码 0x13)
 *
 * 职责: 主板密钥管理(首启生成/持久化), 注册后 83/08 公钥上报(10s×3 重试),
 * 02/13/02 VPN 配置下发应用(版本校验/幂等), ICMP 探测 + 83/07 状态,
 * 映射开启(02/13/03 5E=01) → 隧道 TCP 入口 (16B UUID 握手 + 单字节应答
 * + 双向转发, 仅收 A231 隧道源), 关闭(5E=02) / 15 分钟硬上限 → 83/0A。
 * 重启: 恢复密钥/配置/去重记录, 不恢复映射; 出厂重置保留密钥。
 */
#include <subsystems/wg.h>
#include <subsystems/clk_sync.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <sal/wq.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <poll.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <arpa/inet.h>

/* ===== 常量 (V3.1.6 6.15) ===== */
#define WG_FUNC			0x13
#define WG_TAG_PUBKEY		0x56	/* 32B 原始公钥 */
#define WG_TAG_HOST		0x57	/* Endpoint 主机 */
#define WG_TAG_PORT		0x58	/* Endpoint UDP 端口 */
#define WG_TAG_MY_IP		0x59	/* 主板隧道 IPv4 */
#define WG_TAG_A231_IP		0x5A	/* A231 隧道 IPv4 */
#define WG_TAG_VER		0x5B	/* 配置版本 */
#define WG_TAG_QUERY		0x4A	/* 03 探测 / 04 映射查询 */
#define WG_TAG_UUID		0x5D	/* 16B 原始 UUID */
#define WG_TAG_ACTION		0x5E	/* 01 开启 / 02 关闭 / 03 公钥确认 */
#define WG_TAG_TARGET_IP	0x5F
#define WG_TAG_TARGET_PORT	0x60
#define WG_TAG_EXPIRE		0x61	/* 开启失效 Unix ms */
#define WG_TAG_MAP_STATE	0x62	/* 00无 01准备 02就绪 03关 04到期 05失败 */
#define WG_TAG_FWD_PORT		0x63
#define WG_TAG_REASON		0x64
#define WG_TAG_DESC		0x65
#define WG_TAG_MAP_TYPE		0x68	/* A.10: 01网页 / 02 SSH */
#define WG_TAG_LEASE		0x69	/* A.10: 租期秒 (平台固定 3600) */
#define WG_TAG_EXPIRE_AT	0x6A	/* A.10: 绝对到期 Unix ms (就绪必带) */
#define WG_TAG_ACK_SEQ		0x37	/* 公钥确认: 被确认序列号 */
#define WG_TAG_ACK_RC		0x38	/* 00 保存 / 02 拒绝 */

#define WG_KEY_PATH		"/etc/platform-conf/wg.key"
#define WG_CFG_PATH		"/etc/platform-conf/wg.cfg"
#define WG_DEDUP_PATH		"/etc/platform-conf/wg.dedup"
#define WG_CONF_PATH		"/etc/wireguard/wg0.conf"

#define WG_LEASE_DEF_S		3600			/* A.10: 默认/平台固定租期 */
#define WG_LEASE_MAX_S		86400			/* 租期合理上限 */
#define WG_MAP_TYPE_WEB		0x01
#define WG_MAP_TYPE_SSH		0x02
#define WG_HANDSHAKE_MS		5000			/* UUID 握手 5s */
#define WG_TARGET_CONN_MS	5000			/* 目标连接 5s */

/* ===== 状态 ===== */

static char wg_priv_b64[48];			/* 本板私钥 base64 (44+0) */
static uint8_t wg_pub_raw[32];			/* 本板公钥原始 32B */
static int have_key;

static struct {
	uint8_t a231_pub[32];
	char host[64];
	uint16_t port;
	uint8_t my_ip[4];
	uint8_t a231_ip[4];
	uint32_t version;
	int valid;
} cfg;

/* 83/08 公钥上报 */
static uint64_t pk_seq;
static int pk_retry_left;
static int pk_confirmed;

/* 探测 */
static volatile int probe_state;		/* 0闲 1跑 2成 3败 */
static uint8_t vpn_status;			/* 5C: 00未配置 01连接中 02可达 03不可达 */
static uint64_t probe_query_seq;		/* 挂起的 4A=03 查询 (0=无) */
static uint64_t probe_query_ms;			/* 挂起时刻 (超时自愈) */
static int wq_probe_poll;			/* wq 索引 */

/* 映射 (单映射) */
static struct {
	volatile int active;			/* 准备中或就绪 */
	volatile int ready;
	volatile int run;			/* 线程运行 */
	uint8_t uuid[16];
	uint8_t map_type;			/* A.10: 01 web / 02 ssh */
	uint8_t target_ip[4];
	uint16_t target_port;
	int listen_fd;
	int listen_port;
	uint64_t lease_s;			/* A.10: Tag 69 */
	uint64_t deadline_ms;			/* 单调时钟 (wq_expire) */
	uint64_t expire_at_ms;			/* A.10 Tag 6A: 墙钟绝对到期 */
	pthread_t lthread;
	pthread_mutex_t mtx;
	int conn_fd[8];			/* 活动连接 fd (-1 空) */
} map;

/* 终态/去重记录 (单槽 + 持久化; A.10: 保留 ≥1h) */
static struct {
	uint8_t uuid[16];
	uint8_t state;				/* 62 值 */
	uint8_t reason;				/* 64 值 */
	uint64_t keep_until_ms;			/* 墙钟 */
	uint64_t expire_at_ms;			/* A.10: 就绪时 6A (查询回显) */
	int listen_port;			/* A.10: 就绪时 63 (重启后查询回显) */
	uint64_t lease_s;			/* A.10: 就绪时 69 原始租期 */
} dedup;

static int wq_retry;				/* 83/08 重试 wq 索引 */
static int wq_expire;				/* 15min 检查 wq 索引 */
static int wq_boot;				/* 开机配置恢复 wq 索引 */
static int wq_probe_kick;			/* 延迟启动探测 (one-shot, 勿用
						 * periodic 的 probe_poll 项调
						 * wq_schedule — 会清掉周期!) */

/* ===== 0x83 组包 (QoS1, 带 seq 回填) ===== */

static int wg_report_83(uint8_t type, const uint8_t *tlv, int tlv_len,
			uint64_t *seq_out)
{
	uint8_t msg[192];
	char topic[64];
	int off = 0;
	uint64_t seq = proto_next_upseq();

	msg[off++] = 0x83;
	be64_put(msg + off, seq); off += 8;
	msg[off++] = type;
	be16_put(msg + off, (uint16_t)tlv_len); off += 2;
	if (tlv_len > 0 && off + tlv_len < (int)sizeof(msg)) {
		memcpy(msg + off, tlv, tlv_len);
		off += tlv_len;
	}
	if (seq_out)
		*seq_out = seq;
	snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s", online_get_cid());
	return mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
}

static void report_vpn_status(void)
{
	uint8_t tlv[16];
	struct tlv_writer w;
	uint8_t v4[4];

	tlv_writer_init(&w, tlv, sizeof(tlv));
	v4[0] = (uint8_t)(cfg.version >> 24);
	v4[1] = (uint8_t)(cfg.version >> 16);
	v4[2] = (uint8_t)(cfg.version >> 8);
	v4[3] = (uint8_t)cfg.version;
	tlv_add(&w, WG_TAG_VER, v4, 4);
	tlv_add_u8(&w, 0x5C, vpn_status);
	if (vpn_status == 3)
		tlv_add_u8(&w, WG_TAG_REASON, 2);	/* WG 未配置或不可达 */
	wg_report_83(0x07, tlv, w.len, NULL);
	mqtt_flush_tx(online_mqtt());
}

static void report_map_end(const uint8_t *uuid, uint8_t state, uint8_t reason)
{
	uint8_t tlv[32];
	struct tlv_writer w;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add(&w, WG_TAG_UUID, uuid, 16);
	tlv_add_u8(&w, WG_TAG_MAP_STATE, state);
	if (reason)
		tlv_add_u8(&w, WG_TAG_REASON, reason);
	wg_report_83(0x0A, tlv, w.len, NULL);
	mqtt_flush_tx(online_mqtt());
}

/* ===== 密钥管理: 首启生成, 持久化 (出厂重置保留) ===== */

static int wg_key_gen(void)
{
	FILE *p;
	char priv[64], pub[64];
	size_t n;

	p = popen("wg genkey", "r");
	if (!p)
		return -1;
	n = fread(priv, 1, sizeof(priv) - 1, p);
	pclose(p);
	if (n < 44)
		return -1;
	priv[44] = 0;
	/* 去换行 */
	if (priv[43] == '\n')
		priv[43] = 0;

	{
		char cmd[128];
		FILE *q;

		snprintf(cmd, sizeof(cmd), "echo '%s' | wg pubkey", priv);
		q = popen(cmd, "r");
		if (!q)
			return -1;
		n = fread(pub, 1, sizeof(pub) - 1, q);
		pclose(q);
		if (n < 44)
			return -1;
		pub[44] = 0;
		if (pub[43] == '\n')
			pub[43] = 0;
	}

	/* base64 → 32B 原始公钥 */
	{
		static const char b64[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		int i, val = 0, bits = 0;
		int o = 0;

		for (i = 0; pub[i] && o < 32; i++) {
			const char *c = strchr(b64, pub[i]);

			if (!c || pub[i] == '=')
				continue;
			val = (val << 6) | (int)(c - b64);
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				wg_pub_raw[o++] =
					(uint8_t)((val >> bits) & 0xFF);
			}
		}
		if (o != 32)
			return -1;
	}

	{
		FILE *f = fopen(WG_KEY_PATH, "w");

		if (!f)
			return -1;
		fprintf(f, "%s\n", priv);
		fclose(f);
		chmod(WG_KEY_PATH, 0600);
	}
	snprintf(wg_priv_b64, sizeof(wg_priv_b64), "%s", priv);
	have_key = 1;
	printf("wg: keypair generated\n");
	return 0;
}

static int wg_key_load(void)
{
	FILE *f;
	char priv[64];

	f = fopen(WG_KEY_PATH, "r");
	if (!f)
		return wg_key_gen();
	if (!fgets(priv, sizeof(priv), f)) {
		fclose(f);
		return wg_key_gen();
	}
	fclose(f);
	priv[strcspn(priv, "\r\n")] = 0;
	if (strlen(priv) != 44)
		return wg_key_gen();
	snprintf(wg_priv_b64, sizeof(wg_priv_b64), "%s", priv);
	/* 公钥派生 */
	{
		char cmd[128];
		FILE *q;
		char pub[64];
		size_t n;
		static const char b64[] =
			"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
		int i, val = 0, bits = 0, o = 0;

		snprintf(cmd, sizeof(cmd), "echo '%s' | wg pubkey", priv);
		q = popen(cmd, "r");
		if (!q)
			return -1;
		n = fread(pub, 1, sizeof(pub) - 1, q);
		pclose(q);
		if (n < 44)
			return -1;
		pub[44] = 0;
		if (pub[43] == '\n')
			pub[43] = 0;
		for (i = 0; pub[i] && o < 32; i++) {
			const char *c = strchr(b64, pub[i]);

			if (!c || pub[i] == '=')
				continue;
			val = (val << 6) | (int)(c - b64);
			bits += 6;
			if (bits >= 8) {
				bits -= 8;
				wg_pub_raw[o++] =
					(uint8_t)((val >> bits) & 0xFF);
			}
		}
		if (o != 32)
			return -1;
	}
	have_key = 1;
	return 0;
}

/* ===== 配置持久化 + 应用 ===== */

static void wg_cfg_save(void)
{
	FILE *f;
	int i;

	f = fopen(WG_CFG_PATH, "w");
	if (!f)
		return;
	fprintf(f, "ver=%u\nhost=%s\nport=%u\n", cfg.version, cfg.host,
		cfg.port);
	fprintf(f, "my=");
	for (i = 0; i < 4; i++)
		fprintf(f, "%s%u", i ? "." : "", cfg.my_ip[i]);
	fprintf(f, "\na231=");
	for (i = 0; i < 4; i++)
		fprintf(f, "%s%u", i ? "." : "", cfg.a231_ip[i]);
	fprintf(f, "\npub=");
	for (i = 0; i < 32; i++)
		fprintf(f, "%02x", cfg.a231_pub[i]);
	fprintf(f, "\n");
	fclose(f);
}

static int wg_cfg_load(void)
{
	FILE *f;
	char line[128];

	f = fopen(WG_CFG_PATH, "r");
	if (!f)
		return -1;
	memset(&cfg, 0, sizeof(cfg));
	while (fgets(line, sizeof(line), f)) {
		char key[16];
		char val[96];

		if (sscanf(line, "%15[^=]=%95[^\n]", key, val) != 2)
			continue;
		if (!strcmp(key, "ver"))
			cfg.version = (uint32_t)strtoul(val, NULL, 0);
		else if (!strcmp(key, "host"))
			snprintf(cfg.host, sizeof(cfg.host), "%s", val);
		else if (!strcmp(key, "port"))
			cfg.port = (uint16_t)atoi(val);
		else if (!strcmp(key, "my"))
			sscanf(val, "%hhu.%hhu.%hhu.%hhu",
			       &cfg.my_ip[0], &cfg.my_ip[1],
			       &cfg.my_ip[2], &cfg.my_ip[3]);
		else if (!strcmp(key, "a231"))
			sscanf(val, "%hhu.%hhu.%hhu.%hhu",
			       &cfg.a231_ip[0], &cfg.a231_ip[1],
			       &cfg.a231_ip[2], &cfg.a231_ip[3]);
		else if (!strcmp(key, "pub")) {
			int i;

			for (i = 0; i < 32; i++) {
				char hex[3];

				hex[0] = val[i * 2];
				hex[1] = val[i * 2 + 1];
				hex[2] = 0;
				cfg.a231_pub[i] = (uint8_t)strtoul(hex,
								   NULL, 16);
			}
		}
	}
	fclose(f);
	cfg.valid = cfg.host[0] && cfg.port && cfg.version;
	return cfg.valid ? 0 : -1;
}

/* base64 编码 32B (wg conf 用) */
static void b32_encode(const uint8_t *in, char *out)
{
	static const char b64[] =
		"ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
	int i, o = 0, val = 0, bits = 0;

	for (i = 0; i < 32; i++) {
		val = (val << 8) | in[i];
		bits += 8;
		while (bits >= 6) {
			bits -= 6;
			out[o++] = b64[(val >> bits) & 0x3F];
		}
	}
	if (bits)
		out[o++] = b64[(val << (6 - bits)) & 0x3F];
	while (o % 4)			/* base64 padding (wg 要求 44 字符) */
		out[o++] = '=';
	out[o] = 0;
}

/* 写 wg0.conf 并应用 (Keepalive 25) */
static int wg_apply_conf(void)
{
	FILE *f;
	char a231_pub_b64[48];
	char cmd[160];

	if (!cfg.valid || !have_key)
		return -1;
	b32_encode(cfg.a231_pub, a231_pub_b64);

	f = fopen(WG_CONF_PATH, "w");
	if (!f)
		return -1;
	fprintf(f, "[Interface]\nPrivateKey = %s\n", wg_priv_b64);
	fprintf(f, "Address = %u.%u.%u.%u/32\n",
		cfg.my_ip[0], cfg.my_ip[1], cfg.my_ip[2], cfg.my_ip[3]);
	fprintf(f, "[Peer]\nPublicKey = %s\n", a231_pub_b64);
	fprintf(f, "Endpoint = %s:%u\n", cfg.host, cfg.port);
	fprintf(f, "AllowedIPs = %u.%u.%u.%u/32\n",
		cfg.a231_ip[0], cfg.a231_ip[1], cfg.a231_ip[2], cfg.a231_ip[3]);
	fprintf(f, "PersistentKeepalive = 25\n");
	fclose(f);

	snprintf(cmd, sizeof(cmd), "/etc/init.d/wireguard restart >/dev/null 2>&1");
	if (system(cmd) != 0)
		return -1;
	/* peer 建立验证: wg set 失败 (DNS 未就绪/公钥格式) 会被脚本吞掉,
	 * 此处检出 → 调用方重试 (等 DNS) */
	{
		FILE *p = popen("wg show wg0 peers 2>/dev/null", "r");
		char buf[64];
		size_t n;

		n = p ? fread(buf, 1, sizeof(buf) - 1, p) : 0;
		if (p)
			pclose(p);
		if (n == 0) {
			printf("wg: peer NOT established after apply\n");
			return -2;		/* 可重试错误 */
		}
	}
	return 0;
}

/* ===== ICMP 探测 (线程 + wq 收尾) ===== */

static void *probe_thread(void *arg)
{
	char cmd[96];
	int rc;

	(void)arg;
	snprintf(cmd, sizeof(cmd),
		 "ping -c 1 -W 3 -I wg0 %u.%u.%u.%u >/dev/null 2>&1",
		 cfg.a231_ip[0], cfg.a231_ip[1], cfg.a231_ip[2], cfg.a231_ip[3]);
	rc = system(cmd);
	probe_state = (rc >= 0 && WIFEXITED(rc) && WEXITSTATUS(rc) == 0) ? 2 : 3;
	printf("wg: probe thread rc=%d state=%d\n", rc, probe_state);
	return NULL;
}

static void wg_probe_start(void)
{
	pthread_t th;

	if (!cfg.valid) {
		vpn_status = 0;
		report_vpn_status();
		return;
	}
	if (probe_state == 1)
		return;			/* 已在探测 */
	vpn_status = 1;			/* 连接中 */
	probe_state = 1;
	probe_query_ms = sys_ms();
	printf("wg: probe start\n");
	report_vpn_status();
	if (pthread_create(&th, NULL, probe_thread, NULL) == 0)
		pthread_detach(th);
	else {
		printf("wg: probe thread create FAILED\n");
		probe_state = 3;
	}
}

/* wq 轮询: 探测完成 → 83/07 + 挂起的 4A=03 应答 */
static void wq_probe_fn(void *ctx)
{
	(void)ctx;

	/* 超时自愈: 探测卡死 (线程异常/系统故障) 时 10s 强制收尾,
	 * 防止 probe_query_seq 永久挂起 → 后续 4A=03 全 busy 死锁 */
	if (probe_state == 1 && sys_ms() - probe_query_ms > 10000) {
		printf("wg: probe TIMEOUT, force fail\n");
		probe_state = 3;
	}
	if (probe_state == 0 || probe_state == 1)
		return;
	vpn_status = probe_state == 2 ? 2 : 3;
	probe_state = 0;
	printf("wg: probe done, vpn=%u\n", vpn_status);
	report_vpn_status();
	if (probe_query_seq) {
		uint8_t tlv[32];
		struct tlv_writer w;
		uint8_t v4[4], qa = 3;

		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add_u8(&w, WG_TAG_QUERY, qa);
		v4[0] = (uint8_t)(cfg.version >> 24);
		v4[1] = (uint8_t)(cfg.version >> 16);
		v4[2] = (uint8_t)(cfg.version >> 8);
		v4[3] = (uint8_t)cfg.version;
		tlv_add(&w, WG_TAG_VER, v4, 4);
		tlv_add_u8(&w, 0x5C, vpn_status);
		if (vpn_status == 3)
			tlv_add_u8(&w, WG_TAG_REASON, 2);
		proto_send_ack(probe_query_seq, WG_FUNC, 0x01, PROTO_RC_OK,
			       tlv, w.len);
		probe_query_seq = 0;
	}
}

/* ===== 映射: 去重记录 ===== */

static void dedup_save(void)
{
	FILE *f;

	f = fopen(WG_DEDUP_PATH, "w");
	if (!f)
		return;
	fprintf(f, "state=%u\nreason=%u\nkeep=%lld\nexp=%lld\n",
		dedup.state, dedup.reason,
		(long long)dedup.keep_until_ms,
		(long long)dedup.expire_at_ms);
	fprintf(f, "port=%d\nlease=%lld\n", dedup.listen_port,
		(long long)dedup.lease_s);
	{
		int i;

		fprintf(f, "uuid=");
		for (i = 0; i < 16; i++)
			fprintf(f, "%02x", dedup.uuid[i]);
		fprintf(f, "\n");
	}
	fclose(f);
}

static void dedup_load(void)
{
	FILE *f;
	char line[96];
	int i;

	f = fopen(WG_DEDUP_PATH, "r");
	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		char key[16], val[72];

		if (sscanf(line, "%15[^=]=%71[^\n]", key, val) != 2)
			continue;
		if (!strcmp(key, "state"))
			dedup.state = (uint8_t)atoi(val);
		else if (!strcmp(key, "reason"))
			dedup.reason = (uint8_t)atoi(val);
		else if (!strcmp(key, "keep"))
			dedup.keep_until_ms = strtoull(val, NULL, 0);
		else if (!strcmp(key, "exp"))
			dedup.expire_at_ms = strtoull(val, NULL, 0);
		else if (!strcmp(key, "port"))
			dedup.listen_port = atoi(val);
		else if (!strcmp(key, "lease"))
			dedup.lease_s = strtoull(val, NULL, 0);
		else if (!strcmp(key, "uuid") && strlen(val) >= 32) {
			for (i = 0; i < 16; i++) {
				char hex[3];

				hex[0] = val[i * 2];
				hex[1] = val[i * 2 + 1];
				hex[2] = 0;
				dedup.uuid[i] = (uint8_t)strtoul(hex, NULL, 16);
			}
		}
	}
	fclose(f);
}

static void dedup_record(const uint8_t *uuid, uint8_t state, uint8_t reason,
			 uint64_t keep_ms)
{
	memcpy(dedup.uuid, uuid, 16);
	dedup.state = state;
	dedup.reason = reason;
	dedup.keep_until_ms = keep_ms;
	dedup_save();
}

/* A.10: 就绪记录 (4A=04 查询回 63+69+6A; 保留至到期后 1 分钟) */
static void dedup_record_ready(const uint8_t *uuid, uint64_t expire_at_ms,
				int listen_port, uint64_t lease_s)
{
	memcpy(dedup.uuid, uuid, 16);
	dedup.state = 2;			/* 就绪 */
	dedup.reason = 0;
	dedup.expire_at_ms = expire_at_ms;
	dedup.listen_port = listen_port;
	dedup.lease_s = lease_s;
	dedup.keep_until_ms = expire_at_ms + 60000;
	dedup_save();
}

/* ===== 映射: 连接线程 (UUID 握手 + 双向转发) ===== */

static void conn_shutdown(int fd)
{
	if (fd >= 0)
		shutdown(fd, SHUT_RDWR);
}

static void conn_register(int fd)
{
	int i;

	pthread_mutex_lock(&map.mtx);
	for (i = 0; i < 8; i++)
		if (map.conn_fd[i] < 0) {
			map.conn_fd[i] = fd;
			break;
		}
	pthread_mutex_unlock(&map.mtx);
}

static void conn_unregister(int fd)
{
	int i;

	pthread_mutex_lock(&map.mtx);
	for (i = 0; i < 8; i++)
		if (map.conn_fd[i] == fd)
			map.conn_fd[i] = -1;
	pthread_mutex_unlock(&map.mtx);
}

/* 单连接: 5s 读满 16B UUID → 连目标 → 00 → 双向透传 */
static void *conn_thread(void *arg)
{
	int cfd = (int)(intptr_t)arg;
	uint8_t uuid[16];
	struct sockaddr_in sa;
	socklen_t sl;
	int got = 0, tfd = -1;
	struct timeval tv = { WG_HANDSHAKE_MS / 1000, 0 };
	uint8_t buf[4096];
	uint8_t my_uuid[16], my_target_ip[4];
	uint16_t my_target_port;

	/* 快照 (映射可能并发关闭) */
	pthread_mutex_lock(&map.mtx);
	memcpy(my_uuid, map.uuid, 16);
	memcpy(my_target_ip, map.target_ip, 4);
	my_target_port = map.target_port;
	pthread_mutex_unlock(&map.mtx);
	conn_register(cfd);

	/* 源校验: 仅 A231 隧道 IP (Tag 5A) */
	sl = sizeof(sa);
	if (getpeername(cfd, (struct sockaddr *)&sa, &sl) == 0 &&
	    memcmp(&sa.sin_addr.s_addr, cfg.a231_ip, 4) != 0) {
		printf("wg: conn from non-A231 source, drop\n");
		goto conn_out;
	}

	/* 累计读满 16B UUID (≤5s, MSG_WAITALL) */
	setsockopt(cfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	while (got < 16) {
		int n = recv(cfd, uuid + got, 16 - got, MSG_WAITALL);

		if (n <= 0)
			goto conn_out;
		got += n;
	}
	if (memcmp(uuid, my_uuid, 16) != 0) {
		printf("wg: conn uuid mismatch, reject\n");
		goto conn_out;
	}
	printf("wg: conn uuid OK\n");

	/* 目标连接 (5s) */
	tfd = socket(AF_INET, SOCK_STREAM, 0);
	if (tfd < 0)
		goto conn_reject;
	fcntl(tfd, F_SETFL, O_NONBLOCK);
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(my_target_port);
	memcpy(&sa.sin_addr.s_addr, my_target_ip, 4);
	if (connect(tfd, (struct sockaddr *)&sa, sizeof(sa)) != 0) {
		if (errno == EINPROGRESS) {
			struct pollfd pfd;

			pfd.fd = tfd;
			pfd.events = POLLOUT;
			tv.tv_sec = WG_TARGET_CONN_MS / 1000;
			poll(&pfd, 1, WG_TARGET_CONN_MS);
			/* 检查结果 */
			{
				int err = 0;
				socklen_t el = sizeof(err);

				getsockopt(tfd, SOL_SOCKET, SO_ERROR,
					   &err, &el);
				if (err != 0)
					goto conn_reject;
			}
		} else {
			goto conn_reject;
		}
	}
	fcntl(tfd, F_SETFL, 0);
	{
		int one = 1;

		setsockopt(tfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
		setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
	}

	/* 单字节 00 → 转发 */
	{
		uint8_t ok = 0;

		if (send(cfd, &ok, 1, 0) != 1)
			goto conn_out;
	}
	{
		struct pollfd pf[2];
		int to_ms = 1000;
		long long up = 0, down = 0;	/* A231→目标 / 目标→A231 */

		pf[0].fd = cfd;
		pf[0].events = POLLIN;
		pf[1].fd = tfd;
		pf[1].events = POLLIN;
		while (map.run) {
			int r = poll(pf, 2, to_ms);

			if (r < 0) {
				if (errno == EINTR)
					continue;
				break;
			}
			if (r == 0)
				continue;
			if (pf[0].revents & (POLLIN | POLLHUP)) {
				int n = recv(cfd, buf, sizeof(buf), 0);

				if (n <= 0)
					break;
				up += n;
				if (send(tfd, buf, n, 0) < 0)
					break;
			}
			if (pf[1].revents & (POLLIN | POLLHUP)) {
				int n = recv(tfd, buf, sizeof(buf), 0);

				if (n <= 0)
					break;
				down += n;
				if (send(cfd, buf, n, 0) < 0)
					break;
			}
			if ((pf[0].revents | pf[1].revents) & POLLERR)
				break;
		}
		printf("wg: conn fwd up=%lldB down=%lldB\n", up, down);
	}
	goto conn_out;

conn_reject:
	{
		uint8_t bad = 1;

		send(cfd, &bad, 1, 0);
	}
conn_out:
	conn_unregister(cfd);
	if (tfd >= 0)
		close(tfd);
	close(cfd);
	return NULL;
}

/* 监听线程: 仅收 A231 隧道源 (A231→主板 UUID 握手入口) */
static void *listener_thread(void *arg)
{
	(void)arg;
	while (map.run) {
		struct sockaddr_in sa;
		socklen_t sl = sizeof(sa);
		int cfd = accept(map.listen_fd, (struct sockaddr *)&sa, &sl);
		pthread_t th;

		if (cfd < 0) {
			if (!map.run)
				break;
			usleep(20000);
			continue;
		}
		if (pthread_create(&th, NULL, conn_thread,
				   (void *)(intptr_t)cfd) == 0)
			pthread_detach(th);
		else
			close(cfd);
	}
	return NULL;
}

/* 映射关闭: 停监听+踢连接+终态上报 (kind: 0关闭 1到期 2失败) */
static void map_teardown(uint8_t state, uint8_t reason, int report)
{
	int i;

	if (!map.active)
		return;
	map.run = 0;
	if (map.listen_fd >= 0) {
		shutdown(map.listen_fd, SHUT_RDWR);
		close(map.listen_fd);
		map.listen_fd = -1;
	}
	pthread_mutex_lock(&map.mtx);
	for (i = 0; i < 8; i++)
		if (map.conn_fd[i] >= 0) {
			conn_shutdown(map.conn_fd[i]);
			map.conn_fd[i] = -1;
		}
	pthread_mutex_unlock(&map.mtx);
	pthread_join(map.lthread, NULL);
	map.active = 0;
	map.ready = 0;
	if (report)
		report_map_end(map.uuid, state, reason);
	/* A.10: 终态记录保留 ≥1h (原 2×15min=30min 不够) */
	dedup_record(map.uuid, state, reason,
		     (uint64_t)time(NULL) * 1000 + 3700000);
}

/* wq 周期: 15 分钟硬上限 */
static void wq_expire_fn(void *ctx)
{
	(void)ctx;
	if (map.ready && sys_ms() >= map.deadline_ms) {
		printf("wg: map lease expired (%llus)\n",
		       (unsigned long long)map.lease_s);
		map_teardown(4, 8, 1);		/* 62=04, 64=08 到期 */
	}
}

/* wq: 83/08 重试 (10s × 3, 原序列号) */
static void wq_retry_fn(void *ctx)
{
	(void)ctx;
	if (pk_confirmed || pk_retry_left <= 0)
		return;
	{
		uint8_t tlv[40];
		struct tlv_writer w;

		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, WG_TAG_PUBKEY, wg_pub_raw, 32);
		wg_report_83(0x08, tlv, w.len, NULL);
		mqtt_flush_tx(online_mqtt());
	}
	pk_retry_left--;
	printf("wg: pubkey report (retry left %d)\n", pk_retry_left);
	if (pk_retry_left > 0)
		wq_schedule(&g_wq, wq_retry, 10000);
}

/* wq: 延迟启动探测 (apply 后等 wg 握手几秒) */
static void wq_probe_kick_fn(void *ctx)
{
	(void)ctx;
	wg_probe_start();
}

/* wq: 开机配置恢复 (peer 建立失败重试: DNS/拨号就绪前 wg set 会失败) */
static void wq_boot_fn(void *ctx)
{
	static int retries;

	(void)ctx;
	if (!cfg.valid)
		return;
	{
		int rc = wg_apply_conf();

		if (rc == 0) {
			printf("wg: config restored v%u\n", cfg.version);
			retries = 0;
			wq_schedule(&g_wq, wq_probe_kick, 3000);
		} else if (retries < 6) {
			retries++;
			printf("wg: apply retry %d (rc=%d)\n", retries, rc);
			wq_schedule(&g_wq, wq_boot, 10000);
		}
	}
}

/* ===== 0x13 命令入口 ===== */

/* A.10: 就绪应答模板 5D/62/63/69/6A (63+69+6A 三件套);
 * with_expire 置位 = 就绪应答 → 69 (原始租期) 必带 */
static void ack_map_result(uint64_t seq, uint8_t rc, const uint8_t *uuid,
			   uint8_t state, int with_port, int with_reason,
			   uint8_t reason, int with_expire)
{
	uint8_t tlv[64];
	struct tlv_writer w;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	if (uuid)
		tlv_add(&w, WG_TAG_UUID, uuid, 16);
	if (state)
		tlv_add_u8(&w, WG_TAG_MAP_STATE, state);
	if (with_port && map.listen_port > 0)
		tlv_add_u16be(&w, WG_TAG_FWD_PORT,
			      (uint16_t)map.listen_port);
	if (with_expire && map.lease_s > 0)
		tlv_add_u32be(&w, WG_TAG_LEASE,
			      (uint32_t)map.lease_s);
	if (with_reason && reason)
		tlv_add_u8(&w, WG_TAG_REASON, reason);
	if (with_expire)
		tlv_add_u64be(&w, WG_TAG_EXPIRE_AT,
			      map.expire_at_ms);
	proto_send_ack(seq, WG_FUNC, 0x03, rc, tlv, w.len);
}

static void wg_handle_open(uint64_t seq, const uint8_t *params, int len)
{
	const uint8_t *uuid, *tip, *port_v, *exp_v;
	const uint8_t *type_v, *lease_v;
	uint16_t uuid_l, tip_l, port_l, exp_l, type_l, lease_l;
	uint64_t now, expire;
	uint8_t map_type = WG_MAP_TYPE_WEB;
	uint64_t lease_s = WG_LEASE_DEF_S;
	struct sockaddr_in sa;
	int tfd, lfd, one = 1;
	struct timeval tv = { 3, 0 };

	if (map.active) {
		/* 同 UUID 同目标: 幂等返回当前状态 */
		if (tlv_find(params, (uint16_t)len, WG_TAG_UUID, &uuid,
			     &uuid_l) == 0 && uuid_l == 16 &&
		    memcmp(uuid, map.uuid, 16) == 0) {
			/* A.10: 幂等重开回当前端口 + 原到期时间 */
			ack_map_result(seq, PROTO_RC_OK, map.uuid, 2, 1, 0,
					0, 1);
			return;
		}
		ack_map_result(seq, PROTO_RC_BUSY, uuid, 0, 0, 1, 1, 0);
		return;
	}
	/* A.10: Tag 68 映射类型 (01 web / 02 ssh), Tag 69 租期 */
	if (tlv_find(params, (uint16_t)len, WG_TAG_MAP_TYPE, &type_v,
		     &type_l) == 0) {
		if (type_l != 1 ||
		    (type_v[0] != WG_MAP_TYPE_WEB &&
		     type_v[0] != WG_MAP_TYPE_SSH))
			goto bad_param;
		map_type = type_v[0];
	}
	if (tlv_find(params, (uint16_t)len, WG_TAG_LEASE, &lease_v,
		     &lease_l) == 0) {
		uint64_t ls = 0;
		int li;

		if (lease_l != 4)
			goto bad_param;
		for (li = 0; li < 4; li++)
			ls = (ls << 8) | lease_v[li];
		if (ls == 0 || ls > WG_LEASE_MAX_S)
			goto bad_param;
		lease_s = ls;
	}

	if (tlv_find(params, (uint16_t)len, WG_TAG_UUID, &uuid, &uuid_l) != 0 ||
	    uuid_l != 16 ||
	    tlv_find(params, (uint16_t)len, WG_TAG_EXPIRE, &exp_v,
		     &exp_l) != 0 || exp_l != 8) {
bad_param:
		proto_send_ack(seq, WG_FUNC, 0x03, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	/* A.10: SSH (68=02) 固定连自身 TCP 22, 拒绝平台目标;
	 * 网页 (68=01) 仍需 5F/60 */
	if (map_type == WG_MAP_TYPE_SSH) {
		if (tlv_find(params, (uint16_t)len, WG_TAG_TARGET_IP,
			     &tip, &tip_l) == 0 ||
		    tlv_find(params, (uint16_t)len, WG_TAG_TARGET_PORT,
			     &port_v, &port_l) == 0)
			goto bad_param;		/* SSH 带目标 → 冲突 */
		tip = NULL;
	} else {
		if (tlv_find(params, (uint16_t)len, WG_TAG_TARGET_IP, &tip,
			     &tip_l) != 0 || tip_l != 4 ||
		    tlv_find(params, (uint16_t)len, WG_TAG_TARGET_PORT,
			     &port_v, &port_l) != 0 || port_l != 2)
			goto bad_param;
	}

	/* 时钟可信 + 失效校验 (61); 失败触发平台校时自愈
	 * (GPS V 状态陈旧时间曾导致 32h 偏差 → 61 全拒) */
	if (!clk_time_valid()) {
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 7, 0);
		proto_send_time_req();
		return;
	}
	now = clk_wall_ms();
	expire = ((uint64_t)exp_v[0] << 56) | ((uint64_t)exp_v[1] << 48) |
		 ((uint64_t)exp_v[2] << 40) | ((uint64_t)exp_v[3] << 32) |
		 ((uint64_t)exp_v[4] << 24) | ((uint64_t)exp_v[5] << 16) |
		 ((uint64_t)exp_v[6] << 8) | exp_v[7];
	if (now >= expire || expire > now + 35000) {
		ack_map_result(seq, PROTO_RC_TIMEOUT, uuid, 0, 0, 1, 6, 0);
		/* 时钟偏差大概率是根因: 主动校时, 平台可立即重试 */
		proto_send_time_req();
		printf("wg: open rejected by 61, clock delta %lldms\n",
		       (long long)(now - expire));
		return;
	}

	/* 去重: 终态 (3/4/5) 窗口内 → 0B 已结束;
	 * state=2 (就绪记录) 不拦 — 重启后 map 已失, 重开合法 */
	if (dedup.state && dedup.state != 2 &&
	    memcmp(dedup.uuid, uuid, 16) == 0 &&
	    (uint64_t)time(NULL) * 1000 < dedup.keep_until_ms) {
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 0x0B, 0);
		return;
	}

	if (!cfg.valid) {
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 2, 0);
		return;
	}
	/* 目标: web=RFC1918 (拒公网/环回/组播/广播); ssh=127.0.0.1:22 */
	uint8_t tgt_ip[4] = { 127, 0, 0, 1 };
	uint16_t tgt_port = 22;

	if (map_type == WG_MAP_TYPE_WEB) {
		uint32_t ip = ((uint32_t)tip[0] << 24) |
			      ((uint32_t)tip[1] << 16) |
			      ((uint32_t)tip[2] << 8) | tip[3];

		if (tip[0] == 127 || tip[0] >= 224 || ip == 0xFFFFFFFF ||
		    (tip[0] != 10 && !(tip[0] == 172 && tip[1] >= 16 &&
				       tip[1] <= 31) &&
		     !(tip[0] == 192 && tip[1] == 168))) {
			ack_map_result(seq, PROTO_RC_PARAM, uuid, 0, 0, 1, 3, 0);
			return;
		}
		tgt_port = ((uint16_t)port_v[0] << 8) | port_v[1];
		if (tgt_port == 0) {
			ack_map_result(seq, PROTO_RC_PARAM, uuid, 0, 0, 1, 3, 0);
			return;
		}
		memcpy(tgt_ip, tip, 4);
	}

	/* 目标 TCP 可达探测 (3s) */
	tfd = socket(AF_INET, SOCK_STREAM, 0);
	if (tfd < 0) {
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 4, 0);
		return;
	}
	setsockopt(tfd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
	setsockopt(tfd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = htons(tgt_port);
	memcpy(&sa.sin_addr.s_addr, tgt_ip, 4);
	{
		int rc = connect(tfd, (struct sockaddr *)&sa, sizeof(sa));

		close(tfd);
		if (rc != 0) {
			printf("wg: target unreachable\n");
			ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 4, 0);
			return;
		}
	}

	/* 隧道监听: 绑主板隧道 IP, 动态端口 */
	lfd = socket(AF_INET, SOCK_STREAM, 0);
	if (lfd < 0) {
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 0x0A, 0);
		return;
	}
	setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
	memset(&sa, 0, sizeof(sa));
	sa.sin_family = AF_INET;
	sa.sin_port = 0;
	memcpy(&sa.sin_addr.s_addr, cfg.my_ip, 4);
	if (bind(lfd, (struct sockaddr *)&sa, sizeof(sa)) != 0 ||
	    listen(lfd, 8) != 0) {
		close(lfd);
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 2, 0);
		return;
	}
	{
		socklen_t sl = sizeof(sa);

		getsockname(lfd, (struct sockaddr *)&sa, &sl);
	}

	/* 建立映射 (A.10: 租期来自 Tag 69; 6A=墙钟绝对到期) */
	memset(&map, 0, sizeof(map));
	map.active = 1;
	map.run = 1;
	map.ready = 1;
	memcpy(map.uuid, uuid, 16);
	map.map_type = map_type;
	memcpy(map.target_ip, tgt_ip, 4);
	map.target_port = tgt_port;
	map.listen_fd = lfd;
	map.listen_port = ntohs(sa.sin_port);
	map.lease_s = lease_s;
	map.deadline_ms = sys_ms() + lease_s * 1000;
	map.expire_at_ms = now + lease_s * 1000;	/* now=wall (时钟已校验) */
	{
		int i;

		for (i = 0; i < 8; i++)
			map.conn_fd[i] = -1;
	}
	if (pthread_create(&map.lthread, NULL, listener_thread, NULL) != 0) {
		close(lfd);
		map.active = 0;
		map.ready = 0;
		ack_map_result(seq, PROTO_RC_OTHER, uuid, 0, 0, 1, 0x0A, 0);
		return;
	}

	printf("wg: map open type=%u lease=%llus port=%d target=%u.%u.%u.%u:%u\n",
	       map_type, (unsigned long long)lease_s,
	       map.listen_port, map.target_ip[0], map.target_ip[1],
	       map.target_ip[2], map.target_ip[3], map.target_port);
	/* A.10 #4: 就绪应答必带 5D + 62=02 + 63 + 6A */
	ack_map_result(seq, PROTO_RC_OK, uuid, 2, 1, 0, 0, 1);
	/* A.10: 就绪记录 (查询回 6A); 保留至 max(61 失效, 到期+60s) */
	{
		uint64_t keep = expire > map.expire_at_ms + 60000 ?
				 expire : map.expire_at_ms + 60000;

		dedup_record_ready(uuid, map.expire_at_ms,
				    map.listen_port, map.lease_s);
		dedup.keep_until_ms = keep;
		dedup_save();
	}
}

static void wg_handle_close(uint64_t seq, const uint8_t *uuid, uint16_t uuid_l)
{
	if (uuid_l != 16) {
		proto_send_ack(seq, WG_FUNC, 0x03, PROTO_RC_PARAM, NULL, 0);
		return;
	}
	if (map.active && memcmp(uuid, map.uuid, 16) == 0) {
		map_teardown(3, 0, 0);		/* 62=03 已关闭 */
		ack_map_result(seq, PROTO_RC_OK, uuid, 3, 0, 0, 0, 0);
		report_map_end(uuid, 3, 0);
		return;
	}
	/* 无记录/其他 UUID: 幂等确认已关闭, 不动当前映射 */
	ack_map_result(seq, PROTO_RC_OK, uuid, 3, 0, 0, 0, 0);
	dedup_record(uuid, 3, 0,
		     (uint64_t)time(NULL) * 1000 + 35000);
}

static void wg_handle_query(uint64_t seq, const uint8_t *params, int len)
{
	const uint8_t *qa, *uuid;
	uint16_t qa_l, uuid_l;

	if (tlv_find(params, (uint16_t)len, WG_TAG_QUERY, &qa, &qa_l) != 0 ||
	    qa_l != 1) {
		proto_send_ack(seq, WG_FUNC, 0x01, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (qa[0] == 0x03) {
		/* VPN 实时探测: 重新 ping 后应答 (挂起, wq 完成) */
		if (probe_query_seq) {
			proto_send_ack(seq, WG_FUNC, 0x01, PROTO_RC_BUSY,
				       NULL, 0);
			return;
		}
		probe_query_seq = seq;
		probe_query_ms = sys_ms();
		wg_probe_start();
		return;
	}

	if (qa[0] == 0x04) {
		uint8_t tlv[64];
		struct tlv_writer w;

		if (tlv_find(params, (uint16_t)len, WG_TAG_UUID, &uuid,
			     &uuid_l) != 0 || uuid_l != 16) {
			proto_send_ack(seq, WG_FUNC, 0x01, PROTO_RC_PARAM,
				       NULL, 0);
			return;
		}
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add_u8(&w, WG_TAG_QUERY, 4);
		tlv_add(&w, WG_TAG_UUID, uuid, 16);
		if (map.active && memcmp(uuid, map.uuid, 16) == 0) {
			/* 就绪: 4A/5D/62/63/69/6A (44B) —
			 * 69 原始租期, 6A 首次就绪时确定不重算 */
			tlv_add_u8(&w, WG_TAG_MAP_STATE,
				   map.ready ? 2 : 1);
			if (map.ready && map.listen_port > 0) {
				tlv_add_u16be(&w, WG_TAG_FWD_PORT,
					      (uint16_t)map.listen_port);
				tlv_add_u32be(&w, WG_TAG_LEASE,
					      (uint32_t)map.lease_s);
				tlv_add_u64be(&w, WG_TAG_EXPIRE_AT,
					      map.expire_at_ms);
			}
		} else if (dedup.state &&
			   memcmp(uuid, dedup.uuid, 16) == 0) {
			tlv_add_u8(&w, WG_TAG_MAP_STATE, dedup.state);
			/* A.10: 就绪记录 (含重启后) 回显同值
			 * 63/69/6A — 不重新计时 */
			if (dedup.state == 2 && dedup.listen_port > 0) {
				tlv_add_u16be(&w, WG_TAG_FWD_PORT,
					      (uint16_t)dedup.listen_port);
				tlv_add_u32be(&w, WG_TAG_LEASE,
					      (uint32_t)dedup.lease_s);
				tlv_add_u64be(&w, WG_TAG_EXPIRE_AT,
					      dedup.expire_at_ms);
			}
			if (dedup.reason)
				tlv_add_u8(&w, WG_TAG_REASON, dedup.reason);
		} else {
			tlv_add_u8(&w, WG_TAG_MAP_STATE, 0);	/* 无记录 */
		}
		proto_send_ack(seq, WG_FUNC, 0x01, PROTO_RC_OK, tlv, w.len);
		return;
	}

	/* 旧查询项 01/02: 不支持 */
	proto_send_ack(seq, WG_FUNC, 0x01, PROTO_RC_UNSUP, NULL, 0);
}

/* 02/13/02 VPN 配置应用 */
static void wg_handle_config(uint64_t seq, const uint8_t *params, int len)
{
	const uint8_t *pub, *host, *port_v, *myip, *a231ip, *ver_v;
	uint16_t pub_l, host_l, port_l, my_l, a_l, ver_l;
	struct {
		uint8_t a231_pub[32];
		char host[64];
		uint16_t port;
		uint8_t my_ip[4];
		uint8_t a231_ip[4];
		uint32_t version;
	} nw;
	uint8_t tlv[16];
	struct tlv_writer w;

	if (tlv_find(params, (uint16_t)len, WG_TAG_PUBKEY, &pub, &pub_l) != 0 ||
	    pub_l != 32 ||
	    tlv_find(params, (uint16_t)len, WG_TAG_HOST, &host, &host_l) != 0 ||
	    host_l == 0 || host_l >= sizeof(nw.host) ||
	    tlv_find(params, (uint16_t)len, WG_TAG_PORT, &port_v, &port_l) != 0 ||
	    port_l != 2 ||
	    tlv_find(params, (uint16_t)len, WG_TAG_MY_IP, &myip, &my_l) != 0 ||
	    my_l != 4 ||
	    tlv_find(params, (uint16_t)len, WG_TAG_A231_IP, &a231ip,
		     &a_l) != 0 || a_l != 4 ||
	    tlv_find(params, (uint16_t)len, WG_TAG_VER, &ver_v, &ver_l) != 0 ||
	    ver_l != 4) {
		proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	memset(&nw, 0, sizeof(nw));
	memcpy(nw.a231_pub, pub, 32);
	memcpy(nw.host, host, host_l);
	nw.host[host_l] = 0;
	nw.port = ((uint16_t)port_v[0] << 8) | port_v[1];
	memcpy(nw.my_ip, myip, 4);
	memcpy(nw.a231_ip, a231ip, 4);
	nw.version = ((uint32_t)ver_v[0] << 24) | ((uint32_t)ver_v[1] << 16) |
		     ((uint32_t)ver_v[2] << 8) | ver_v[3];
	if (nw.version == 0) {
		proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	/* 版本校验: 低版本 / 同版本不同内容 → 01; 同同 → 幂等 00 */
	if (cfg.valid) {
		if (nw.version < cfg.version ||
		    (nw.version == cfg.version &&
		     (strcmp(nw.host, cfg.host) != 0 || nw.port != cfg.port ||
		      memcmp(nw.a231_pub, cfg.a231_pub, 32) != 0 ||
		      memcmp(nw.my_ip, cfg.my_ip, 4) != 0 ||
		      memcmp(nw.a231_ip, cfg.a231_ip, 4) != 0))) {
			proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_PARAM,
				       NULL, 0);
			return;
		}
		if (nw.version == cfg.version) {
			/* 幂等: 不重建隧道 */
			tlv_writer_init(&w, tlv, sizeof(tlv));
			tlv_add_u32be(&w, WG_TAG_VER, cfg.version);
			proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_OK,
				       tlv, w.len);
			return;
		}
	}

	/* 应用: 先关映射 (不重置其计时语义 → 直接结束) */
	if (map.active)
		map_teardown(5, 0x0A, 1);	/* 释放失败, 平台重申请 */

	memcpy(&cfg, &nw, sizeof(cfg) - sizeof(int));
	cfg.valid = 1;
	wg_cfg_save();
	if (wg_apply_conf() != 0) {
		proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_OTHER, NULL, 0);
		return;
	}
	printf("wg: config applied v%u\n", cfg.version);
	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add_u32be(&w, WG_TAG_VER, cfg.version);
	proto_send_ack(seq, WG_FUNC, 0x02, PROTO_RC_OK, tlv, w.len);
	mqtt_flush_tx(online_mqtt());
	/* 应用后探测一次 → 83/07 (kick one-shot, 不动 periodic) */
	wq_schedule(&g_wq, wq_probe_kick, 3000);
}

/* 02/13/03 5E 动作 */
static void wg_handle_action(uint64_t seq, const uint8_t *params, int len)
{
	const uint8_t *act, *uuid;
	uint16_t act_l, uuid_l;

	if (tlv_find(params, (uint16_t)len, WG_TAG_ACTION, &act, &act_l) != 0 ||
	    act_l != 1) {
		proto_send_ack(seq, WG_FUNC, 0x03, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (act[0] == 0x01) {
		wg_handle_open(seq, params, len);
		return;
	}
	if (act[0] == 0x02) {
		if (tlv_find(params, (uint16_t)len, WG_TAG_UUID, &uuid,
			     &uuid_l) != 0) {
			proto_send_ack(seq, WG_FUNC, 0x03, PROTO_RC_PARAM,
				       NULL, 0);
			return;
		}
		wg_handle_close(seq, uuid, uuid_l);
		return;
	}
	if (act[0] == 0x03) {
		/* 公钥上传确认: 37 匹配则停止重试, 不回 82 */
		const uint8_t *aseq, *arc;
		uint16_t as_l, ar_l;

		if (tlv_find(params, (uint16_t)len, WG_TAG_ACK_SEQ, &aseq,
			     &as_l) == 0 && as_l == 8 &&
		    tlv_find(params, (uint16_t)len, WG_TAG_ACK_RC, &arc,
			     &ar_l) == 0 && ar_l == 1) {
			uint64_t s = be64_get(aseq);

			if (s == pk_seq) {
				pk_confirmed = 1;
				printf("wg: pubkey confirm rc=%u\n", arc[0]);
			} else {
				/* 诊断: 平台 37 与本板 pk_seq 不匹配 (语义待核对) */
				printf("wg: pubkey confirm seq mismatch: got %llu, local %llu\n",
				       (unsigned long long)s,
				       (unsigned long long)pk_seq);
			}
		}
		return;
	}
	proto_send_ack(seq, WG_FUNC, 0x03, PROTO_RC_PARAM, NULL, 0);
}

void wg_handle_cmd(uint64_t seq, uint8_t op,
		   const uint8_t *params, int param_len)
{
	switch (op) {
	case 0x01:
		wg_handle_query(seq, params, param_len);
		break;
	case 0x02:
		wg_handle_config(seq, params, param_len);
		break;
	case 0x03:
		wg_handle_action(seq, params, param_len);
		break;
	default:
		proto_send_ack(seq, WG_FUNC, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
}

/* 注册成功: 83/08 公钥上报 (新序列号) + 探测 */
void wg_on_registered(void)
{
	uint8_t tlv[40];
	struct tlv_writer w;

	if (!have_key)
		return;
	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add(&w, WG_TAG_PUBKEY, wg_pub_raw, 32);
	wg_report_83(0x08, tlv, w.len, &pk_seq);
	mqtt_flush_tx(online_mqtt());
	pk_confirmed = 0;
	pk_retry_left = 3;
	wq_schedule(&g_wq, wq_retry, 10000);
	/* 注册后更新 VPN 状态 (配置已恢复时) */
	if (cfg.valid)
		wq_schedule(&g_wq, wq_probe_kick, 3000);
}

static int wg_sysinit(void)
{
	int i;

	signal(SIGPIPE, SIG_IGN);
	pthread_mutex_init(&map.mtx, NULL);
	map.listen_fd = -1;
	for (i = 0; i < 8; i++)
		map.conn_fd[i] = -1;

	wg_key_load();
	wg_cfg_load();
	dedup_load();

	wq_retry = wq_register(&g_wq, wq_retry_fn, NULL);
	wq_expire = wq_register(&g_wq, wq_expire_fn, NULL);
	wq_probe_poll = wq_register(&g_wq, wq_probe_fn, NULL);
	wq_boot = wq_register(&g_wq, wq_boot_fn, NULL);
	wq_probe_kick = wq_register(&g_wq, wq_probe_kick_fn, NULL);
	if (wq_expire >= 0)
		wq_schedule_periodic(&g_wq, wq_expire, 1000);
	if (wq_probe_poll >= 0)
		wq_schedule_periodic(&g_wq, wq_probe_poll, 200);
	if (wq_boot >= 0)
		wq_schedule(&g_wq, wq_boot, 3000);	/* 等 wg 模块就绪 */
	printf("wg: init key=%d cfg=%d\n", have_key, cfg.valid);
	return 0;
}
initcall_app(wg_sysinit);
