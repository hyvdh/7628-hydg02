#include <subsystems/trigger.h>
#include <subsystems/n32.h>
#include <subsystems/voice_seq.h>
#include <subsystems/n32_led.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <sal/initcall.h>
#include <pal/sysio.h>

#include <stdio.h>
#include <unistd.h>
#include <string.h>

#define TRIGGER_FUNC		0x01
#define TRIGGER_OP_QUERY	0x01
#define TRIGGER_OP_SET		0x02
#define TRIGGER_OP_EXEC		0x03

#define TRIGGER_TAG_SWITCH	0x01
#define TRIGGER_TAG_MODE	0x02
#define TRIGGER_TAG_VOLUME	0x03
#define TRIGGER_TAG_ACTION_OLD	0x04	/* 旧歧义格式, 兼容保留 */
#define TRIGGER_TAG_ACTION	0x40	/* 修订5: 动作 Tag (01重启/02出厂/03手动播报) */
#define TRIGGER_TAG_COOLDOWN	0x42	/* 修订5: 冷却秒数 */
#define TRIGGER_TAG_WIN_SECS	0x43
#define TRIGGER_TAG_MAX_CNT	0x44
#define TRIGGER_TAG_RECORD	0x45	/* 修订5: 播报记录上报开关 */

#define TRIGGER_SUB_VOICE	0x01
#define TRIGGER_SUB_LED		0x02

#define TRIGGER_ACT_FIRE	0x01
#define TRIGGER_ACT_REBOOT	0x02
#define TRIGGER_ACT_RESET	0x03

#define TRIGGER_MODE_MAX	TRIGGER_RADAR
#define TRIGGER_VOLUME_MAX	10
#define TRIGGER_DEF_VOLUME	3
#define TRIGGER_LED_TEXT_BUF	256

static uint8_t trig_mode = TRIGGER_RADAR;
static uint8_t trig_voice_on = 1;
static uint8_t trig_led_on = 1;
static uint8_t trig_volume = TRIGGER_DEF_VOLUME;

void trigger_fire(uint8_t source)
{
	/* 联动序列: 雷达/手动 → voice_seq (0x11×3 + 音频 + 0x22) */
	if (source != TRIGGER_MANUAL && source != TRIGGER_RADAR)
		return;
	voice_seq_try_start(source);
}

void trigger_get_state(uint8_t *trigger_mode, uint8_t *voice_on,
		       uint8_t *led_on, uint8_t *volume)
{
	if (trigger_mode)
		*trigger_mode = trig_mode;
	if (voice_on)
		*voice_on = trig_voice_on;
	if (led_on)
		*led_on = trig_led_on;
	if (volume)
		*volume = trig_volume;
}

static void trigger_handle_query(uint64_t seq)
{
	uint8_t tlv_buf[32];
	struct tlv_writer w;
	uint8_t v[2];

	tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
	v[0] = TRIGGER_SUB_VOICE;
	v[1] = trig_voice_on;
	tlv_add(&w, TRIGGER_TAG_SWITCH, v, 2);
	v[0] = TRIGGER_SUB_LED;
	v[1] = trig_led_on;
	tlv_add(&w, TRIGGER_TAG_SWITCH, v, 2);
	tlv_add_u8(&w, TRIGGER_TAG_MODE, trig_mode);
	tlv_add_u8(&w, TRIGGER_TAG_VOLUME, trig_volume);
	{
		uint8_t cb[2];

		cb[0] = (uint8_t)(voice_seq_get_cooldown() >> 8);
		cb[1] = (uint8_t)voice_seq_get_cooldown();
		tlv_add(&w, TRIGGER_TAG_COOLDOWN, cb, 2);
	}
	tlv_add_u8(&w, TRIGGER_TAG_RECORD, voice_seq_get_record());
	proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_QUERY, PROTO_RC_OK,
		       tlv_buf, w.len);
}

struct trig_set_ctx {
	uint8_t voice_on;
	uint8_t have_voice;
	uint8_t led_on;
	uint8_t have_led;
	uint8_t mode;
	uint8_t have_mode;
	uint8_t volume;
	uint8_t have_volume;
	uint32_t cooldown;
	uint8_t have_cooldown;
	uint8_t record;
	uint8_t have_record;
	int bad;
};

