/* collect_core.c — RS485 / Modbus 定时采集 (V3.1.8 6.16, 功能 0x14)
 *
 * 任务: Tag98 ID + 9A 业务编码 + 9B 通道 + 9C 间隔秒 + 9E 只读
 * RTU 帧 (固定 8B, 功能码 01~04)。持久化 platform-conf;
 * 新增幂等 (同 ID 同配置成功 / 异配置冲突 A1=03 / 已删 ID A1=04),
 * 删除持久化标记 (重复删除成功); 采样序号 9F 持久化预留区间,
 * 掉电不回退。调度与 6.8 透传共用串口 (主泵串行, 每 tick 一笔)。
 * 结果: 83/0B (98/9A/9F/16/A0, 成功/异常带 9E 完整响应)。
 * 断网: 每任务仅保留最新一条, 重注册后补报。 */
#include <subsystems/collect.h>
#include <subsystems/rs485.h>
#include <subsystems/clk_sync.h>
#include <subsystems/status.h>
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
#include <ctype.h>

#define COLLECT_TASKS_MAX	16
#define COLLECT_PATH	"/etc/platform-conf/collect.tasks"
#define SEQ_RESERVE	4096	/* 采样序号掉电预留区间 */

struct collect_task {
	uint64_t id;
	char code[33];
	uint8_t ch;
	uint32_t interval_s;
	uint8_t rtu[8];		/* 请求帧固定 8B */
	uint64_t next_run_ms;
	/* 最新结果 (补报用) */
	int has_last;
	uint8_t last_a0;
	uint8_t last_resp[264];
	int last_resp_len;
	uint64_t last_seq;	/* 9F */
	uint64_t last_time_ms;	/* 16 (墙钟, 未校时 0) */
};

static struct collect_task tasks[COLLECT_TASKS_MAX];
static int n_tasks;
static uint64_t deleted_ids[COLLECT_TASKS_MAX * 2];	/* 持久化删除标记 */
static int n_deleted;
static uint64_t seq_reserved_end;	/* 序号预留区间终点 */

static void tasks_sort(void);
static uint64_t next_sample_seq = 1;
static uint64_t boot_ms;

/* ===== 持久化 ===== */
static void collect_save(void)
{
	FILE *f = fopen(COLLECT_PATH, "w");
	int i;

	if (!f) {
		printf("collect: save failed\n");
		return;
	}
	fprintf(f, "R %llu\n", (unsigned long long)seq_reserved_end);
	for (i = 0; i < n_deleted; i++)
		fprintf(f, "D %llu\n", (unsigned long long)deleted_ids[i]);
	for (i = 0; i < n_tasks; i++) {
		int j;

		fprintf(f, "T %llu %s %u %u ",
			(unsigned long long)tasks[i].id, tasks[i].code,
			tasks[i].ch, tasks[i].interval_s);
		for (j = 0; j < 8; j++)
			fprintf(f, "%02x", tasks[i].rtu[j]);
		fprintf(f, "\n");
	}
	fclose(f);
}

static int hexval(char c)
{
	if (c >= '0' && c <= '9') return c - '0';
	if (c >= 'a' && c <= 'f') return c - 'a' + 10;
	if (c >= 'A' && c <= 'F') return c - 'A' + 10;
	return -1;
}

static int parse_hex(const char *s, uint8_t *out, int cap)
{
	int n = 0;

	while (s[0] && s[1]) {
		int h = hexval(s[0]), l = hexval(s[1]);

		if (h < 0 || l < 0 || n >= cap)
			return -1;
		out[n++] = (uint8_t)(h << 4 | l);
		s += 2;
	}
	return (s[0] == 0) ? n : -1;
}

