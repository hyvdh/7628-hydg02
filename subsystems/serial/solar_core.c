/* solar_core.c — 太阳能业务 1.0 (V3.1.7 6.14 重写)
 *
 * 旧版 (修订5: Tag22/2C 告警 + 低压阈值/保护) 全部移除;
 * 本版: 控制器信息查询 (6C=01) / 电源数据 (6C=02, 能力位 71 +
 * 有效位 72 + 测量项 80~96) / 周期上报 300s + 注册首报 (83/05,
 * Tag73) / 整机断电重启 (02/0E/03, Tag 77/78/79 → 7A/7B)。
 *
 * 硬件: EPEVER LS-B/VS-B/Tracer-B/Tracer-A 系 (2026-12-21 说明书),
 * RS485_CH_BATTERY 通道, 115200bps 8N1, 站号 1。
 * 寄存器映射 (说明书地址, 倍数 100 = 0.01 单位, 与协议 Tag 直接对齐):
 *   PV:  0x3100(电压) 0x3101(电流) 0x3102/03(功率L/H)
 *   负载: 0x310C(电压) 0x310D(电流) 0x310E/0F(功率L/H)
 *   温度: 0x3110(电池) 0x3111(机内)
 *   SOC:  0x311A
 *   状态: 0x3201(充电设备) 0x3202(放电设备)
 *   电池: 0x331A(电压) 0x331B/1C(电流L/H 有符号)
 *   电量: 0x3304/05(当日用电) 0x330A/0B(总用电)
 *         0x330C/0D(当日充电) 0x3312/13(总充电)
 *         0x3302(当日最高V) 0x3303(当日最低V)
 *
 * 整机断电重启: 写开关量 2 (地址 0x02, 功能码 05) → 10s → 恢复。
 * bit32 能力位默认置 1 (solar_cap_pwr=0 收回)。 */
#include <subsystems/solar.h>
#include <subsystems/rs485.h>
#include <subsystems/clk_sync.h>
#include <common/tlv.h>
#include <common/modbus_rt.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#define EPEVER_ADDR	((uint8_t)conf_get_int("solar_addr", 1))
#define SOLAR_POLL_MS	30000		/* 采集轮询 */
#define SOLAR_REPORT_MS 300000		/* 6.14.5 周期上报 300s */
#define SOLAR_PWR_OFF_MS 10000		/* 断电重启: 负载断开时长 */
#define SOLAR_STATE_PATH "/etc/platform-conf/solar.state"

/* ===== 3.3.1 首报确认跟踪: QoS1 + 0x12 确认 + 在线重传 2 次 ===== */
static struct {
	uint64_t seq;		/* 待确认序列号 (0=无) */
	uint8_t retries;
	uint64_t next_retry_ms;
	uint8_t tlv[160];	/* 重传用的完整参数区缓存 */
	int tlv_len;
} pend;

/* ===== 电源快照 (协议单位) ===== */
struct solar_snap {
	uint64_t collect_ms;	/* 采集时间 (墙钟, 未校时=0) */
	int clock_valid;
	uint8_t comm;		/* Tag70: 00未识别 01正常 02通信异常 */
	int ident_done;		/* Tag76: 首次成功读取后 1 */
	uint64_t valid;		/* Tag72: bit0~20 有效位 */
	uint16_t bat_v;		/* 80: 0.01V (0x331A) */
	uint8_t soc;		/* 81: % (0x311A) */
	uint16_t pv_v;		/* 83: 0.01V (0x3100) */
	uint32_t pv_a;		/* 84: 0.01A (0x3101) */
	uint16_t load_v;	/* 85: 0.01V (0x310C) */
	uint32_t load_a;	/* 86: 0.01A (0x310D) */
	uint32_t load_w;	/* 87: 0.01W (0x310E/0F) */
	uint8_t load_on;	/* 88: 3202 D0 */
	int16_t bat_t;		/* 89: 0.01℃ (0x3110) */
	int16_t ctl_t;		/* 8A: 0.01℃ (0x3111) */
	uint8_t chg_stage;	/* 8B: 3201 D3-D2 */
	int32_t bat_a;		/* 90: 0.01A 有符号 (0x331B/1C) */
	uint32_t pv_w;		/* 91: 0.01W (0x3102/03) */
	uint32_t chg_w;		/* 92: 0.01W (无直接地址, 由 PV 功率代) */
	/* 电量统计 (solar_cap_energy 开启时才有效位) */
	uint64_t day_load_wh;	/* 8C: Wh (0x3304/05) */
	uint64_t total_load_wh;	/* 8D: Wh (0x330A/0B) */
	uint64_t day_gen_wh;	/* 95: Wh (0x330C/0D) */
	uint64_t total_gen_wh;	/* 96: Wh (0x3312/13) */
	uint16_t day_vmax;	/* 8E: 0.01V (0x3302) */
	uint16_t day_vmin;	/* 8F: 0.01V (0x3303) */
};