static int trig_set_iter(void *ctx, uint8_t tag, const uint8_t *val, uint16_t len)
{
	struct trig_set_ctx *c = ctx;

	switch (tag) {
	case TRIGGER_TAG_SWITCH:
		if (len != 2)
			goto bad;
		if (val[0] == TRIGGER_SUB_VOICE) {
			if (val[1] > 1)
				goto bad;
			c->voice_on = val[1];
			c->have_voice = 1;
		} else if (val[0] == TRIGGER_SUB_LED) {
			if (val[1] > 1)
				goto bad;
			c->led_on = val[1];
			c->have_led = 1;
		}
		break;

	case TRIGGER_TAG_MODE:
		if (len != 1 || val[0] > TRIGGER_MODE_MAX)
			goto bad;
		c->mode = val[0];
		c->have_mode = 1;
		break;

	case TRIGGER_TAG_VOLUME:
		if (len != 1 || val[0] > TRIGGER_VOLUME_MAX)
			goto bad;
		c->volume = val[0];
		c->have_volume = 1;
		break;

	case TRIGGER_TAG_COOLDOWN:
		if (len != 2)
			goto bad;
		c->cooldown = ((uint32_t)val[0] << 8) | val[1];
		c->have_cooldown = 1;
		break;

	case TRIGGER_TAG_RECORD:
		if (len != 1 || val[0] > 1)
			goto bad;
		c->record = val[0];
		c->have_record = 1;
		break;

	default:
		break;
	}
	return 0;
bad:
	c->bad = 1;
	return 1;
}

/* ===== 设置持久化: /etc/platform-conf/trig.state =====
 * conf 框架只读, 平台设置需重启保留, 用独立状态文件承载。
 * platform-conf 分区 (mtd, JFFS2) 在 A/B 双槽之外跨槽共享,
 * init 挂载到 /etc/platform-conf 后应用才启动, OTA 后设置保留 */
#define TRIG_STATE_PATH	"/etc/platform-conf/trig.state"

static void trig_state_save(void)
{
	FILE *fp;
	char buf[128];
	int n;

	fp = fopen(TRIG_STATE_PATH, "w");
	if (!fp) {
		printf("trigger: statesavefailed\n");
		return;
	}
	n = snprintf(buf, sizeof(buf),
		     "mode=%u\nvoice=%u\nled=%u\nvol=%u\ncool=%u\nrecord=%u\n",
		     trig_mode, trig_voice_on, trig_led_on, trig_volume,
		     voice_seq_get_cooldown(), voice_seq_get_record());
	fwrite(buf, 1, n, fp);
	fclose(fp);
}

static void trig_state_load(void)
{
	FILE *fp;
	char line[32];

	fp = fopen(TRIG_STATE_PATH, "r");
	if (!fp)
		return;			/* 无状态文件: 用出厂默认 */
	while (fgets(line, sizeof(line), fp)) {
		char key[16];
		unsigned v;

		if (sscanf(line, "%15[^=]=%u", key, &v) != 2)
			continue;
		if (strcmp(key, "mode") == 0 && v <= TRIGGER_MODE_MAX)
			trig_mode = v;
		else if (strcmp(key, "voice") == 0 && v <= 1)
			trig_voice_on = v;
		else if (strcmp(key, "led") == 0 && v <= 1)
			trig_led_on = v;
		else if (strcmp(key, "vol") == 0 && v <= TRIGGER_VOLUME_MAX)
			trig_volume = v;
		else if (strcmp(key, "cool") == 0 && v <= 65535)
			voice_seq_set_cooldown(v);
		else if (strcmp(key, "record") == 0 && v <= 1)
			voice_seq_set_record(v);
	}
	fclose(fp);
	printf("trigger: staterestore mode=%u voice=%u led=%u vol=%u\n",
	       trig_mode, trig_voice_on, trig_led_on, trig_volume);
}

