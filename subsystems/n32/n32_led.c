/*
 * n32_led.c - LED 文字显示 (V3.1.6 6.3)
 *
 * 槽位模型: 文字按槽位存 /voice-led/text/slot_N.txt (1..6, 匹配码=槽位号),
 * 与 /voice-led/audio/slot_N 音频配对; 设置槽位文字不立即显示 (雷达序列时显示)。
 * 公共配置 (开关/速度/走向/颜色) 全槽共用, 持久化 led.state。
 * 查询分流: 带 Tag 66 → 槽位文字; 空参 → 公共配置。
 */
#include <subsystems/n32_led.h>
#include <subsystems/n32.h>
#include <app/proto.h>
#include <common/tlv.h>
#include <pal/config.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <unistd.h>
#include <string.h>
#include <sys/stat.h>

#define LED_FUNC		0x03
#define LED_OP_QUERY		0x01
#define LED_OP_SET		0x02

#define LED_TAG_ONOFF		0x01
#define LED_TAG_TEXT		0x04
#define LED_TAG_SPEED		0x05
#define LED_TAG_DIR		0x06
#define LED_TAG_COLOR		0x07
#define LED_TAG_SLOT		0x66

#define LED_TEXT_BUF		256
#define LED_TEXT_MAX		252	/* N32 帧 255 - 3 参数字节 */
#define LED_N32_MAX_DATA	255
#define LED_SPEED_MAX		10
#define LED_COLOR_MAX		3
#define LED_SLOT_MAX		6	/* 与 audio 槽位一致 */

static uint8_t led_on;
static uint8_t led_dir;
static uint8_t led_speed;
static uint8_t led_color;

/* ===== 槽位文字文件: /voice-led/text/slot_N.txt ===== */

static void slot_text_path(char *buf, int sz, int slot)
{
	snprintf(buf, sz, "%s/text/slot_%d.txt",
		 conf_get("voice_dir", "/voice-led"), slot);
}

int led_send_text(const char *utf8_text, uint8_t dir, uint8_t speed, uint8_t color)
{
	uint8_t data[LED_N32_MAX_DATA];
	int text_len;

	if (!utf8_text)
		return -1;
	if (dir > LED_DIR_IMMEDIATE || speed > LED_SPEED_MAX || color > LED_COLOR_MAX)
		return -1;

	text_len = (int)strlen(utf8_text);
	if (text_len > LED_N32_MAX_DATA - 3)
		return -1;

	data[0] = dir;
	data[1] = speed;
	data[2] = color;
	if (text_len > 0)
		memcpy(data + 3, utf8_text, text_len);

	return n32_send_cmd(N32_EVT_LED, data, 3 + text_len);
}

void led_get_state(uint8_t *on_off, char *text, int text_cap,
		   uint8_t *dir, uint8_t *speed, uint8_t *color)
{
	if (on_off)
		*on_off = led_on;
	if (text && text_cap > 0)
		text[0] = '\0';		/* 槽位模型: 无全局文字 */
	if (dir)
		*dir = led_dir;
	if (speed)
		*speed = led_speed;
	if (color)
		*color = led_color;
}

/* 读槽位文字 (voice_seq 序列显示用); 0=有文字, -1=无 */
int led_slot_text_get(int slot, char *buf, int cap)
{
	char path[192];
	FILE *fp;

	if (slot < 1 || slot > LED_SLOT_MAX || !buf || cap < 2)
		return -1;
	slot_text_path(path, sizeof(path), slot);
	fp = fopen(path, "r");
	if (!fp)
		return -1;
	if (fgets(buf, cap, fp)) {
		int n = strcspn(buf, "\r\n");

		buf[n] = '\0';
		fclose(fp);
		return buf[0] ? 0 : -1;
	}
	fclose(fp);
	return -1;
}

/* ===== 公共配置持久化: /etc/platform-conf/led.state ===== */
#define LED_STATE_PATH	"/etc/platform-conf/led.state"

static void led_state_save(void)
{
	FILE *fp;

	fp = fopen(LED_STATE_PATH, "w");
	if (!fp)
		return;
	fprintf(fp, "on=%u\ndir=%u\nspeed=%u\ncolor=%u\n",
		led_on, led_dir, led_speed, led_color);
	fclose(fp);
}

