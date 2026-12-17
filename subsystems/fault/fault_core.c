/* fault_core.c — 模块故障上报 (V3.1.8 增补 6.17, 0x83/0x0C)
 *
 * Episode 式: 每条故障段 = {A3 故障码, Tag16 发生时刻(首见症状),
 * A6 结束时刻(0=进行中)}。设备本地去抖 (故障 45s / 恢复 60s)。
 *
 * 存储语义 (用户约定 2026-12-17):
 *  - 在线时新故障/恢复 → 直接上报, 不落存储
 *  - 4G 不可用期间的故障段 → 逐条持久化 /etc/platform-conf/fault.state
 *    (同一故障码一次检测仅存一条, 配套参数随恢复更新该条; 多故障挨个存)
 *  - 开机注册成功后 → 按发生时刻升序逐条补发, 每条发送成功即从
 *    存储删除该条, 直至全部完毕; 失败条目保留待下次重试
 *  - 重启恢复: 暂存段照常补发; 进行中故障沿用原发生时刻
 *    (症状消失后按原起点结案, 时长跨重启精确)
 *  - 4G 模组自身故障天然覆盖 (载体即故障链路, 恢复后补发完整时段)
 *
 * 埋点: gps_pump (GPS), n32_link_ok (MCU), audio writei (喇叭),
 * intercom readi + 30min 空闲自检 (麦克风), ec200a at_cmd (4G)。 */
#include <subsystems/fault.h>
#include <subsystems/status.h>
#include <subsystems/clk_sync.h>
#include <subsystems/n32.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <pthread.h>

/* 6.17.3: 去抖建议 30~60s (故障) / 60s (恢复) */
#define FAULT_QUAL_MS	45000
#define FAULT_RECOV_MS	60000
/* GPS 无数据判故障 (串口正常时 NMEA 1Hz) */
#define FAULT_GPS_SILENT_MS 120000
/* 麦克风空闲自检周期 */
#define FAULT_MIC_TEST_MS	(30u * 60u * 1000u)
/* 暂存容量 (6.17.3 建议 32) */
#define FAULT_EP_BUF		32
/* 持久化文件 (platform-conf JFFS2 分区) */
#define FAULT_STATE_PATH	"/etc/platform-conf/fault.state"
/* 在线时暂存补发重试周期 */
#define FAULT_FLUSH_RETRY_MS	60000

struct fault_state {
	/* 埋点原始症状 (fault_set/clear 写) */
	uint8_t raw;
	uint64_t raw_since_ms;	/* raw 翻转时刻 (首见症状) */
	/* 去抖判定态 */
	uint8_t faulted;
	/* 进行中 episode 起点 (墙钟, 未校时=0) */
	uint64_t ep_start_ms;
};

static struct fault_state fs[FAULT_MAX + 1];
static pthread_mutex_t fmtx = PTHREAD_MUTEX_INITIALIZER;

/* 持久化暂存故障段: 按 (code, start) 去重 (同一检测一条),
 * 配套参数 (恢复时刻) 到达时原地更新 */
static struct {
	uint8_t code;
	uint64_t start_ms;
	uint64_t end_ms;	/* 0 = 进行中 */
} ep_list[FAULT_EP_BUF];
static int ep_cnt;

static uint64_t boot_ms;
static uint64_t next_flush_retry_ms;

/* 墙钟 (未校时 0 — 与 6.16 Tag16 约定一致) */
static uint64_t wall_ms(void)
{
	return clk_time_valid() ? clk_wall_ms() : 0;
}

/* ===== 故障段发送 ===== */
static int fault_emit(uint8_t code, uint64_t start, uint64_t end)
{
	uint8_t tlv[32];
	struct tlv_writer w;
	uint8_t b8[8];
	int i;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add_u8(&w, 0xA3, code);
	for (i = 0; i < 8; i++)
		b8[i] = (uint8_t)(start >> (56 - i * 8));
	tlv_add(&w, 0x16, b8, 8);
	for (i = 0; i < 8; i++)
		b8[i] = (uint8_t)(end >> (56 - i * 8));
	tlv_add(&w, 0xA6, b8, 8);
	/* QoS1 无业务确认 (6.17.3) */
	return status_report_ex(ST_TYPE_FAULT, tlv, w.len, 1, NULL);
}

/* 持久化: 全量重写 (≤32 行, 故障翻转时稀疏写, 无磨损顾虑) */
static void fault_save(void)
{
	FILE *f = fopen(FAULT_STATE_PATH, "w");
	int i;

	if (!f)
		return;
	for (i = 0; i < ep_cnt; i++)
		fprintf(f, "E %u %llu %llu\n", ep_list[i].code,
			(unsigned long long)ep_list[i].start_ms,
			(unsigned long long)ep_list[i].end_ms);
	fclose(f);
}