static void collect_load(void)
{
	FILE *f = fopen(COLLECT_PATH, "r");
	char line[160];

	if (!f)
		return;
	while (fgets(line, sizeof(line), f)) {
		if (strncmp(line, "R ", 2) == 0) {
			next_sample_seq = strtoull(line + 2, NULL, 0);
			if (next_sample_seq == 0)
				next_sample_seq = 1;
			seq_reserved_end = next_sample_seq + SEQ_RESERVE;
			continue;
		}
		if (strncmp(line, "D ", 2) == 0 &&
		    n_deleted < (int)(sizeof(deleted_ids) / sizeof(deleted_ids[0]))) {
			deleted_ids[n_deleted++] = strtoull(line + 2, NULL, 0);
			continue;
		}
		if (strncmp(line, "T ", 2) == 0 && n_tasks < COLLECT_TASKS_MAX) {
			unsigned long long id;
			char code[40];
			unsigned ch, itv;
			char hex[32];
			uint8_t rtu[8];
			int rt, n;

			if (sscanf(line, "T %llu %39s %u %u %31s",
				   &id, code, &ch, &itv, hex) == 5 &&
			    id != 0 && strlen(code) <= 32 && ch < 4 &&
			    itv > 0 && (rt = parse_hex(hex, rtu, 8)) == 8) {
				struct collect_task *t = &tasks[n_tasks++];

				memset(t, 0, sizeof(*t));
				t->id = id;
				strcpy(t->code, code);
				t->ch = (uint8_t)ch;
				t->interval_s = itv;
				memcpy(t->rtu, rtu, 8);
				t->next_run_ms = 0;	/* 保存后重计时 */
			}
			(void)n;
		}
	}
	fclose(f);
}

/* 启动/区间耗尽时推进序号预留终点并持久化 (掉电不回退) */
static void collect_boot_reserve(void)
{
	if (seq_reserved_end <= next_sample_seq) {
		seq_reserved_end = next_sample_seq + SEQ_RESERVE;
		collect_save();
	}
}

/* ===== RTU 请求校验 (6.16: 固定 8B, 功能 01~04, 量程限制) ===== */
static int rtu_req_valid(const uint8_t *f)
{
	uint16_t addr, qty, crc;
	uint8_t fc = f[1];

	if (f[0] < 1 || f[0] > 247)		/* 站号 1~247 */
		return 0;
	if (fc < 1 || fc > 4)			/* 只读功能码 */
		return 0;
	addr = (uint16_t)((f[2] << 8) | f[3]);
	qty = (uint16_t)((f[4] << 8) | f[5]);
	crc = modbus_crc16(f, 6);
	if (f[6] != (uint8_t)crc || f[7] != (uint8_t)(crc >> 8))
		return 0;
	if (qty < 1)
		return 0;
	if (fc <= 2 && qty > 2000)		/* 位读最多 2000 */
		return 0;
	if (fc >= 3 && qty > 125)		/* 寄存器读最多 125 */
		return 0;
	if ((uint32_t)addr + qty > 0x10000)
		return 0;
	return 1;
}

/* 响应校验: 站号/功能码匹配 + CRC + 长度一致
 * 返回: 0 成功 / 1 超时 / 2 CRC 错 / 3 Modbus 异常 / 4 不匹配 */
static int rtu_resp_check(const uint8_t *req, const uint8_t *resp,
			  int resp_len)
{
	uint16_t crc, qty, expect;
	uint8_t fc = req[1];

	if (resp_len <= 0)
		return 1;
	if (resp[0] != req[0])
		return 4;
	if (resp[1] == (fc | 0x80)) {
		if (resp_len != 5)
			return 4;
		crc = modbus_crc16(resp, 3);
		if (resp[3] != (uint8_t)crc || resp[4] != (uint8_t)(crc >> 8))
			return 2;
		return 3;			/* 异常响应 (含异常码) */
	}
	if (resp[1] != fc)
		return 4;
	crc = modbus_crc16(resp, resp_len - 2);
	if (resp[resp_len - 2] != (uint8_t)crc ||
	    resp[resp_len - 1] != (uint8_t)(crc >> 8))
		return 2;
	qty = (uint16_t)((req[4] << 8) | req[5]);
	expect = fc <= 2 ? (uint16_t)((qty + 7) / 8) : (uint16_t)(qty * 2);
	if (resp_len != 3 + expect + 2 || resp[2] != expect)
		return 4;
	return 0;
}

