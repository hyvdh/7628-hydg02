/*
 * timer_core.c - 播报时间段控制 (协议修订5 6.7)
 *
 * 每日最多 8 个时间段 (Tag 0x41), 整组设置/查询, 掉电保存。
 * 出厂默认: 开启, 07:00-19:00 (北京时间 UTC+8)。
 * 含开始不含结束; 开始晚于结束 = 跨零点; 重叠拒绝 (首尾相接允许)。
 * 时钟无效 (未同步, 1970 态) 且开启限制 → 暂停依赖时间段的普通播报。
 */
#include <subsystems/timer.h>
#include <subsystems/clk_sync.h>
#include <common/tlv.h>
#include <app/proto.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

#define TM_MAX_SEGS	8

struct tm_seg {
	uint16_t start;		/* 分钟 0..1439 */
	uint16_t end;		/* 分钟 0..1439; start>end = 跨零点 */
};

static uint8_t tm_enabled = 1;			/* 出厂默认: 启用 */
static int tm_nseg = 1;
static struct tm_seg tm_seg[TM_MAX_SEGS] = {
	{ 7 * 60, 19 * 60 },			/* 07:00-19:00 */
};

/* ===== 持久化: /etc/platform-conf/timer.state ===== */
#define TM_STATE_PATH	"/etc/platform-conf/timer.state"

static void tm_state_save(void)
{
	FILE *fp;
	char buf[160];
	int off;

	fp = fopen(TM_STATE_PATH, "w");
	if (!fp)
		return;
	off = snprintf(buf, sizeof(buf), "en=%u\nn=%d\n",
		       tm_enabled, tm_nseg);
	for (int i = 0; i < tm_nseg && off < (int)sizeof(buf) - 24; i++)
		off += snprintf(buf + off, sizeof(buf) - off, "s=%u,%u\n",
				tm_seg[i].start, tm_seg[i].end);
	fwrite(buf, 1, off, fp);
	fclose(fp);
}

static void tm_state_load(void)
{
	FILE *fp;
	char line[32];
	int n = 0;
	uint8_t en = tm_enabled;
	struct tm_seg segs[TM_MAX_SEGS];
	int have_seg[TM_MAX_SEGS] = { 0 };

	fp = fopen(TM_STATE_PATH, "r");
	if (!fp)
		return;			/* 无文件: 出厂默认 */
	while (fgets(line, sizeof(line), fp)) {
		char key[8];
		unsigned v1, v2;

		if (sscanf(line, "%7[^=]=%u", key, &v1) != 2)
			continue;
		if (strcmp(key, "en") == 0) {
			en = v1 ? 1 : 0;
		} else if (strcmp(key, "n") == 0) {
			if (v1 <= TM_MAX_SEGS)
				n = (int)v1;
		} else if (strcmp(key, "s") == 0 &&
			   sscanf(line, "s=%u,%u", &v1, &v2) == 2) {
			int cnt = 0;

			for (int i = 0; i < TM_MAX_SEGS; i++)
				cnt += have_seg[i];
			if (cnt < TM_MAX_SEGS) {
				segs[cnt].start = (uint16_t)v1;
				segs[cnt].end = (uint16_t)v2;
				have_seg[cnt] = 1;
			}
		}
	}
	fclose(fp);

	/* 完整性: n 与实际段数一致才接受 */
	{
		int cnt = 0;

		for (int i = 0; i < TM_MAX_SEGS; i++)
			cnt += have_seg[i];
		if (n > 0 && cnt == n) {
			for (int i = 0; i < n; i++)
				tm_seg[i] = segs[i];
			tm_nseg = n;
			tm_enabled = en;
		}
	}
	printf("timer: restore en=%u n=%d\n", tm_enabled, tm_nseg);
}

/* ===== 校验 ===== */

static int hhmm_to_min(const char *s)
{
	int h, m;
	char tail;

	if (strlen(s) != 5 || s[2] != ':')
		return -1;
	if (sscanf(s, "%2d:%2d%c", &h, &m, &tail) != 2)
		return -1;
	if (h < 0 || h > 23 || m < 0 || m > 59)
		return -1;
	return h * 60 + m;
}