static struct solar_snap snap;
static uint64_t next_poll_ms;
static uint64_t next_report_ms;
static int report_first_done;		/* 本次注册周期内首报已发 */

/* ===== 能力位图 Tag71 (bit32=整机断电) ===== */
static uint64_t solar_caps(void)
{
	uint64_t c = 0;

	c |= (1ULL << 0) | (1ULL << 1);			/* 80 V, 81 SOC */
	c |= (1ULL << 3) | (1ULL << 4);			/* 83 PV V, 84 PV I */
	c |= (1ULL << 5) | (1ULL << 6) | (1ULL << 7);	/* 85~87 负载 */
	c |= (1ULL << 8);				/* 88 负载状态 (3202 D0) */
	c |= (1ULL << 9) | (1ULL << 10);		/* 89/8A 温度 (0x3110/11) */
	c |= (1ULL << 11);				/* 8B 充电阶段 (3201 D3-D2) */
	c |= (1ULL << 16) | (1ULL << 17);		/* 90 电池电流, 91 PV功率 */
	/* bit2 (82 充电电流): 说明书无独立充电电流寄存器, 不声明 */
	/* bit18 (92 电池充电功率): 说明书无直接地址, 暂不声明 */
	if (conf_get_bool("solar_cap_energy", 0))
		c |= (1ULL << 12) | (1ULL << 13) |	/* 8C/8D 用电 */
		     (1ULL << 19) | (1ULL << 20) |	/* 95/96 发电 */
		     (1ULL << 14) | (1ULL << 15);	/* 8E/8F 当日最高/最低V */
	if (conf_get_bool("solar_cap_pwr", 1))
		c |= (1ULL << 32);			/* 整机断电重启 */
	return c;
}

/* ===== Modbus 读 ===== */
static int solar_read_regs(uint16_t start, uint16_t qty, uint16_t *regs)
{
	uint8_t req[8], resp[64];
	int req_len, resp_len;

	req_len = modbus_build_read(EPEVER_ADDR, 0x04, start, qty,
				    req, sizeof(req));
	if (req_len < 0)
		return -1;
	resp_len = rs485_modbus_txn(RS485_CH_BATTERY, req, req_len,
				    resp, sizeof(resp));
	if (resp_len <= 0)
		return -1;
	return modbus_parse_resp(resp, resp_len, EPEVER_ADDR, 0x04,
				 regs, qty, NULL);
}

/* 0x3201 D3-D2 → Tag8B 充电阶段 (00未充电/01浮充/02提升/03均衡) */
static uint8_t chg_stage_map(uint16_t st)
{
	switch ((st >> 2) & 0x03) {
	case 0: return 0x00;	/* 未充电 */
	case 1: return 0x05;	/* 浮充 */
	case 2: return 0x04;	/* 提升 */
	case 3: return 0x03;	/* 均衡 */
	default: return 0x7F;	/* 其他 */
	}
}