static void led_state_load(void)
{
	FILE *fp;
	char line[64];

	fp = fopen(LED_STATE_PATH, "r");
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		char key[16];
		unsigned v;

		if (sscanf(line, "%15[^=]=%u", key, &v) != 2)
			continue;
		if (strcmp(key, "on") == 0 && v <= 1)
			led_on = v;
		else if (strcmp(key, "dir") == 0 && v <= LED_DIR_IMMEDIATE)
			led_dir = v;
		else if (strcmp(key, "speed") == 0 && v <= LED_SPEED_MAX)
			led_speed = v;
		else if (strcmp(key, "color") == 0 && v <= LED_COLOR_MAX)
			led_color = v;
	}
	fclose(fp);
	printf("led: staterestore on=%u dir=%u speed=%u color=%u\n",
	       led_on, led_dir, led_speed, led_color);
}

/* ===== V3.1.6 6.3 设置: 槽位文字 (66+04) / 公共配置 (01/05/06/07) ===== */

struct led_set_ctx {
	/* 槽位文字 */
	int slot;
	uint8_t have_slot;
	uint8_t text[LED_TEXT_BUF];
	uint16_t text_len;
	uint8_t have_text;
	/* 公共配置 */
	uint8_t on;
	uint8_t have_on;
	uint8_t dir;
	uint8_t have_dir;
	uint8_t speed;
	uint8_t have_speed;
	uint8_t color;
	uint8_t have_color;
	int bad;
};

static int led_set_iter(void *ctx, uint8_t tag, const uint8_t *val, uint16_t len)
{
	struct led_set_ctx *c = ctx;

	switch (tag) {
	case LED_TAG_SLOT:
		if (len != 1 || val[0] < 1 || val[0] > LED_SLOT_MAX)
			goto bad;
		c->slot = val[0];
		c->have_slot = 1;
		break;

	case LED_TAG_TEXT:
		/* 04 00 = 清除槽位文字 (Len=0 完整 TLV) */
		if (len > LED_TEXT_MAX)
			goto bad;
		memcpy(c->text, val, len);
		c->text_len = len;
		c->have_text = 1;
		break;

	case LED_TAG_ONOFF:
		/* Tag 0x01 子类型 0x02 = LED 显示开关 */
		if (len != 2 || val[0] != 0x02 || val[1] > 1)
			goto bad;
		c->on = val[1];
		c->have_on = 1;
		break;

	case LED_TAG_SPEED:
		if (len != 1 || val[0] > LED_SPEED_MAX)
			goto bad;
		c->speed = val[0];
		c->have_speed = 1;
		break;

	case LED_TAG_DIR:
		if (len != 1 || val[0] > LED_DIR_IMMEDIATE)
			goto bad;
		c->dir = val[0];
		c->have_dir = 1;
		break;

	case LED_TAG_COLOR:
		if (len != 1 || val[0] > LED_COLOR_MAX)
			goto bad;
		c->color = val[0];
		c->have_color = 1;
		break;

	default:
		break;
	}
	return 0;
bad:
	c->bad = 1;
	return 1;
}

static void led_handle_set(uint64_t seq, const uint8_t *params, int param_len)
{
	struct led_set_ctx c;

	memset(&c, 0, sizeof(c));

	if (!params || param_len <= 0) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM,
			       NULL, 0);
		return;
	}

	if (tlv_iterate(params, (uint16_t)param_len, led_set_iter, &c) != 0 ||
	    c.bad) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM,
			       NULL, 0);
		return;
	}

	if (c.have_slot) {
		/* 槽位文字设置: 66 + 04 成对; 与公共配置混传拒绝;
		 * 04 00 = 清除该槽文字 (保留同槽音频) */
		char path[192];

		if (c.have_on || c.have_speed || c.have_dir || c.have_color ||
		    !c.have_text) {
			proto_send_ack(seq, LED_FUNC, LED_OP_SET,
				       PROTO_RC_PARAM, NULL, 0);
			return;
		}
		slot_text_path(path, sizeof(path), c.slot);
		if (c.text_len == 0) {
			unlink(path);		/* 清除文字 */
			printf("led: slot %d text cleared (audio kept)\n",
			       c.slot);
		} else {
			FILE *fp = fopen(path, "w");

			if (!fp) {
				proto_send_ack(seq, LED_FUNC, LED_OP_SET,
					       PROTO_RC_OTHER, NULL, 0);
				return;
			}
			fwrite(c.text, 1, c.text_len, fp);
			fputc('\n', fp);
			fclose(fp);
			printf("led: slot %d text saved (%uB)\n",
			       c.slot, c.text_len);
		}
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_OK,
			       NULL, 0);
		return;
	}

	/* 公共配置设置: 01(子02)/05/06/07 任意组合, 不得带 04 */
	if (c.have_text) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM,
			       NULL, 0);
		return;
	}
	if (!c.have_on && !c.have_speed && !c.have_dir && !c.have_color) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM,
			       NULL, 0);
		return;
	}

	if (c.have_on)
		led_on = c.on;
	if (c.have_speed)
		led_speed = c.speed;
	if (c.have_dir)
		led_dir = c.dir;
	if (c.have_color)
		led_color = c.color;

	printf("led: public set on=%u dir=%u speed=%u color=%u\n",
	       led_on, led_dir, led_speed, led_color);
	led_state_save();
	proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_OK, NULL, 0);
}