static void ep_remove(int idx)
{
	memmove(&ep_list[idx], &ep_list[idx + 1],
		(ep_cnt - idx - 1) * sizeof(ep_list[0]));
	ep_cnt--;
}

/* 存储一条: 同一故障码同一次检测 (同 start) 只存一条,
 * 配套参数 (end) 到达时更新该条; 新检测追加; 满则丢最旧 */
static void ep_store(uint8_t code, uint64_t start, uint64_t end)
{
	int i;

	for (i = 0; i < ep_cnt; i++) {
		if (ep_list[i].code == code &&
		    ep_list[i].start_ms == start) {
			ep_list[i].end_ms = end;
			fault_save();
			return;
		}
	}
	if (ep_cnt >= FAULT_EP_BUF) {
		/* 满: 丢最旧 (有界, 6.17.3 容量约定) */
		ep_remove(0);
	}
	ep_list[ep_cnt].code = code;
	ep_list[ep_cnt].start_ms = start;
	ep_list[ep_cnt].end_ms = end;
	ep_cnt++;
	fault_save();
}

/* 开机加载: 暂存段恢复; 进行中段 (end=0) 同时恢复故障态
 * (原发生时刻 + 粘性 raw — 假定仍坏, 直到子系统报健康) */
static void fault_load(void)
{
	FILE *f = fopen(FAULT_STATE_PATH, "r");
	char line[64];
	unsigned code;
	unsigned long long start, end;

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (sscanf(line, "E %u %llu %llu", &code, &start, &end) == 3 &&
		    code >= 1 && code <= FAULT_MAX &&
		    ep_cnt < FAULT_EP_BUF) {
			ep_list[ep_cnt].code = (uint8_t)code;
			ep_list[ep_cnt].start_ms = start;
			ep_list[ep_cnt].end_ms = end;
			if (end == 0) {
				fs[code].faulted = 1;
				fs[code].ep_start_ms = start;
				fs[code].raw = 1;
				fs[code].raw_since_ms = boot_ms;
			}
			ep_cnt++;
		}
	}
	fclose(f);
	fault_save();	/* 加载后重写: 掉电掉一半的行被清理 */
	if (ep_cnt)
		printf("fault: %d stored episode(s) restored\n", ep_cnt);
}

/* 在线直接上报 (不落存储); 离线持久化存储 */
static void ep_send_or_store(uint8_t code, uint64_t start, uint64_t end)
{
	if (online_get_state() == ONLINE_ONLINE &&
	    fault_emit(code, start, end) == 0) {
		mqtt_flush_tx(online_mqtt());
		return;
	}
	ep_store(code, start, end);
}

/* ===== 埋点 API (线程安全) ===== */
void fault_set(uint8_t id)
{
	if (id == 0 || id > FAULT_MAX)
		return;
	pthread_mutex_lock(&fmtx);
	if (!fs[id].raw) {
		fs[id].raw = 1;
		fs[id].raw_since_ms = sys_ms();
	}
	pthread_mutex_unlock(&fmtx);
}

void fault_clear(uint8_t id)
{
	if (id == 0 || id > FAULT_MAX)
		return;
	pthread_mutex_lock(&fmtx);
	if (fs[id].raw) {
		fs[id].raw = 0;
		fs[id].raw_since_ms = sys_ms();
	}
	pthread_mutex_unlock(&fmtx);
}

/* ===== 注册后: 补发 + 快照 (6.17.4) ===== */
/* 补发一条: 成功 → 从存储删除该条, 返回 0 (可继续);
 * 失败/不在线 → -1 (剩余保留, 等下次重试) */
static int ep_flush_one(void)
{
	if (ep_cnt == 0)
		return 0;
	if (online_get_state() != ONLINE_ONLINE)
		return -1;
	if (fault_emit(ep_list[0].code, ep_list[0].start_ms,
		       ep_list[0].end_ms) != 0)
		return -1;
	printf("fault: backlog ep code=%02x start=%llu end=%llu\n",
	       ep_list[0].code,
	       (unsigned long long)ep_list[0].start_ms,
	       (unsigned long long)ep_list[0].end_ms);
	/* 上报一条删除一条 (存储与内存同步) */
	ep_remove(0);
	fault_save();
	return 0;
}

