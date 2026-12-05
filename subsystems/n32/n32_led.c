#include <subsystems/n32_led.h>
#include <subsystems/n32.h>
#include <app/proto.h>
#include <common/tlv.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <unistd.h>
#include <string.h>

#define LED_FUNC		0x03
#define LED_OP_QUERY		0x01
#define LED_OP_SET		0x02

#define LED_TAG_ONOFF		0x01
#define LED_TAG_TEXT		0x04
#define LED_TAG_SPEED		0x05
#define LED_TAG_DIR		0x06
#define LED_TAG_COLOR		0x07

#define LED_TEXT_BUF		256
#define LED_TEXT_MAX		240
#define LED_N32_MAX_DATA	255
#define LED_SPEED_MAX		10
#define LED_COLOR_MAX		3

static uint8_t led_on;
static char led_text[LED_TEXT_BUF];
static uint8_t led_dir;
static uint8_t led_speed;
static uint8_t led_color;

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
	if (text && text_cap > 0) {
		strncpy(text, led_text, text_cap - 1);
		text[text_cap - 1] = '\0';
	}
	if (dir)
		*dir = led_dir;
	if (speed)
		*speed = led_speed;
	if (color)
		*color = led_color;
}

struct led_set_ctx {
	uint8_t on;
	uint8_t have_on;
	char text[LED_TEXT_BUF];
	uint16_t text_len;
	uint8_t have_text;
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
	case LED_TAG_ONOFF:
		/* 修订5 6.3: Tag 0x01 子类型 0x02 = LED 显示开关, 2 字节 */
		if (len != 2 || val[0] != 0x02 || val[1] > 1)
			goto bad;
		c->on = val[1];
		c->have_on = 1;
		break;

	case LED_TAG_TEXT:
		if (len == 0 || len > LED_TEXT_MAX)
			goto bad;
		memcpy(c->text, val, len);
		c->text_len = len;
		c->have_text = 1;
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

static void led_state_save(void);

static void led_handle_set(uint64_t seq, const uint8_t *params, int param_len)
{
	struct led_set_ctx c;

	memset(&c, 0, sizeof(c));

	if (!params && param_len > 0) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (tlv_iterate(params, (uint16_t)param_len, led_set_iter, &c) != 0 ||
	    c.bad) {
		proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_PARAM, NULL, 0);
		return;
	}

	if (c.have_on)
		led_on = c.on;
	if (c.have_text) {
		memcpy(led_text, c.text, c.text_len);
		led_text[c.text_len] = '\0';
	}
	if (c.have_speed)
		led_speed = c.speed;
	if (c.have_dir)
		led_dir = c.dir;
	if (c.have_color)
		led_color = c.color;

	printf("led: set on=%u dir=%u speed=%u color=%u text=%s\n",
	       led_on, led_dir, led_speed, led_color, led_text);

	if (led_on) {
		if (led_send_text(led_text, led_dir, led_speed, led_color) != 0)
			printf("led: N32 sendfailed\n");
	}

	led_state_save();	/* 平台设置持久化, 重启/OTA 后保留 */
	proto_send_ack(seq, LED_FUNC, LED_OP_SET, PROTO_RC_OK, NULL, 0);
}

/* ===== LED 平台设置持久化: /etc/platform-conf/led.state =====
 * 与 trig.state 同分区 (跨槽共享, OTA 后保留) */
#define LED_STATE_PATH	"/etc/platform-conf/led.state"

static void led_state_save(void)
{
	FILE *fp;

	fp = fopen(LED_STATE_PATH, "w");
	if (!fp) {
		printf("led: statesavefailed\n");
		return;
	}
	fprintf(fp, "on=%u\ndir=%u\nspeed=%u\ncolor=%u\ntext=%s\n",
		led_on, led_dir, led_speed, led_color, led_text);
	fclose(fp);
}

static void led_state_load(void)
{
	FILE *fp;
	char line[LED_TEXT_BUF + 16];

	fp = fopen(LED_STATE_PATH, "r");
	if (!fp)
		return;			/* 无状态文件: 用默认 */
	while (fgets(line, sizeof(line), fp)) {
		char key[16];
		unsigned v;

		if (strncmp(line, "text=", 5) == 0) {
			int n = strlen(line);

			while (n > 0 && (line[n - 1] == '\n' ||
					 line[n - 1] == '\r'))
				line[--n] = '\0';
			snprintf(led_text, sizeof(led_text), "%s", line + 5);
			continue;
		}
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
	printf("led: staterestore on=%u dir=%u speed=%u color=%u text=%s\n",
	       led_on, led_dir, led_speed, led_color, led_text);
}

/* 恢复平台设置的持久显示 (雷达序列播完 0x22 熄屏后调用)
 * 返回 0=已发出(或无需恢复), -1=发送槽被占需重试 */
int led_restore_display(void)
{
	if (!led_on || !led_text[0])
		return 0;	/* 无持久显示, 保持熄屏 */
	if (led_send_text(led_text, led_dir, led_speed, led_color) != 0)
		return -1;	/* 占槽, 调用方稍后重试 */
	printf("led: restore \"%s\"\n", led_text);
	return 0;
}

/* 恢复出厂: 清 LED 平台显示设置 (trigger 出厂重置时调用) */
void led_factory_reset(void)
{
	led_on = 0;
	led_dir = 0;
	led_speed = 0;
	led_color = 0;
	led_text[0] = '\0';
	unlink(LED_STATE_PATH);
	printf("led: recoverfactoryset (led bit)\n");
}

void led_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
	switch (op) {
	case LED_OP_QUERY: {
		uint8_t tlv_buf[LED_TEXT_BUF + 16];
		struct tlv_writer w;

		uint8_t sw[2];

		tlv_writer_init(&w, tlv_buf, sizeof(tlv_buf));
		sw[0] = 0x02;			/* 子类型: LED 显示开关 */
		sw[1] = led_on;
		tlv_add(&w, LED_TAG_ONOFF, sw, 2);
		tlv_add_str(&w, LED_TAG_TEXT, led_text);
		tlv_add_u8(&w, LED_TAG_SPEED, led_speed);
		tlv_add_u8(&w, LED_TAG_DIR, led_dir);
		tlv_add_u8(&w, LED_TAG_COLOR, led_color);
		proto_send_ack(seq, LED_FUNC, LED_OP_QUERY, PROTO_RC_OK,
			       tlv_buf, w.len);
		break;
	}

	case LED_OP_SET:
		led_handle_set(seq, params, param_len);
		break;

	default:
		proto_send_ack(seq, LED_FUNC, op, PROTO_RC_UNSUP, NULL, 0);
		break;
	}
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
	led_text[0] = '\0';
	led_state_load();
	return n32_register_evt(N32_EVT_LED, led_n32_resp);
}
initcall_app(led_sysinit);