/* ===== 采集一轮: 按说明书地址逐组读 (6 事务, ~200ms×6) ===== */
static void solar_collect(void)
{
	uint16_t regs[8];
	uint64_t caps = solar_caps();
	int any = 0;

	snap.valid = 0;
	snap.clock_valid = clk_time_valid();
	snap.collect_ms = snap.clock_valid ? clk_wall_ms() : 0;

	/* PV: 0x3100~0x3103 (电压/电流/功率L/H, 倍数100 = 0.01V/A/W 直接) */
	if (solar_read_regs(0x3100, 4, regs) == 0) {
		snap.pv_v = regs[0];			/* Tag83: 0.01V */
		if (caps & (1ULL << 3)) snap.valid |= 1ULL << 3;
		snap.pv_a = regs[1];			/* Tag84: 0.01A */
		if (caps & (1ULL << 4)) snap.valid |= 1ULL << 4;
		snap.pv_w = ((uint32_t)regs[3] << 16) | regs[2]; /* Tag91: 0.01W */
		if (caps & (1ULL << 17)) snap.valid |= 1ULL << 17;
		any = 1;
	}

	/* 负载: 0x310C~0x310F (电压/电流/功率L/H) */
	if (solar_read_regs(0x310C, 4, regs) == 0) {
		snap.load_v = regs[0];			/* Tag85: 0.01V */
		if (caps & (1ULL << 5)) snap.valid |= 1ULL << 5;
		snap.load_a = regs[1];			/* Tag86: 0.01A */
		if (caps & (1ULL << 6)) snap.valid |= 1ULL << 6;
		snap.load_w = ((uint32_t)regs[3] << 16) | regs[2]; /* Tag87: 0.01W */
		if (caps & (1ULL << 7)) snap.valid |= 1ULL << 7;
		any = 1;
	}

	/* 温度: 0x3110~0x3111 (电池/机内, 倍数100 = 0.01℃ 有符号) */
	if (solar_read_regs(0x3110, 2, regs) == 0) {
		snap.bat_t = (int16_t)regs[0];		/* Tag89: 0.01℃ */
		if (caps & (1ULL << 9)) snap.valid |= 1ULL << 9;
		snap.ctl_t = (int16_t)regs[1];		/* Tag8A: 0.01℃ */
		if (caps & (1ULL << 10)) snap.valid |= 1ULL << 10;
		any = 1;
	}

	/* SOC: 0x311A (倍数1, 0~100%) */
	if (solar_read_regs(0x311A, 1, regs) == 0) {
		snap.soc = regs[0] <= 100 ? (uint8_t)regs[0] : 100;
		if (caps & (1ULL << 1)) snap.valid |= 1ULL << 1;
		any = 1;
	}

	/* 设备状态: 0x3201(充电) + 0x3202(放电), 2 寄存器 */
	if (solar_read_regs(0x3201, 2, regs) == 0) {
		snap.chg_stage = chg_stage_map(regs[0]);	/* Tag8B */
		if (caps & (1ULL << 11)) snap.valid |= 1ULL << 11;
		snap.load_on = (regs[1] & 0x01) ? 1 : 0;	/* Tag88: 3202 D0 */
		if (caps & (1ULL << 8)) snap.valid |= 1ULL << 8;
		any = 1;
	}

	/* 电池: 0x331A(电压) + 0x331B/1C(电流L/H 有符号) */
	if (solar_read_regs(0x331A, 3, regs) == 0) {
		snap.bat_v = regs[0];			/* Tag80: 0.01V */
		if (caps & (1ULL << 0)) snap.valid |= 1ULL << 0;
		snap.bat_a = (int32_t)(((uint32_t)regs[2] << 16) |
					regs[1]);	/* Tag90: 0.01A 有符号 */
		if (caps & (1ULL << 16)) snap.valid |= 1ULL << 16;
		any = 1;
	}

	/* 电量统计 (solar_cap_energy=1 开启, 说明书地址, 倍数100 kWh→Wh×10) */
	if (conf_get_bool("solar_cap_energy", 0)) {
		uint64_t es = 10;			/* 0.1kWh→Wh: ×10 */

		/* 当日用电: 0x3304/05 */
		if (solar_read_regs(0x3304, 2, regs) == 0) {
			snap.day_load_wh = ((uint64_t)regs[1] << 16 | regs[0]) * es;
			snap.valid |= 1ULL << 12;
			any = 1;
		}
		/* 总用电: 0x330A/0B */
		if (solar_read_regs(0x330A, 2, regs) == 0) {
			snap.total_load_wh = ((uint64_t)regs[1] << 16 | regs[0]) * es;
			snap.valid |= 1ULL << 13;
			any = 1;
		}
		/* 当日充电(发电): 0x330C/0D */
		if (solar_read_regs(0x330C, 2, regs) == 0) {
			snap.day_gen_wh = ((uint64_t)regs[1] << 16 | regs[0]) * es;
			snap.valid |= 1ULL << 19;
			any = 1;
		}
		/* 总充电(发电): 0x3312/13 */
		if (solar_read_regs(0x3312, 2, regs) == 0) {
			snap.total_gen_wh = ((uint64_t)regs[1] << 16 | regs[0]) * es;
			snap.valid |= 1ULL << 20;
			any = 1;
		}
		/* 当日最高/最低电池电压: 0x3302/0x3303 */
		if (solar_read_regs(0x3302, 2, regs) == 0) {
			snap.day_vmax = regs[0];	/* Tag8E: 0.01V */
			snap.day_vmin = regs[1];	/* Tag8F: 0.01V */
			/* bit14/15 能力位 (可选) */
			if (caps & (1ULL << 14)) snap.valid |= 1ULL << 14;
			if (caps & (1ULL << 15)) snap.valid |= 1ULL << 15;
			any = 1;
		}
	}

	snap.comm = any ? 0x01 : 0x02;
	if (any)
		snap.ident_done = 1;
	printf("solar: 1.0 collect comm=%u valid=%llxV SOC=%u%% %u.%02uV\n",
	       snap.comm, (unsigned long long)snap.valid, snap.soc,
	       snap.bat_v / 100, snap.bat_v % 100);
}