void fault_report_online(void)
{
	int guard = FAULT_EP_BUF + 1;

	/* 注册成功后: 按序逐条补发, 每条成功即删, 直至完毕 */
	while (ep_cnt > 0 && guard-- > 0) {
		if (ep_flush_one() != 0)
			break;
		mqtt_flush_tx(online_mqtt());
	}
	/* 注册快照: A5 位图 + Tag16 */
	{
		uint8_t tlv[24];
		struct tlv_writer w;
		uint16_t bitmap = 0;
		uint8_t b8[8];
		int b;

		for (b = 1; b <= FAULT_MAX; b++)
			if (fs[b].faulted)
				bitmap |= (uint16_t)1 << (b - 1);
		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add_u16be(&w, 0xA5, bitmap);
		{
			uint64_t t = wall_ms();

			for (b = 0; b < 8; b++)
				b8[b] = (uint8_t)(t >> (56 - b * 8));
		}
		tlv_add(&w, 0x16, b8, 8);
		status_report_ex(ST_TYPE_FAULT, tlv, w.len, 1, NULL);
		mqtt_flush_tx(online_mqtt());
		printf("fault: snapshot bitmap=%04x\n", bitmap);
	}
}

/* ===== 去抖状态机 (主泵单线程) ===== */
static void fault_debounce(uint8_t id, uint64_t now)
{
	struct fault_state *f = &fs[id];

	if (!f->faulted) {
		/* 症状持续 ≥45s → 故障成立, 开段 */
		if (f->raw && now - f->raw_since_ms >= FAULT_QUAL_MS) {
			f->faulted = 1;
			f->ep_start_ms = wall_ms();
			ep_send_or_store(id, f->ep_start_ms, 0);
			printf("fault: %02x ON (start=%llu)\n", id,
			       (unsigned long long)f->ep_start_ms);
		}
	} else {
		/* 症状消失持续 ≥60s → 恢复, 结段 */
		if (!f->raw && now - f->raw_since_ms >= FAULT_RECOV_MS) {
			f->faulted = 0;
			ep_send_or_store(id, f->ep_start_ms, wall_ms());
			printf("fault: %02x OFF (start=%llu)\n", id,
			       (unsigned long long)f->ep_start_ms);
		}
	}
}

/* ===== 麦克风空闲自检 (6.17: 主动发现, 30min) ===== */
#include <tinyalsa/pcm.h>

static void mic_selftest(void)
{
	struct pcm_config cfg = {
		.channels = 2,		/* 与对讲采集一致 */
		.rate = 48000,
		.format = PCM_FORMAT_S16_LE,
		.period_size = 1024,
		.period_count = 4,
		.start_threshold = 1024,
		.stop_threshold = 4096,
	};
	struct pcm *cap;
	static int16_t buf[1024 * 2];
	int n, i, all_zero = 1;

	/* 对讲会话占用采集设备时 open 失败 → 本轮跳过 (非故障) */
	cap = pcm_open(0, 0, PCM_IN, &cfg);
	if (!pcm_is_ready(cap)) {
		pcm_close(cap);
		return;
	}
	n = pcm_readi(cap, buf, 1024);
	pcm_close(cap);
	if (n <= 0) {
		fault_set(FAULT_AIN);
		printf("fault: mic selftest read fail\n");
		return;
	}
	for (i = 0; i < n * 2; i += 16)
		if (buf[i] != 0) {
			all_zero = 0;
			break;
		}
	if (all_zero) {
		fault_set(FAULT_AIN);
		printf("fault: mic selftest all-zero\n");
	} else {
		fault_clear(FAULT_AIN);
	}
}

/* ===== pump ===== */
static void fault_pump(void)
{
	uint64_t now = sys_ms();
	static uint64_t next_mic_test_ms;
	int b;

	/* N32 链路 (复用既有 PING 机制): 60s 无 PONG → 症状 */
	if (n32_link_ok())
		fault_clear(FAULT_N32);
	else if (now - boot_ms > 90000)	/* 启动 90s 后才判 (N32 冷启) */
		fault_set(FAULT_N32);

	/* GPS: 埋点在 gps_pump (数据到达即 clear; 静默 set) */

	/* 麦克风自检 */
	if (now >= next_mic_test_ms) {
		next_mic_test_ms = now + FAULT_MIC_TEST_MS;
		mic_selftest();
	}

	/* 在线且有暂存 → 周期重试 (60s), 保证最终全部上报完毕 */
	if (ep_cnt > 0 && now >= next_flush_retry_ms) {
		int guard = FAULT_EP_BUF + 1;

		next_flush_retry_ms = now + FAULT_FLUSH_RETRY_MS;
		while (ep_cnt > 0 && guard-- > 0) {
			if (ep_flush_one() != 0)
				break;
			mqtt_flush_tx(online_mqtt());
		}
	}

	for (b = 1; b <= FAULT_MAX; b++)
		fault_debounce((uint8_t)b, now);
}

static int fault_sysinit(void)
{
	memset(fs, 0, sizeof(fs));
	boot_ms = sys_ms();
	fault_load();
	return 0;
}
initcall_app(fault_sysinit);
pumpcall(fault_pump);