/* 按 ID 升序排序 (查询 A2 列表要求升序) */
static void tasks_sort(void)
{
	int i, j;

	for (i = 1; i < n_tasks; i++)
		for (j = i; j > 0 && tasks[j - 1].id > tasks[j].id; j--) {
			struct collect_task tmp = tasks[j - 1];

			tasks[j - 1] = tasks[j];
			tasks[j] = tmp;
		}
}

/* ===== 任务查找 ===== */
static int task_find(uint64_t id)
{
	int i;

	for (i = 0; i < n_tasks; i++)
		if (tasks[i].id == id)
			return i;
	return -1;
}

/* ===== 结果上报 (83/0B) ===== */
static void collect_report(const struct collect_task *t)
{
	uint8_t tlv[320];
	struct tlv_writer w;
	uint8_t b8[8];
	int i;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	b8[0] = (uint8_t)(t->id >> 56);
	b8[1] = (uint8_t)(t->id >> 48);
	b8[2] = (uint8_t)(t->id >> 40);
	b8[3] = (uint8_t)(t->id >> 32);
	b8[4] = (uint8_t)(t->id >> 24);
	b8[5] = (uint8_t)(t->id >> 16);
	b8[6] = (uint8_t)(t->id >> 8);
	b8[7] = (uint8_t)t->id;
	tlv_add(&w, 0x98, b8, 8);
	tlv_add_str(&w, 0x9A, t->code);
	for (i = 0; i < 8; i++)
		b8[i] = (uint8_t)(t->last_seq >> (56 - i * 8));
	tlv_add(&w, 0x9F, b8, 8);
	for (i = 0; i < 8; i++)
		b8[i] = (uint8_t)(t->last_time_ms >> (56 - i * 8));
	tlv_add(&w, 0x16, b8, 8);
	tlv_add_u8(&w, 0xA0, t->last_a0);
	if ((t->last_a0 == 0 || t->last_a0 == 3) && t->last_resp_len > 0)
		tlv_add(&w, 0x9E, t->last_resp, t->last_resp_len);
	/* 6.16.3: QoS1, 无业务确认 */
	status_report_ex(0x0B, tlv, w.len, 1, NULL);
}

/* ===== 调度: 每 tick 最多执行一笔 (与 6.8 共用串行泵) ===== */
static void collect_exec(struct collect_task *t)
{
	uint8_t resp[264];
	int resp_len, rc;

	t->last_seq = next_sample_seq++;
	if (next_sample_seq + 64 >= seq_reserved_end)
		collect_boot_reserve();	/* 接近区间终点: 续留一次 */
	resp_len = rs485_modbus_txn(t->ch, t->rtu, 8, resp, sizeof(resp));
	rc = rtu_resp_check(t->rtu, resp, resp_len);

	t->has_last = 1;
	t->last_a0 = (uint8_t)rc;
	t->last_resp_len = 0;
	if ((rc == 0 || rc == 3) && resp_len > 0 && resp_len <= 260) {
		memcpy(t->last_resp, resp, resp_len);
		t->last_resp_len = resp_len;
	}
	t->last_time_ms = clk_time_valid() ? clk_wall_ms() : 0;
	collect_report(t);
	mqtt_flush_tx(online_mqtt());
	printf("collect: task %llu (%s) A0=%u resp=%dB\n",
	       (unsigned long long)t->id, t->code, rc, resp_len);
}

static void collect_pump(void)
{
	uint64_t now = sys_ms();
	int i;

	for (i = 0; i < n_tasks; i++) {
		struct collect_task *t = &tasks[i];

		if (t->next_run_ms == 0)
			t->next_run_ms = boot_ms + (uint64_t)t->interval_s * 1000;
		if (now >= t->next_run_ms) {
			/* 错过的周期跳过 (6.16.1); 每 tick 一笔 */
			while (t->next_run_ms <= now)
				t->next_run_ms += (uint64_t)t->interval_s * 1000;
			collect_exec(t);
			return;
		}
	}
}