/* ===== TLV 组装 ===== */
static void add_be16(struct tlv_writer *w, uint8_t tag, uint16_t v)
{
	uint8_t b[2];

	b[0] = (uint8_t)(v >> 8);
	b[1] = (uint8_t)v;
	tlv_add(w, tag, b, 2);
}

static void add_be32(struct tlv_writer *w, uint8_t tag, uint32_t v)
{
	uint8_t b[4];
	int i;

	for (i = 0; i < 4; i++)
		b[i] = (uint8_t)(v >> (24 - i * 8));
	tlv_add(w, tag, b, 4);
}

static void add_be64(struct tlv_writer *w, uint8_t tag, uint64_t v)
{
	uint8_t b[8];
	int i;

	for (i = 0; i < 8; i++)
		b[i] = (uint8_t)(v >> (56 - i * 8));
	tlv_add(w, tag, b, 8);
}

static void add_s16(struct tlv_writer *w, uint8_t tag, int16_t v)
{
	add_be16(w, tag, (uint16_t)v);
}

/* 公共字段: 6B/6C + [上报: 73/7D] + 数据体 (70/71/72/74/75/76/16 + 有效测量项)
 * is_report=1: 83/05 主动上报 — 按 6.14.5 示例顺序在 6C 后携带 73 原因 +
 *   7D 事件时间, 74 置 bit0+bit2 (采集+事件时间有效);
 * is_report=0: 82 查询应答 — 无 73/7D, 74 仅 bit0 (6.14.3 示例);
 * 测量项按 Tag 升序 80..96 (8E/8F 位于 8D 与 90 之间) */
