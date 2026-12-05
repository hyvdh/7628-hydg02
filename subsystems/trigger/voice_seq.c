/*
 * voice_seq.c - 语音+LED同步播放序列
 *
 * 上电 5 秒自动开始: 逐个播放 3 个 WAV + 同步显示对应文字
 * 每个之间间隔 2 秒, 播完第 3 个后发 0x22 结束指令
 */
#include <subsystems/audio.h>
#include <subsystems/n32.h>
#include <subsystems/n32_led.h>
#include <subsystems/trigger.h>
#include <subsystems/timer.h>
#include <subsystems/status.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <string.h>
#include <sys/types.h>

#define SEQ_STEPS		3
#define SEQ_GAP_MS		2000	/* 每个之间间隔 2 秒 */
#define SEQ_COOLDOWN_DEF_S	30

/* 序列状态 */
enum seq_phase {
	PH_IDLE = 0,		/* 未开始 */
	PH_PLAYING,		/* 正在播放某个音频+文字 */
	PH_GAP,			/* 间隔等待中 */
	PH_DONE,		/* 全部完成 */
};

static enum seq_phase phase = PH_IDLE;
static int cur_step;			/* 1..3 */
static uint64_t gap_end_ms;		/* 间隔结束时间 */
static uint64_t play_start_ms;		/* 播放开始时间(看门狗) */
static uint64_t cooldown_until_ms;
static uint32_t cooldown_s = SEQ_COOLDOWN_DEF_S;
static uint8_t record_on;
static int pending_led_step;		/* >0: 该步 LED 文字被拒, 待补发 */
static uint8_t pending_end;		/* 1: 0x22 结束帧被拒, 待补发 */
static uint64_t retry_next_ms;		/* 补发限速 (200ms 一试) */
static uint8_t step_has_audio;		/* 本步音频在播 (否则按文字时长) */
static uint32_t step_hold_ms;		/* 无音频时本步文字保持时长 */
static uint8_t restore_pending;		/* 0x22 后待恢复平台显示 */
static uint64_t restore_after_ms;	/* 恢复时刻 (序列结束+2s) */

/* LED 滚动参数 (与 led_send_text 的 dir/speed 保持一致) */
#define LED_SCROLL_MS	30		/* SPEED 9 = 30ms/步 */
#define LED_SCREEN_PX	32		/* 灯板屏宽像素 */
#define LED_CHAR_PX	16		/* 全角字宽像素 */

/* 文字滚动完屏所需时长: (屏宽 + 字数×字宽) × 步进时间 */
static uint32_t led_text_hold_ms(const char *text)
{
	int chars = 0;
	const unsigned char *p = (const unsigned char *)text;

	while (*p) {
		if ((*p & 0xC0) != 0x80)	/* 非 UTF-8 续字节 */
			chars++;
		p++;
	}
	if (chars < 1)
		chars = 1;
	return (uint32_t)(LED_SCREEN_PX + chars * LED_CHAR_PX) *
	       LED_SCROLL_MS;
}

/* 获取文字 */
static void get_text(int slot, char *buf, int cap)
{
	const char *dir = conf_get("voice_dir", "/voice");
	char path[192];
	FILE *fp;

	snprintf(path, sizeof(path), "%s/text_%d.txt", dir, slot);
	fp = fopen(path, "r");
	if (fp) {
		if (fgets(buf, cap, fp)) {
			int n = strcspn(buf, "\r\n");
			buf[n] = '\0';
			fclose(fp);
			if (buf[0])
				return;
		}
		fclose(fp);
	}
	/* 内置默认 */
	switch (slot) {
	case 1: snprintf(buf, cap, "\xe6\xa3\xae\xe6\x9e\x97\xe9\x98\xb2\xe7\x81\xab\xef\xbc\x8c\xe4\xba\xba\xe4\xba\xba\xe6\x9c\x89\xe8\xb4\xa3"); break;
	case 2: snprintf(buf, cap, "\xe9\x98\xb2\xe7\x81\xab\xe5\xae\x89\xe5\x85\xa8\xef\xbc\x8c\xe4\xba\xba\xe4\xba\xba\xe9\x81\xb5\xe5\xae\x88"); break;
	case 3: snprintf(buf, cap, "\xe7\xa6\x81\xe6\xad\xa2\xe6\x90\xba\xe5\xb8\xa6\xe6\x98\x93\xe7\x87\x83\xe6\x98\x93\xe7\x88\x86\xe7\x89\xa9\xe5\x93\x81\xe8\xbf\x9b\xe5\x85\xa5\xe6\xa3\xae\xe6\x9e\x97"); break;
	}
}