/* 注册后补报: 每任务最新一条 (沿用 9F/16, 新外层序列号) */
void collect_report_backlog(void)
{
	int i, n = 0;

	for (i = 0; i < n_tasks; i++) {
		if (tasks[i].has_last) {
			collect_report(&tasks[i]);
			n++;
		}
	}
	if (n) {
		mqtt_flush_tx(online_mqtt());
		printf("collect: backlog %u task(s)\n", n);
	}
}

/* ===== 0x14 命令 ===== */
static void reply_err(uint64_t seq, uint8_t op, int rc, uint8_t a1,
		      uint64_t id)
{
	uint8_t tlv[24];
	struct tlv_writer w;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	if (id) {
		uint8_t b8[8];
		int i;

		for (i = 0; i < 8; i++)
			b8[i] = (uint8_t)(id >> (56 - i * 8));
		tlv_add(&w, 0x98, b8, 8);
	}
	if (a1)
		tlv_add_u8(&w, 0xA1, a1);
	proto_send_ack(seq, 0x14, op, (uint8_t)rc, tlv, w.len);
}

static void collect_query(uint64_t seq)
{
	uint8_t tlv[1130];
	struct tlv_writer w;
	uint8_t inner[64];
	int i, ok = 1;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	/* A2 项: 内嵌 98/9A/9B/9C/9E, 任务 ID 升序 */
	for (i = 0; i < n_tasks && ok; i++) {
		struct tlv_writer iw;
		uint8_t b8[8];
		int k;
		b8[0] = (uint8_t)(tasks[i].id >> 56);
		b8[1] = (uint8_t)(tasks[i].id >> 48);
		b8[2] = (uint8_t)(tasks[i].id >> 40);
		b8[3] = (uint8_t)(tasks[i].id >> 32);
		b8[4] = (uint8_t)(tasks[i].id >> 24);
		b8[5] = (uint8_t)(tasks[i].id >> 16);
		b8[6] = (uint8_t)(tasks[i].id >> 8);
		b8[7] = (uint8_t)tasks[i].id;
		tlv_writer_init(&iw, inner, sizeof(inner));
		tlv_add(&iw, 0x98, b8, 8);
		tlv_add_str(&iw, 0x9A, tasks[i].code);
		tlv_add_u8(&iw, 0x9B, tasks[i].ch);
		{
			uint8_t b4[4];
			uint32_t v = tasks[i].interval_s;

			for (k = 0; k < 4; k++)
				b4[k] = (uint8_t)(v >> (24 - k * 8));
			tlv_add(&iw, 0x9C, b4, 4);
		}
		tlv_add(&iw, 0x9E, tasks[i].rtu, 8);
		ok = tlv_add(&w, 0xA2, inner, iw.len) == 0;
	}
	if (!ok) {
		reply_err(seq, 0x01, 0x7F, 0x07, 0);
		return;
	}
	proto_send_ack(seq, 0x14, 0x01, 0x00, tlv, w.len);
}