static int hhmm_to_str(int min, char *out)
{
	if (min < 0 || min >= 1440)
		return -1;
	snprintf(out, 6, "%02d:%02d", min / 60, min % 60);
	return 0;
}

/* 重叠检测: 每段拆成 [s,e) 分钟区间 (跨零点拆两段), 排序后相邻比较
 * 首尾相接 (a.end == b.start) 允许; 任何真重叠 → 拒绝 */
static int segs_overlap(const struct tm_seg *segs, int n)
{
	struct {
		uint16_t s, e;
	} iv[TM_MAX_SEGS * 2];
	int cnt = 0;

	for (int i = 0; i < n; i++) {
		if (segs[i].start < segs[i].end) {
			iv[cnt].s = segs[i].start;
			iv[cnt].e = segs[i].end;
			cnt++;
		} else {			/* 跨零点: 拆两段 */
			iv[cnt].s = segs[i].start;
			iv[cnt].e = 1440;
			cnt++;
			iv[cnt].s = 0;
			iv[cnt].e = segs[i].end;
			cnt++;
		}
	}
	/* 冒泡排序足够 (n≤16) */
	for (int i = 0; i < cnt; i++)
		for (int j = i + 1; j < cnt; j++)
			if (iv[j].s < iv[i].s) {
				uint16_t ts = iv[i].s, te = iv[i].e;

				iv[i] = iv[j];
				iv[j].s = ts;
				iv[j].e = te;
			}
	for (int i = 1; i < cnt; i++)
		if (iv[i].s < iv[i - 1].e)	/* 严格重叠 */
			return 1;
	return 0;
}

/* ===== 查询: 当前分钟是否在任一时间段内 ===== */
int timer_in_window(void)
{
	time_t now;
	struct tm tmb;
	int cur;

	if (!tm_enabled)
		return 1;			/* 关闭限制: 不检查 */

	if (!clk_time_valid()) {
		printf("timer: clock invalid, suspend time-gated play\n");
		return 0;			/* 6.7: 时钟无效暂停 */
	}

	now = time(NULL) + 8 * 3600;		/* 北京时间 UTC+8 */
	gmtime_r(&now, &tmb);
	cur = tmb.tm_hour * 60 + tmb.tm_min;

	for (int i = 0; i < tm_nseg; i++) {
		const struct tm_seg *s = &tm_seg[i];

		if (s->start < s->end) {
			if (cur >= s->start && cur < s->end)
				return 1;
		} else {			/* 跨零点 */
			if (cur >= s->start || cur < s->end)
				return 1;
		}
	}
	printf("timer: %02d:%02d out of %d segs, reject\n",
	       tmb.tm_hour, tmb.tm_min, tm_nseg);
	return 0;
}

/* ===== 0x02 / 功能码 0x07 处理 ===== */

/* op 0x02 整组设置: Tag 0x08 + Tag 0x41 必须同时携带;
 * 兼容旧 Tag 0x09/0x0A (成对转换为单段); 41 与 09/0A 同包 → 拒绝;
 * 任一字段非法 → 整组拒绝保留旧配置 */