static void build_data_tlv(struct tlv_writer *w, uint8_t proj, int is_report,
			   uint8_t reason)
{
	uint64_t caps = solar_caps();

	tlv_add(w, 0x6B, "1.0", 3);
	tlv_add_u8(w, 0x6C, proj);
	if (is_report) {
		tlv_add_u8(w, 0x73, reason);
		add_be64(w, 0x7D, snap.collect_ms);
	}
	tlv_add_u8(w, 0x70, snap.comm);
	add_be64(w, 0x71, caps);
	add_be64(w, 0x72, snap.valid & caps);	/* 有效 ⊆ 能力 */
	tlv_add_u8(w, 0x74, (uint8_t)(snap.clock_valid ?
				       (is_report ? 0x05 : 0x01) : 0x00));
	tlv_add(w, 0x75, "00000000", 8);	/* 统计日期未确认 */
	tlv_add_u8(w, 0x76, snap.ident_done ? 0x01 : 0x00);
	add_be64(w, 0x16, snap.collect_ms);
	/* 测量项 (按有效位, Tag 升序) */
	if (snap.valid & (1ULL << 0)) add_be16(w, 0x80, snap.bat_v);
	if (snap.valid & (1ULL << 1)) tlv_add_u8(w, 0x81, snap.soc);
	if (snap.valid & (1ULL << 3)) add_be16(w, 0x83, snap.pv_v);
	if (snap.valid & (1ULL << 4)) add_be32(w, 0x84, snap.pv_a);
	if (snap.valid & (1ULL << 5)) add_be16(w, 0x85, snap.load_v);
	if (snap.valid & (1ULL << 6)) add_be32(w, 0x86, snap.load_a);
	if (snap.valid & (1ULL << 7)) add_be32(w, 0x87, snap.load_w);
	if (snap.valid & (1ULL << 8)) tlv_add_u8(w, 0x88, snap.load_on);
	if (snap.valid & (1ULL << 9)) add_s16(w, 0x89, snap.bat_t);
	if (snap.valid & (1ULL << 10)) add_s16(w, 0x8A, snap.ctl_t);
	if (snap.valid & (1ULL << 11)) tlv_add_u8(w, 0x8B, snap.chg_stage);
	if (snap.valid & (1ULL << 12)) add_be64(w, 0x8C, snap.day_load_wh);
	if (snap.valid & (1ULL << 13)) add_be64(w, 0x8D, snap.total_load_wh);
	if (snap.valid & (1ULL << 14)) add_be16(w, 0x8E, snap.day_vmax);
	if (snap.valid & (1ULL << 15)) add_be16(w, 0x8F, snap.day_vmin);
	if (snap.valid & (1ULL << 16)) add_be32(w, 0x90, (uint32_t)snap.bat_a);
	if (snap.valid & (1ULL << 17)) add_be32(w, 0x91, snap.pv_w);
	if (snap.valid & (1ULL << 18)) add_be32(w, 0x92, snap.chg_w);
	if (snap.valid & (1ULL << 19)) add_be64(w, 0x95, snap.day_gen_wh);
	if (snap.valid & (1ULL << 20)) add_be64(w, 0x96, snap.total_gen_wh);
}

/* ===== 上报: reason 73 (00周期/01首报) + 7D 快照时间 ===== */
static void solar_report(int first)
{
	uint8_t tlv[192];
	struct tlv_writer w;

	/* 6.14.5: 首报在控制器未识别时仍发送 (comm 状态 + 有效位全0);
	 * 周期上报仅在有快照时发送 (避免长期空报) */
	if (!snap.ident_done && !first)
		return;
	tlv_writer_init(&w, tlv, sizeof(tlv));
	build_data_tlv(&w, 0x02, 1, first ? 0x01 : 0x00);

	if (first) {
		/* 3.3.1: QoS1 + 确认跟踪 + 在线重传 2 次 (5s/15s) */
		status_report_ex(0x05, tlv, w.len, 1, &pend.seq);
		pend.retries = 0;
		pend.next_retry_ms = sys_ms() + 5000;
		if (w.len <= (int)sizeof(pend.tlv)) {
			memcpy(pend.tlv, tlv, w.len);
			pend.tlv_len = w.len;
		}
	} else {
		status_report_ex(0x05, tlv, w.len, 0, NULL);
	}
	mqtt_flush_tx(online_mqtt());
	printf("solar: report %s (%dB valid=%llx)\n",
	       first ? "first" : "periodic", w.len,
	       (unsigned long long)snap.valid);
}

void solar_report_first(void)
{
	report_first_done = 1;
	solar_report(1);
}

/* 0x12 业务确认 (proto.c 路由) */
void solar_on_ack(uint64_t seq)
{
	if (pend.seq == seq && seq != 0) {
		printf("solar: first report confirmed (seq %llu)\n",
		       (unsigned long long)seq);
		pend.seq = 0;
	}
}

/* 首报重传: 5s/15s 原序列号 (3.3.1 在线重传 2 次);
 * 耗尽 → 补传队列属事件链 (P3 暂缓), 丢弃并记录 */