static void collect_add(uint64_t seq, const uint8_t *params, int plen)
{
	const uint8_t *v98, *v9a, *v9b, *v9c, *v9e;
	uint16_t l98, l9a, l9b, l9c, l9e;
	uint64_t id = 0;
	uint32_t itv;
	uint8_t ch;
	struct collect_task *t;
	int i;

	if (tlv_find(params, plen, 0x98, &v98, &l98) != 0 || l98 != 8 ||
	    tlv_find(params, plen, 0x9A, &v9a, &l9a) != 0 ||
	    l9a < 1 || l9a > 32 ||
	    tlv_find(params, plen, 0x9B, &v9b, &l9b) != 0 || l9b != 1 ||
	    tlv_find(params, plen, 0x9C, &v9c, &l9c) != 0 || l9c != 4 ||
	    tlv_find(params, plen, 0x9E, &v9e, &l9e) != 0 || l9e != 8) {
		reply_err(seq, 0x02, 0x01, 0x01, 0);
		return;
	}
	for (i = 0; i < 8; i++)
		id = (id << 8) | v98[i];
	ch = v9b[0];
	itv = ((uint32_t)v9c[0] << 24) | ((uint32_t)v9c[1] << 16) |
	      ((uint32_t)v9c[2] << 8) | v9c[3];
	/* 业务编码字符集: 字母/数字/下划线/连字符 */
	for (i = 0; i < (int)l9a; i++) {
		if (!isalnum(v9a[i]) && v9a[i] != '_' && v9a[i] != '-') {
			reply_err(seq, 0x02, 0x01, 0x01, id);
			return;
		}
	}
	if (id == 0 || ch >= 4 || itv == 0 || !rtu_req_valid(v9e)) {
		reply_err(seq, 0x02, 0x01, 0x01, id);
		return;
	}
	/* 已删除的 ID 拒绝新增 (6.16.2 A1=04) */
	for (i = 0; i < n_deleted; i++)
		if (deleted_ids[i] == id) {
			reply_err(seq, 0x02, 0x01, 0x04, id);
			return;
		}
	/* 幂等: 同 ID 同配置 → 成功; 异配置 → A1=03 */
	{
		int idx = task_find(id);

		if (idx >= 0) {
			if (tasks[idx].ch == ch &&
			    tasks[idx].interval_s == itv &&
			    memcmp(tasks[idx].rtu, v9e, 8) == 0 &&
			    strlen(tasks[idx].code) == l9a &&
			    memcmp(tasks[idx].code, v9a, l9a) == 0) {
				reply_err(seq, 0x02, 0x00, 0, id);
				return;
			}
			reply_err(seq, 0x02, 0x01, 0x03, id);
			return;
		}
	}
	if (n_tasks >= COLLECT_TASKS_MAX) {
		reply_err(seq, 0x02, 0x03, 0x05, id);	/* 容量/忙 */
		return;
	}
	t = &tasks[n_tasks++];
	memset(t, 0, sizeof(*t));
	t->id = id;
	memcpy(t->code, v9a, l9a);
	t->code[l9a] = 0;
	t->ch = ch;
	t->interval_s = itv;
	memcpy(t->rtu, v9e, 8);
	t->next_run_ms = sys_ms() + (uint64_t)itv * 1000;	/* 完整间隔后首执行 */
	collect_save();
	reply_err(seq, 0x02, 0x00, 0, id);
	printf("collect: add task %llu (%s ch%u %us)\n",
	       (unsigned long long)id, t->code, ch, itv);
}

static void collect_del(uint64_t seq, const uint8_t *params, int plen)
{
	const uint8_t *v98;
	uint16_t l98;
	uint64_t id = 0;
	int i;

	if (tlv_find(params, plen, 0x98, &v98, &l98) != 0 || l98 != 8) {
		reply_err(seq, 0x03, 0x01, 0x01, 0);
		return;
	}
	for (i = 0; i < 8; i++)
		id = (id << 8) | v98[i];
	{
		int idx = task_find(id);

		if (idx >= 0) {
			/* 取消调度, 丢弃待补报结果 */
			memmove(&tasks[idx], &tasks[idx + 1],
				(n_tasks - idx - 1) * sizeof(tasks[0]));
			n_tasks--;
		}
	}
	/* 6.16.1: 删除标记持久化 — 已删 ID 拒绝重加 (A1=04) */
	if (n_deleted < (int)(sizeof(deleted_ids) / sizeof(deleted_ids[0])))
		deleted_ids[n_deleted++] = id;
	collect_save();
	tasks_sort();
	reply_err(seq, 0x03, 0x00, 0, id);
	printf("collect: del task %llu\n", (unsigned long long)id);
}

void collect_handle_cmd(uint64_t seq, uint8_t op,
			const uint8_t *params, int param_len)
{
	switch (op) {
	case 0x01:
		collect_query(seq);
		break;
	case 0x02:
		collect_add(seq, params, param_len);
		break;
	case 0x03:
		collect_del(seq, params, param_len);
		break;
	default:
		proto_send_ack(seq, 0x14, op, 0x02, NULL, 0);
	}
}

/* ===== init ===== */
static int collect_sysinit(void)
{
	boot_ms = sys_ms();
	collect_load();
	tasks_sort();
	collect_boot_reserve();
	if (n_tasks)
		printf("collect: %d task(s) restored\n", n_tasks);
	return 0;
}
initcall_app(collect_sysinit);
pumpcall(collect_pump);