static void tm_handle_set(uint64_t seq, const uint8_t *params, int param_len)
{
	const uint8_t *v;
	uint16_t vlen;
	uint8_t en;
	int have_en = 0, have_41 = 0, have_old = 0;
	struct tm_seg segs[TM_MAX_SEGS];
	int nseg = 0;
	char st[8] = "", ed[8] = "";

	if (!params || param_len <= 0) {
		proto_send_ack(seq, 0x07, 0x02, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (tlv_find(params, (uint16_t)param_len, 0x08, &v, &vlen) == 0 &&
	    vlen == 1 && v[0] <= 1) {
		en = v[0];
		have_en = 1;
	}

	/* Tag 0x41: N || (start5 || end5)×N */
	if (tlv_find(params, (uint16_t)param_len, 0x41, &v, &vlen) == 0) {
		int n, off;
		char hs[8], he[8];

		have_41 = 1;
		if (vlen < 1 || vlen != 1 + 10 * v[0])
			goto reject;
		n = v[0];
		if (n > TM_MAX_SEGS)
			goto reject;
		if (have_en && en == 1 && n < 1)
			goto reject;		/* 启用须 1..8 */
		off = 1;
		for (int i = 0; i < n; i++) {
			int s, e;

			memcpy(hs, v + off, 5);
			hs[5] = 0;
			memcpy(he, v + off + 5, 5);
			he[5] = 0;
			off += 10;
			s = hhmm_to_min(hs);
			e = hhmm_to_min(he);
			if (s < 0 || e < 0 || s == e)	/* 相等拒绝 */
				goto reject;
			segs[i].start = (uint16_t)s;
			segs[i].end = (uint16_t)e;
		}
		nseg = n;
	}

	/* 旧 Tag 0x09/0x0A: 成对转换单段 */
	if (tlv_find(params, (uint16_t)param_len, 0x09, &v, &vlen) == 0 &&
	    vlen >= 5) {
		memcpy(st, v, 5);
		st[5] = 0;
		have_old = 1;
	}
	if (tlv_find(params, (uint16_t)param_len, 0x0A, &v, &vlen) == 0 &&
	    vlen >= 5) {
		memcpy(ed, v, 5);
		ed[5] = 0;
	}

	if (have_41 && have_old)
		goto reject;			/* 41 与旧格式同包 → 拒绝 */

	if (!have_41 && have_old) {
		int s = hhmm_to_min(st), e = hhmm_to_min(ed);

		if (s < 0 || e < 0 || s == e)
			goto reject;
		segs[0].start = (uint16_t)s;
		segs[0].end = (uint16_t)e;
		nseg = 1;
		have_41 = 1;			/* 已转换 */
	}

	if (!have_en || !have_41)
		goto reject;			/* 整组设置: 必须同时携带 */

	/* 启用时非空 + 无重叠 */
	if (en == 1) {
		if (nseg < 1)
			goto reject;
		if (segs_overlap(segs, nseg))
			goto reject;
	}

	/* 校验全过 → 一次生效 */
	tm_enabled = en;
	tm_nseg = nseg;
	memset(tm_seg, 0, sizeof(tm_seg));
	for (int i = 0; i < nseg; i++)
		tm_seg[i] = segs[i];
	tm_state_save();
	printf("timer: set en=%u n=%d\n", tm_enabled, tm_nseg);
	proto_send_ack(seq, 0x07, 0x02, PROTO_RC_OK, NULL, 0);
	return;

reject:
	printf("timer: set rejected, keep old config\n");
	proto_send_ack(seq, 0x07, 0x02, PROTO_RC_PARAM, NULL, 0);
}

/* op 0x01 查询: 返回实际保存的 Tag 0x08 + Tag 0x41 (新格式) */
static void tm_handle_query(uint64_t seq)
{
	uint8_t tlv[96];
	struct tlv_writer w;
	uint8_t v[84];
	int off;

	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add_u8(&w, 0x08, tm_enabled);
	v[0] = (uint8_t)tm_nseg;
	off = 1;
	for (int i = 0; i < tm_nseg; i++) {
		hhmm_to_str(tm_seg[i].start, (char *)(v + off));
		off += 5;
		hhmm_to_str(tm_seg[i].end, (char *)(v + off));
		off += 5;
	}
	tlv_add(&w, 0x41, v, (uint16_t)off);
	proto_send_ack(seq, 0x07, 0x01, PROTO_RC_OK, tlv, w.len);
}

void timer_handle_cmd(uint64_t seq, uint8_t op,
		      const uint8_t *params, int param_len)
{
	switch (op) {
	case 0x01:
		tm_handle_query(seq);
		break;
	case 0x02:
		tm_handle_set(seq, params, param_len);
		break;
	default:
		proto_send_ack(seq, 0x07, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
}

/* 恢复出厂: 出厂默认 (开启 + 07:00-19:00) */
void timer_factory_reset(void)
{
	tm_enabled = 1;
	tm_nseg = 1;
	tm_seg[0].start = 7 * 60;
	tm_seg[0].end = 19 * 60;
	unlink(TM_STATE_PATH);
	printf("timer: factory reset\n");
}

static int timer_sysinit(void)
{
	tm_state_load();
	return 0;
}
initcall_app(timer_sysinit);