static void solar_ack_pump(uint64_t now)
{
	if (pend.seq == 0 || now < pend.next_retry_ms)
		return;
	if (pend.retries >= 2) {
		printf("solar: first report unconfirmed, drop\n");
		pend.seq = 0;
		return;
	}
	if (online_get_state() != ONLINE_ONLINE) {
		pend.next_retry_ms = now + 30000;
		return;
	}
	{
		char topic[64];
		uint8_t msg[192];
		int off = 0;

		msg[off++] = 0x83;
		be64_put(msg + off, pend.seq);
		off += 8;
		msg[off++] = 0x05;
		be16_put(msg + off, pend.tlv_len);
		off += 2;
		memcpy(msg + off, pend.tlv, pend.tlv_len);
		off += pend.tlv_len;
		snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s",
			 online_get_cid());
		mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
		mqtt_flush_tx(online_mqtt());
	}
	pend.retries++;
	pend.next_retry_ms = now + (pend.retries == 1 ? 15000 : 60000);
	printf("solar: first report retry %u\n", pend.retries);
}

/* ===== 整机断电重启 (02/0E/03) ===== */
static struct {
	uint8_t phase;		/* 0空闲 1已应答待断 2断开中 3待恢复 */
	uint64_t t_ms;
	uint64_t task;		/* 本次任务号 (Tag78) */
	int off_fails;
} pwr;

static void pwr_state_save(uint64_t task)
{
	FILE *f = fopen(SOLAR_STATE_PATH, "w");

	if (f) {
		fprintf(f, "pwrtask=%llu\n", (unsigned long long)task);
		fclose(f);
	}
}

static int pwr_state_load(uint64_t *task)
{
	FILE *f = fopen(SOLAR_STATE_PATH, "r");
	unsigned long long v = 0;

	if (!f)
		return -1;
	{
		char line[64];

		while (fgets(line, sizeof(line), f))
			if (sscanf(line, "pwrtask=%llu", &v) == 1)
				break;
	}
	fclose(f);
	*task = v;
	return 0;
}

/* 负载输出控制: 说明书开关量地址 2 (功能码 05 写线圈, 0=关 1=开) */
static int pwr_load_ctl(int on)
{
	uint8_t req[8], resp[32];
	int req_len, resp_len;

	req_len = modbus_build_write_single(EPEVER_ADDR,
					    2,		/* 开关量地址 2 */
					    on ? 0xFF00 : 0x0000,
					    req, sizeof(req));
	if (req_len < 0)
		return -1;
	resp_len = rs485_modbus_txn(RS485_CH_BATTERY, req, req_len,
				    resp, sizeof(resp));
	return resp_len > 0 ? 0 : -1;
}

static void solar_power_pump(uint64_t now)
{
	switch (pwr.phase) {
	case 1:		/* 已应答, 等稳定后断 */
		if (now - pwr.t_ms > 1000) {
			if (pwr_load_ctl(0) == 0) {
				printf("solar: pwr cycle OFF\n");
				pwr.phase = 2;
				pwr.t_ms = now;
			} else if (++pwr.off_fails > 3) {
				printf("solar: pwr off failed, abort\n");
				pwr.phase = 0;
			}
		}
		break;
	case 2:		/* 断开保持 */
		if (now - pwr.t_ms > SOLAR_PWR_OFF_MS) {
			pwr.phase = 3;
			pwr.t_ms = now;
		}
		break;
	case 3:		/* 恢复供电 */
		if (pwr_load_ctl(1) == 0)
			printf("solar: pwr cycle ON (done)\n");
		else
			printf("solar: pwr on write failed\n");
		pwr.phase = 0;	/* 无论成败退出 (一次任务) */
		break;
	}
}