static void trigger_handle_set(uint64_t seq, const uint8_t *params, int param_len)
{
	struct trig_set_ctx c;

	memset(&c, 0, sizeof(c));

	if (!params && param_len > 0) {
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_SET,
			       PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (tlv_iterate(params, (uint16_t)param_len, trig_set_iter, &c) != 0 ||
	    c.bad) {
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_SET,
			       PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (c.have_voice)
		trig_voice_on = c.voice_on;
	if (c.have_led)
		trig_led_on = c.led_on;
	if (c.have_mode)
		trig_mode = c.mode;
	if (c.have_volume)
		trig_volume = c.volume;
	if (c.have_cooldown)
		voice_seq_set_cooldown(c.cooldown);
	if (c.have_record)
		voice_seq_set_record(c.record);

	printf("trigger: set mode=%u voice=%u led=%u vol=%u cooldown=%us =%u\n",
	       trig_mode, trig_voice_on, trig_led_on, trig_volume,
	       voice_seq_get_cooldown(), voice_seq_get_record());
	trig_state_save();	/* 平台设置持久化, 重启保留 */
	proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_SET, PROTO_RC_OK, NULL, 0);
}

static void trigger_do_reboot(void)
{
	printf("trigger: remotereboot\n");
	sys_run_sync((const char *const []){ "/sbin/reboot", NULL });
}

static void trigger_do_factory_reset(void)
{
	trig_mode = TRIGGER_RADAR;
	trig_voice_on = 1;
	trig_led_on = 1;
	trig_volume = TRIGGER_DEF_VOLUME;
	voice_seq_factory_reset();
	led_factory_reset();
	unlink(TRIG_STATE_PATH);	/* 恢复出厂: 清持久化设置 */
	printf("trigger: recoverfactoryset (triggermodule bit)\n");
}

static void trigger_handle_exec(uint64_t seq, const uint8_t *params, int param_len)
{
	const uint8_t *val;
	uint16_t val_len;
	uint8_t act;

	if (!params || param_len <= 0) {
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
			       PROTO_RC_PARAM, NULL, 0);
		return;
	}

	/* 修订5 6.1: 动作 Tag 0x40; 旧 0x04 兼容保留 */
	if (tlv_find(params, (uint16_t)param_len, TRIGGER_TAG_ACTION,
		     &val, &val_len) != 0 ||
	    val_len < 1) {
		if (tlv_find(params, (uint16_t)param_len,
			     TRIGGER_TAG_ACTION_OLD, &val, &val_len) != 0 ||
		    val_len < 1) {
			proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
				       PROTO_RC_PARAM, NULL, 0);
			return;
		}
	}

	act = val[0];
	switch (act) {
	case TRIGGER_ACT_FIRE:
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
			       PROTO_RC_OK, NULL, 0);
		trigger_fire(TRIGGER_MANUAL);
		break;

	case TRIGGER_ACT_REBOOT:
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
			       PROTO_RC_OK, NULL, 0);
		mqtt_flush_tx(online_mqtt());
		trigger_do_reboot();
		break;

	case TRIGGER_ACT_RESET:
		trigger_do_factory_reset();
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
			       PROTO_RC_OK, NULL, 0);
		break;

	default:
		proto_send_ack(seq, TRIGGER_FUNC, TRIGGER_OP_EXEC,
			       PROTO_RC_PARAM, NULL, 0);
		break;
	}
}

void trigger_handle_cmd(uint64_t seq, uint8_t op,
			const uint8_t *params, int param_len)
{
	switch (op) {
	case TRIGGER_OP_QUERY:
		trigger_handle_query(seq);
		break;

	case TRIGGER_OP_SET:
		trigger_handle_set(seq, params, param_len);
		break;

	case TRIGGER_OP_EXEC:
		trigger_handle_exec(seq, params, param_len);
		break;

	default:
		proto_send_ack(seq, TRIGGER_FUNC, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
}

void trigger_on_radar(uint8_t channel, uint8_t status)
{
	printf("trigger: radar ch=%u status=%u (mode=%u)\n",
	       channel, status, trig_mode);
	if (status == 0)
		return;

	trigger_fire(TRIGGER_RADAR);
}

static void n32_radar_evt(uint8_t evt_id, uint8_t seq,
			  const uint8_t *data, int data_len)
{
	(void)seq;

	if (evt_id != N32_EVT_RADAR)
		return;

	if (data_len < 2) {
		printf("trigger: radartextlengthexception\n");
		return;
	}

	trigger_on_radar(data[0], data[1]);
}

static int trigger_sysinit(void)
{
	trig_state_load();
	return n32_register_evt(N32_EVT_RADAR, n32_radar_evt);
}
initcall_core(trigger_sysinit);