/* ===== 查询: 带 66 → 槽位文字; 空参 → 公共配置 ===== */

static void led_handle_query(uint64_t seq, const uint8_t *params, int param_len)
{
	uint8_t tlv_buf[LED_TEXT_BUF + 16];
	struct tlv_writer w;

	if (params && param_len > 0) {
		const uint8_t *v;
		uint16_t vl;
		int slot;
		char path[192], text[LED_TEXT_BUF];
		FILE *fp;

		if (tlv_find(params, (uint16_t)param_len, LED_TAG_SLOT,
			     &v, &vl) != 0 || vl != 1 ||
		    v[0] < 1 || v[0] > LED_SLOT_MAX) {
			proto_send_ack(seq, LED_FUNC, LED_OP_QUERY,
				       PROTO_RC_PARAM, NULL, 0);
			return;
		}
		slot = v[0];
		slot_text_path(path, sizeof(path), slot);
		text[0] = '\0';
		fp = fopen(path, "r");
		if (fp) {
			if (fgets(text, sizeof(text), fp)) {
				int n = strcspn(text, "\r\n");

				text[n] = '\0';
			}
			fclose(fp);
		}
		tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
		tlv_add_u8(&w, LED_TAG_SLOT, (uint8_t)slot);
		tlv_add_str(&w, LED_TAG_TEXT, text);	/* 空槽 → 04 00 */
		proto_send_ack(seq, LED_FUNC, LED_OP_QUERY, PROTO_RC_OK,
			       tlv_buf, w.len);
		return;
	}

	/* 空参: 公共配置四项 */
	{
		uint8_t sw[2];

		tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
		sw[0] = 0x02;			/* 子类型: LED 显示开关 */
		sw[1] = led_on;
		tlv_add(&w, LED_TAG_ONOFF, sw, 2);
		tlv_add_u8(&w, LED_TAG_SPEED, led_speed);
		tlv_add_u8(&w, LED_TAG_DIR, led_dir);
		tlv_add_u8(&w, LED_TAG_COLOR, led_color);
		proto_send_ack(seq, LED_FUNC, LED_OP_QUERY, PROTO_RC_OK,
			       tlv_buf, w.len);
	}
}

void led_handle_cmd(uint64_t seq, uint8_t op,
		    const uint8_t *params, int param_len)
{
	switch (op) {
	case LED_OP_QUERY:
		led_handle_query(seq, params, param_len);
		break;

	case LED_OP_SET:
		led_handle_set(seq, params, param_len);
		break;

	default:
		proto_send_ack(seq, LED_FUNC, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
}

/* 恢复出厂: 公共配置复位 + 清槽位文字 (音频由 audio 侧清理) */
void led_factory_reset(void)
{
	char path[192];
	int i;

	led_on = 0;
	led_dir = 0;
	led_speed = 0;
	led_color = 0;
	unlink(LED_STATE_PATH);
	for (i = 1; i <= LED_SLOT_MAX; i++) {
		slot_text_path(path, sizeof(path), i);
		unlink(path);
	}
	printf("led: recoverfactoryset (led bit)\n");
}

static void led_n32_resp(uint8_t evt_id, uint8_t seq,
			 const uint8_t *data, int data_len)
{
	uint8_t rc;

	(void)seq;

	if (evt_id != N32_EVT_LED)
		return;

	if (data_len < 1) {
		printf("led: N32 acklengthexception\n");
		return;
	}

	rc = data[0];
	if (rc != N32_LED_RC_OK)
		printf("led: N32 rejected rc=%02x\n", rc);
}

static int led_sysinit(void)
{
	char dir[192];

	snprintf(dir, sizeof(dir), "%s/text",
		 conf_get("voice_dir", "/voice-led"));
	mkdir(dir, 0755);
	led_state_load();
	return n32_register_evt(N32_EVT_LED, led_n32_resp);
}
initcall_app(led_sysinit);