static void solar_handle_power(uint64_t seq, const uint8_t *params,
			       int param_len)
{
	const uint8_t *v6b, *v6c, *v77, *v78, *v79;
	uint16_t l6b, l6c, l77, l78, l79;
	uint8_t tlv[48];
	struct tlv_writer w;
	uint64_t task;

	/* 字段校验 */
	if (tlv_find(params, param_len, 0x6B, &v6b, &l6b) != 0 ||
	    l6b != 3 || memcmp(v6b, "1.0", 3) != 0) {
		/* 版本不支持: 82 结果 02, 7B=01 */
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, 0x6B, "1.0", 3);
		tlv_add_u8(&w, 0x6C, 0x03);
		tlv_add_u8(&w, 0x7A, 0x05);
		tlv_add_u8(&w, 0x7B, 0x01);
		proto_send_ack(seq, 0x0E, 0x03, 0x02, tlv, w.len);
		return;
	}
	if (tlv_find(params, param_len, 0x6C, &v6c, &l6c) != 0 ||
	    l6c != 1 || v6c[0] != 0x03 ||
	    tlv_find(params, param_len, 0x77, &v77, &l77) != 0 ||
	    l77 != 1 || v77[0] != 0x01 ||
	    tlv_find(params, param_len, 0x78, &v78, &l78) != 0 ||
	    l78 != 8 ||
	    tlv_find(params, param_len, 0x79, &v79, &l79) != 0 ||
	    l79 != 8) {
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, 0x6B, "1.0", 3);
		tlv_add_u8(&w, 0x6C, 0x03);
		tlv_add_u8(&w, 0x7A, 0x05);
		tlv_add_u8(&w, 0x7B, 0x02);
		proto_send_ack(seq, 0x0E, 0x03, 0x01, tlv, w.len);
		return;
	}
	task = 0;
	{
		int i;

		for (i = 0; i < 8; i++)
			task = (task << 8) | v78[i];
	}
	/* 78 与请求头序列号一致 (协议约定) */
	if (task != seq) {
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, 0x6B, "1.0", 3);
		tlv_add_u8(&w, 0x6C, 0x03);
		add_be64(&w, 0x78, task);
		tlv_add_u8(&w, 0x7A, 0x05);
		tlv_add_u8(&w, 0x7B, 0x02);
		proto_send_ack(seq, 0x0E, 0x03, 0x01, tlv, w.len);
		return;
	}
	/* 时钟可信 + 有效期 (79) */
	if (!clk_time_valid()) {
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, 0x6B, "1.0", 3);
		tlv_add_u8(&w, 0x6C, 0x03);
		add_be64(&w, 0x78, task);
		tlv_add_u8(&w, 0x7A, 0x05);
		tlv_add_u8(&w, 0x7B, 0x07);
		proto_send_ack(seq, 0x0E, 0x03, 0x7F, tlv, w.len);
		return;
	}
	{
		uint64_t exp = 0, now = clk_wall_ms();
		int i;

		for (i = 0; i < 8; i++)
			exp = (exp << 8) | v79[i];
		if (now >= exp) {
			tlv_writer_init(&w, tlv, sizeof(tlv));
			tlv_add(&w, 0x6B, "1.0", 3);
			tlv_add_u8(&w, 0x6C, 0x03);
			add_be64(&w, 0x78, task);
			tlv_add_u8(&w, 0x7A, 0x05);
			tlv_add_u8(&w, 0x7B, 0x06);
			proto_send_ack(seq, 0x0E, 0x03, 0x01, tlv, w.len);
			return;
		}
	}
	/* 幂等: 同任务号已执行 → 回已记录结果, 不重执行 */
	{
		uint64_t last = 0;

		if (pwr_state_load(&last) == 0 && last == task && pwr.phase == 0) {
			tlv_writer_init(&w, tlv, sizeof(tlv));
			tlv_add(&w, 0x6B, "1.0", 3);
			tlv_add_u8(&w, 0x6C, 0x03);
			add_be64(&w, 0x78, task);
			tlv_add_u8(&w, 0x7A, 0x01);
			tlv_add_u8(&w, 0x7B, 0x00);
			proto_send_ack(seq, 0x0E, 0x03, 0x00, tlv, w.len);
			printf("solar: pwr task dup %llu, idempotent\n",
			       (unsigned long long)task);
			return;
		}
	}
	/* 忙: 任务进行中 */
	if (pwr.phase != 0) {
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add(&w, 0x6B, "1.0", 3);
		tlv_add_u8(&w, 0x6C, 0x03);
		add_be64(&w, 0x78, task);
		tlv_add_u8(&w, 0x7A, 0x05);
		tlv_add_u8(&w, 0x7B, 0x05);
		proto_send_ack(seq, 0x0E, 0x03, 0x03, tlv, w.len);
		return;
	}
	/* 受理: 先持久化任务号 → 回 82 (7A=01) → 断电执行 */
	pwr_state_save(task);
	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add(&w, 0x6B, "1.0", 3);
	tlv_add_u8(&w, 0x6C, 0x03);
	add_be64(&w, 0x78, task);
	tlv_add_u8(&w, 0x7A, 0x01);
	tlv_add_u8(&w, 0x7B, 0x00);
	proto_send_ack(seq, 0x0E, 0x03, 0x00, tlv, w.len);
	mqtt_flush_tx(online_mqtt());
	pwr.phase = 1;
	pwr.t_ms = sys_ms();
	pwr.task = task;
	pwr.off_fails = 0;
	printf("solar: pwr cycle accepted (task %llu)\n",
	       (unsigned long long)task);
}