/* 播放第 cur_step 个: LED 文字 + 启动音频线程 */
static void play_step(void)
{
	char text[128];
	char path[192];
	const char *dir = conf_get("voice_dir", "/voice");
	uint8_t mode, voice, led, vol;

	(void)mode;
	trigger_get_state(NULL, &voice, &led, &vol);

	/* LED 显示文字 (与音频同步开始) */
	get_text(cur_step, text, sizeof(text));
	if (led) {
		printf("voiceseq: %d text \"%s\"\n", cur_step, text);
		if (led_send_text(text, 2, 9, 1) == 0)
			pending_led_step = 0;	/* 新文字已上屏, 旧补发作废 */
		else
			pending_led_step = cur_step;	/* 发送槽被占, 待补发 */
		/* SPEED 9 = 30ms/步, 与音频×2 同步 */
	}

	/* 启动音频播放线程 (非阻塞, pump 检测完成) */
	step_has_audio = 0;
	step_hold_ms = led_text_hold_ms(text);
	if (voice) {
		snprintf(path, sizeof(path), "%s/voice_%d.wav", dir, cur_step);
		printf("voiceseq: %d play %s\n", cur_step, path);
		if (audio_play_file(path, vol, 2) == 0)
			step_has_audio = 1;	/* 播 2 遍 ≈ 文字走完时间 */
		/* 启动失败: PH_PLAYING 按文字时长兜底 */
	}
	play_start_ms = sys_ms();
}

/* 发送结束指令 */
static void send_end(void)
{
	uint8_t end[1] = { 0x00 };

	if (n32_send_cmd(N32_EVT_SEQ_END, end, 1) == 0) {
		printf("voiceseq: sent 0x22 end\n");
		pending_end = 0;
	} else {
		pending_end = 1;	/* 发送槽被占, pump 补发 */
	}
	/* 0x22 熄屏 2 秒后恢复平台设置的持久显示 (若有) */
	restore_pending = 1;
	restore_after_ms = sys_ms() + 2000;
}

