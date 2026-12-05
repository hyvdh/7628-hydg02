#include <subsystems/timer.h>
#include <common/tlv.h>
#include <app/proto.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

static uint8_t tm_enabled = 1;			/* 修订5 出厂默认: 启用 */
static char tm_start[6] = "07:00";
static char tm_end[6] = "19:00";

int timer_set(uint8_t enable, const char *start, const char *end)
{
	tm_enabled = enable ? 1 : 0;
	if (start && strlen(start) == 5) snprintf(tm_start, sizeof(tm_start), "%s", start);
	if (end && strlen(end) == 5) snprintf(tm_end, sizeof(tm_end), "%s", end);
	printf("timer: %s %s-%s\n", tm_enabled ? "use" : "disableuse", tm_start, tm_end);
	return 0;
}

void timer_get(uint8_t *enable, char *start, int start_cap, char *end, int end_cap)
{
	if (enable) *enable = tm_enabled;
	if (start) snprintf(start, start_cap, "%s", tm_start);
	if (end) snprintf(end, end_cap, "%s", tm_end);
}

static int hhmm_to_min(const char *s)
{
	int h = 0, m = 0;
	char tail;

	if (sscanf(s, "%d:%d%c", &h, &m, &tail) != 2 ||
	    h < 0 || h > 23 || m < 0 || m > 59)
		return -1;		/* 非法时间串 */
	return h * 60 + m;
}

int timer_in_window(void)
{
	if (!tm_enabled) return 1;
	{
		time_t now = time(NULL) + 8 * 3600;	/* 北京时间 UTC+8 */
		struct tm tm_buf;
		struct tm *t = gmtime_r(&now, &tm_buf);
		int cur = t->tm_hour * 60 + t->tm_min;
		int s = hhmm_to_min(tm_start);
		int e = hhmm_to_min(tm_end);

		if (s < 0 || e < 0)
			return 1;	/* 配置非法: 不限制 */
		if (s < e) return cur >= s && cur < e;
		if (s > e) return cur >= s || cur < e;
		return 1;
	}
}

void timer_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
	const uint8_t *val;
	uint16_t vlen;

	if (op == 0x01) {
		uint8_t tlv[32];
		struct tlv_writer w;
		uint8_t vb[6];

		tlv_writer_init(&w, tlv, sizeof(tlv));
		tlv_add_u8(&w, 0x08, tm_enabled);
		memcpy(vb, tm_start, 5);
		tlv_add(&w, 0x09, vb, 5);
		memcpy(vb, tm_end, 5);
		tlv_add(&w, 0x0A, vb, 5);
		proto_send_ack(seq, 0x07, 0x01, 0x00, tlv, w.len);
	} else if (op == 0x02) {
		uint8_t en = tm_enabled;
		char st[8] = {0}, ed[8] = {0};

		if (tlv_find(params, param_len, 0x08, &val, &vlen) == 0 && vlen >= 1)
			en = val[0];
		if (tlv_find(params, param_len, 0x09, &val, &vlen) == 0 && vlen >= 5) {
			memcpy(st, val, 5); st[5] = 0;
			if (hhmm_to_min(st) < 0) st[0] = 0;	/* 拒绝非法时间 */
		}
		if (tlv_find(params, param_len, 0x0A, &val, &vlen) == 0 && vlen >= 5) {
			memcpy(ed, val, 5); ed[5] = 0;
			if (hhmm_to_min(ed) < 0) ed[0] = 0;
		}
		timer_set(en, st[0] ? st : NULL, ed[0] ? ed : NULL);
		proto_send_ack(seq, 0x07, 0x02, 0x00, NULL, 0);
	} else {
		proto_send_ack(seq, 0x07, op, 0x02, NULL, 0);
	}
}

static int timer_sysinit(void)
{
	return 0;
}
initcall_app(timer_sysinit);