/* ===== 0x0E 入口 ===== */
void solar_handle_cmd(uint64_t seq, uint8_t op,
		      const uint8_t *params, int param_len)
{
	const uint8_t *v6c;
	uint16_t l6c;

	if (op == 0x01) {
		const uint8_t *v6b;
		uint16_t l6b;
		uint8_t tlv[200];
		struct tlv_writer w;

		if (tlv_find(params, param_len, 0x6B, &v6b, &l6b) != 0 ||
		    l6b != 3 || memcmp(v6b, "1.0", 3) != 0) {
			proto_send_ack(seq, 0x0E, 0x01, 0x02, NULL, 0);
			return;
		}
		if (tlv_find(params, param_len, 0x6C, &v6c, &l6c) != 0 ||
		    l6c != 1) {
			proto_send_ack(seq, 0x0E, 0x01, 0x01, NULL, 0);
			return;
		}
		tlv_writer_init(&w, tlv, sizeof(tlv));
		if (v6c[0] == 0x01) {
			/* 控制器信息: 6D/6E (conf), 17/6F, 70/71/76 */
			const char *brand = conf_get("solar_brand", "EPEVER");
			const char *model = conf_get("solar_model", "");

			tlv_add(&w, 0x6B, "1.0", 3);
			tlv_add_u8(&w, 0x6C, 0x01);
			tlv_add_str(&w, 0x6D, brand);
			tlv_add_str(&w, 0x6E, model);
			tlv_add_u8(&w, 0x17, RS485_CH_BATTERY);
			tlv_add_u8(&w, 0x6F, EPEVER_ADDR);
			tlv_add_u8(&w, 0x70, snap.comm);
			add_be64(&w, 0x71, solar_caps());
			tlv_add_u8(&w, 0x76, snap.ident_done ? 0x01 : 0x00);
			proto_send_ack(seq, 0x0E, 0x01, 0x00, tlv, w.len);
		} else if (v6c[0] == 0x02) {
			/* 电源数据快照 (build_data_tlv 内含 6B/6C,
			 * 重复添加曾致 6B 双现 — 协议同 Tag 仅一次) */
			build_data_tlv(&w, 0x02, 0, 0);
			proto_send_ack(seq, 0x0E, 0x01, 0x00, tlv, w.len);
		} else {
			proto_send_ack(seq, 0x0E, 0x01, 0x01, NULL, 0);
		}
		return;
	}
	if (op == 0x02) {
		/* V3.1.7: 太阳能无设置项 (低电压配置已移除) → 不支持 */
		proto_send_ack(seq, 0x0E, 0x02, 0x02, NULL, 0);
		return;
	}
	if (op == 0x03) {
		solar_handle_power(seq, params, param_len);
		return;
	}
	proto_send_ack(seq, 0x0E, op, 0x02, NULL, 0);
}

/* ===== pump: 采集 30s / 周期上报 300s / 确认重传 / 断电状态机 ===== */
static void solar_syspump(void)
{
	uint64_t now = sys_ms();

	solar_ack_pump(now);
	solar_power_pump(now);
	if (now >= next_poll_ms) {
		next_poll_ms = now + SOLAR_POLL_MS;
		solar_collect();
	}
	if (now >= next_report_ms) {
		next_report_ms = now + SOLAR_REPORT_MS;
		if (online_get_state() == ONLINE_ONLINE && report_first_done)
			solar_report(0);
	}
}

static int solar_sysinit(void)
{
	memset(&snap, 0, sizeof(snap));
	memset(&pend, 0, sizeof(pend));
	memset(&pwr, 0, sizeof(pwr));
	snap.comm = 0x00;		/* 未识别 */
	return 0;
}
initcall_app(solar_sysinit);
pumpcall(solar_syspump);