/* pumpcall: 驱动序列 */
static void voice_seq_pump(void)
{
	/* 补发被拒帧: 发送槽被 PING 占用时 n32_send_cmd 返回 -1,
	 * 静默丢弃会导致 N32 少显示文字/收不到 0x22 (测灯闪不停) */
	if ((pending_end || pending_led_step > 0) &&
	    sys_ms() >= retry_next_ms) {
		retry_next_ms = sys_ms() + 200;
		if (pending_end) {
			uint8_t end[1] = { 0x00 };
			if (n32_send_cmd(N32_EVT_SEQ_END, end, 1) == 0) {
				printf("voiceseq: 0x22 end sent (deferred)\n");
				pending_end = 0;
			}
		}
		if (pending_led_step > 0) {
			char text[128];
			get_text(pending_led_step, text, sizeof(text));
			if (led_send_text(text, 2, 9, 1) == 0) {
				printf("voiceseq: %d text sent (deferred)\n",
				       pending_led_step);
				pending_led_step = 0;
			}
		}
	}

	switch (phase) {
	case PH_IDLE:
		/* 等待雷达或手动触发 (不再上电自动播放) */
		break;

	case PH_PLAYING:
		/* 等待本步完成:
		 * 有音频 → 等音频线程 (播 2 遍), 看门狗 60s 防 DMA 死锁
		 * 无音频(语音关/启动失败) → 按 LED 文字滚动时长保持,
		 *   否则序列以 2s 间隔空转, 文字滚不完即被切/熄屏 */
		if (step_has_audio && audio_player_done() == 0) {
			if (sys_ms() - play_start_ms > 60000) {
				printf("voiceseq: %d WATCHDOG timeout!\n",
				       cur_step);
				audio_player_stop();
				phase = PH_GAP;
				gap_end_ms = sys_ms() + SEQ_GAP_MS;
			}
			break;
		}
		if (!step_has_audio || audio_player_done() == 1) {
			if (!step_has_audio &&
			    sys_ms() - play_start_ms < step_hold_ms)
				break;		/* 文字还在滚 */
			printf("voiceseq: %d done%s\n", cur_step,
			       step_has_audio ? "" : " (led only)");
			phase = PH_GAP;
			gap_end_ms = sys_ms() + SEQ_GAP_MS;
		}
		break;

	case PH_GAP:
		if (sys_ms() >= gap_end_ms) {
			cur_step++;
			if (cur_step > SEQ_STEPS) {
				/* 全部完成 */
				send_end();
				cooldown_until_ms = sys_ms() +
					(uint64_t)cooldown_s * 1000;
				phase = PH_DONE;
			} else {
				play_step();
				phase = PH_PLAYING;
			}
		}
		break;

	case PH_DONE:
		/* 熄屏 2s 后恢复平台持久显示 (发送槽被占则重试) */
		if (restore_pending && sys_ms() >= restore_after_ms) {
			if (led_restore_display() == 0)
				restore_pending = 0;
		}
		/* 冷却过期后回到 IDLE, 允许下次雷达触发 */
		if (sys_ms() >= cooldown_until_ms) {
			printf("voiceseq: cooldown end, ready\n");
			phase = PH_IDLE;
		}
		break;
	}
}

/* 对外入口: 雷达/手动触发启动序列 */
int voice_seq_try_start(uint8_t source)
{
	uint64_t now = sys_ms();

	if (phase != PH_IDLE)
		return -1;		/* 正在播放 */
	if (now < cooldown_until_ms)
		return -1;		/* 冷却中 */
	if (source != TRIGGER_MANUAL && source != TRIGGER_RADAR)
		return -1;

	/* 雷达触发需确认触发模式为雷达 */
	if (source == TRIGGER_RADAR) {
		uint8_t mode, voice, led, vol;

		trigger_get_state(&mode, &voice, &led, &vol);
		if (mode != TRIGGER_RADAR)
			return -1;
	}

	printf("voiceseq: start (src=%u)\n", source);
	pending_led_step = 0;
	pending_end = 0;
	phase = PH_PLAYING;
	cur_step = 1;
	play_step();
	return 0;
}

uint8_t voice_seq_active(void)
{
	/* 只在真正发送 LED/0x22 的阶段抑制 PING (PLAYING+GAP ≈ 27s);
	 * 冷却期(PH_DONE)恢复 PING, 防连续触发时链路判定饿死 */
	return (phase == PH_PLAYING || phase == PH_GAP) ? 1 : 0;
}

void voice_seq_set_cooldown(uint32_t seconds) { cooldown_s = seconds; }
uint32_t voice_seq_get_cooldown(void) { return cooldown_s; }
void voice_seq_set_record(uint8_t on) { record_on = on ? 1 : 0; }
uint8_t voice_seq_get_record(void) { return record_on; }
void voice_seq_factory_reset(void)
{
	cooldown_s = SEQ_COOLDOWN_DEF_S;
	cooldown_until_ms = 0;
	record_on = 0;
}

static int voice_seq_sysinit(void)
{
	phase = PH_IDLE;
	return 0;
}
initcall_core(voice_seq_sysinit);
pumpcall(voice_seq_pump);
