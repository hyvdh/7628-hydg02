/*
 * voice_seq.c - 语音+LED同步播放序列
 *
 * 雷达触发: 槽位轮转, 每次触发播一个槽 (音频×2 + 匹配文字),
 *   下一次触发播下一槽; 遇空槽/播完最后一槽后回卷第 1 槽;
 *   警灯(N32联动)闪至该槽音频+文字同时结束即发 0x22 关闭;
 * 手动触发: 逐槽播放全部内容, 每槽间隔 2 秒;
 * 对讲 6.9 可抢占暂停, 断点续播 (单槽模式跨暂停保持)
 */
#include <subsystems/audio.h>
#include <subsystems/n32.h>
#include <subsystems/n32_led.h>
#include <subsystems/trigger.h>
#include <subsystems/voice_seq.h>
#include <subsystems/timer.h>
#include <subsystems/status.h>
#include <subsystems/clk_sync.h>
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
#include <unistd.h>
#include <time.h>

#define SEQ_MAX_STEPS		8	/* 最大支持 8 组文字+语音 */
#define SEQ_GAP_MS		2000	/* 每个之间间隔 2 秒 */
#define SEQ_COOLDOWN_DEF_S	30

/* 次数窗口持久化 (重启不能绕过尚未结束的窗口) */
#define WIN_STATE_PATH	"/etc/platform-conf/win.state"

/* 序列状态 */
enum seq_phase {
	PH_IDLE = 0,		/* 未开始 */
	PH_PLAYING,		/* 正在播放某个音频+文字 */
	PH_GAP,			/* 间隔等待中 */
	PH_CONFIRM,		/* 最终确认: 文字+音频都完成 */
	PH_DONE,		/* 全部完成(已发0x22) */
	PH_PAUSED,		/* 6.9 对讲抢占暂停 (断点已存) */
};

static enum seq_phase phase = PH_IDLE;
static int seq_steps = 3;		/* 动态发现 (1..SEQ_MAX_STEPS) */
static int cur_step;			/* 1..seq_steps */
static uint64_t gap_end_ms;		/* 间隔结束时间 */
static uint64_t play_start_ms;		/* 播放开始时间(看门狗) */
static uint64_t cooldown_until_ms;
static uint32_t cooldown_s = SEQ_COOLDOWN_DEF_S;
static uint8_t record_on = 1;		/* V3.1.6: 出厂默认开启 (Tag 0x45) */
static uint8_t seq_single;		/* 雷达单槽模式: 每轮只播一个槽 */
static uint8_t radar_next_slot = 1;	/* 雷达轮转: 下一次触发播的槽号 */

/* === 6.1 单位时间次数上限 (Tag 0x43/0x44) ===
 * 固定窗口从首次实际播报开始; 按整轮实际开始计数;
 * 达限等窗口结束, 不补播; 0/0 = 不限 (默认) */
static uint32_t win_secs;			/* 统计窗口秒 */
static uint16_t win_max;				/* 窗口内最多轮数 */
static uint16_t win_count;			/* 本窗口已计轮数 */
static int64_t win_end_sec = -1;			/* 窗口结束墙钟秒; -1 未开 */
static int pending_led_step;		/* >0: 该步 LED 文字被拒, 待补发 */
static uint8_t pending_end;		/* 1: 0x22 结束帧被拒, 待补发 */
static uint64_t retry_next_ms;		/* 补发限速 (200ms 一试) */
static uint8_t step_has_audio;		/* 本步音频在播 (否则按文字时长) */
static uint32_t step_hold_ms;		/* 本步文字滚动时长 (完成下限) */
static uint8_t seq_speed = 9;			/* 本步实际下发速度 (LED_DEF_SPEED) */
static uint64_t confirm_start_ms;	/* 最终确认起始(5s超时防死锁) */
static uint64_t confirm_text_end_ms;	/* 最后一步文字滚动结束时刻 */
static uint8_t confirm_audio_pending;	/* 1: 有未完成的音频 */

/* 每步完成状态 (discover 后填入, confirm 时全面检查) */
struct step_status {
	uint8_t has_text;		/* 有文字文件 */
	uint8_t has_voice;		/* 有语音文件 */
	uint8_t text_done;		/* 文字已滚完 */
	uint8_t voice_done;		/* 音频已播完 */
};
static struct step_status step_stat[SEQ_MAX_STEPS];

/* 6.9 抢占: 断点持久化 (重启/MQTT断线后自动续播) */
#define IC_BP_PATH	"/etc/platform-conf/ic_bp.state"
static uint8_t resume_policy_saved;	/* 暂停时的恢复策略 */
static uint32_t resume_skip_s;		/* 单次: 恢复曲目 seek 偏移 */

static int resume_core(uint8_t policy, const struct seq_breakpoint *bp,
		       struct seq_breakpoint *bp_out, int force);

/* LED 滚动参数 (与 led_send_text 的 dir/speed 保持一致) */
#define LED_SCREEN_PX	32		/* 灯板屏宽像素 */
#define LED_CHAR_PX	16		/* 全角字宽像素 */
#define LED_DEF_SPEED	9		/* 公共配置无效时的默认速度 */

/* N32 SPEED 表: 0=160ms/步 .. 10=20ms/步 (线性) */
static uint32_t led_speed_step_ms(uint8_t speed)
{
	if (speed > 10)
		speed = 10;
	return (uint32_t)(160 - (int)speed * 14);
}

/* 文字滚动完屏所需时长: (屏宽 + 字数×字宽) × 实际速度步进时间
 * speed 必须与 led_send_text 实际下发的值一致, 否则同步漂移 */
static uint32_t led_text_hold_ms(const char *text, uint8_t speed)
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
	       led_speed_step_ms(speed);
}

/* ============ V3.1.6 槽位扫描 ============
 * /voice-led/text/slot_N.txt + /voice-led/audio/slot_N.{wav,mp3}
 * 槽位号=匹配码: 文字与音频独立存在 (半配对也算一步);
 * 顺序 1..SEQ_MAX_STEPS, 全空槽跳过 (不中断后续槽) */
static int discover_steps(void)
{
	int i, steps = 0;

	memset(step_stat, 0, sizeof(step_stat));
	for (i = 1; i <= SEQ_MAX_STEPS; i++) {
		char text[128];
		char apath[384];

		step_stat[i - 1].has_text =
			(led_slot_text_get(i, text, sizeof(text)) == 0) ? 1 : 0;
		step_stat[i - 1].has_voice =
			(audio_slot_path(i, apath, sizeof(apath)) >= 0) ? 1 : 0;

		if (step_stat[i - 1].has_text || step_stat[i - 1].has_voice) {
			steps = i;
			printf("voiceseq: slot %d: text=%d audio=%d %s\n",
			       i, step_stat[i - 1].has_text,
			       step_stat[i - 1].has_voice,
			       (step_stat[i - 1].has_text &&
				step_stat[i - 1].has_voice) ?
				"(paired)" : "(half)");
		}
	}
	return steps;
}

/* 第一个非空槽号 (1 起); 0 = 全空 */
static int first_nonempty(void)
{
	int i;

	for (i = 1; i <= SEQ_MAX_STEPS; i++) {
		if (step_stat[i - 1].has_text || step_stat[i - 1].has_voice)
			return i;
	}
	return 0;
}

/* 播放第 cur_step 槽: LED 槽位文字 + 匹配槽位音频 ×2
 * (字串滚动与音频两遍同步; 无音频按文字时长; 无文字只播音频) */
static void play_step(void)
{
	char text[128];
	char path[384];
	uint8_t mode, voice, led, vol;
	int has_text;

	(void)mode;
	trigger_get_state(NULL, &voice, &led, &vol);

	/* LED 槽位文字 (公共配置 dir/speed/color) */
	has_text = (led_slot_text_get(cur_step, text, sizeof(text)) == 0);
	{
		uint8_t on, dir, speed, color;
		uint8_t use_speed = LED_DEF_SPEED;
		int has_audio = audio_slot_format(cur_step) >= 0;

		led_get_state(&on, NULL, 0, &dir, &speed, &color);
		if (speed >= 1 && speed <= 10)
			use_speed = speed;
		/* 音频驱动同步: 用音频两遍时长反推滚动速度,
		 * 使播报完成时字串恰好滚完 (N32 SPEED 11 档取最接近) */
		if (voice && has_audio && has_text) {
			long ams = audio_slot_duration_ms(cur_step);

			if (ams > 0) {
				/* 播放器实际节奏: 前导200 + 遍×2 + 遍间200 */
				long total = ams * 2 + 700;	/* 前导200+遍间200+收尾300 */
				int chars = 0;
				const unsigned char *q = (const unsigned char *)text;
				int steps, step_need;

				while (*q) {
					if ((*q & 0xC0) != 0x80)
						chars++;
					q++;
				}
				steps = LED_SCREEN_PX + (chars > 0 ? chars : 1) *
					LED_CHAR_PX;
				step_need = (int)(total / steps);
				/* N32: SPEED n → (160-14n) ms/步; 取最接近档 */
				{
					int spd = (160 - step_need + 7) / 14;

					if (spd < 0)
						spd = 0;
					if (spd > 10)
						spd = 10;
					use_speed = (uint8_t)spd;
				}
				printf("voiceseq: slot %d audio-sync %ldms → speed=%u (%dms/步)\n",
				       cur_step, total, use_speed, step_need);
			}
		}
		seq_speed = use_speed;
		if (led && has_text) {
			printf("voiceseq: slot %d text \"%s\" (speed=%u)\n",
			       cur_step, text, use_speed);
			if (led_send_text(text,
					  dir > LED_DIR_IMMEDIATE ? 2 : dir,
					  use_speed,
					  color > 3 ? 1 : color) == 0)
				pending_led_step = 0;
			else
				pending_led_step = cur_step;
		}
	}

	/* 匹配槽位音频 (WAV/MP3 自动, resume_skip 断点偏移) */
	step_has_audio = 0;
	step_hold_ms = has_text ? led_text_hold_ms(text, seq_speed) : 0;
	if (voice && audio_slot_path(cur_step, path, sizeof(path)) >= 0) {
		printf("voiceseq: slot %d play %s\n", cur_step, path);
		if (audio_play_file_seek(path, vol, 2, resume_skip_s) == 0)
			step_has_audio = 1;
	} else if (voice) {
		printf("voiceseq: slot %d no audio, text only\n", cur_step);
	}
	resume_skip_s = 0;
	play_start_ms = sys_ms();

	/* 重置本步完成标志 */
	if (cur_step >= 1 && cur_step <= SEQ_MAX_STEPS) {
		step_stat[cur_step - 1].text_done = 0;
		step_stat[cur_step - 1].voice_done = step_has_audio ? 0 : 1;
	}

	/* 最后一步信息 (PH_CONFIRM 用) */
	if (cur_step == seq_steps) {
		confirm_text_end_ms = play_start_ms + step_hold_ms;
		confirm_audio_pending = step_has_audio;
	}
}

/* 发送结束标识 0x22 (警灯熄灭; 槽位模型无平台文字恢复) */
static void send_end(void)
{
	uint8_t end[1] = { 0x00 };

	if (n32_send_cmd(N32_EVT_SEQ_END, end, 1) == 0) {
		printf("voiceseq: sent 0x22 end\n");
		pending_end = 0;
	} else {
		pending_end = 1;	/* 发送槽被占, pump 补发 */
	}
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

			if (led_slot_text_get(pending_led_step, text,
					      sizeof(text)) == 0 &&
			    led_send_text(text, 2, 9, 1) == 0) {
				printf("voiceseq: %d text sent (deferred)\n",
				       pending_led_step);
				pending_led_step = 0;
			}
		}
	}

	/* 开机清警灯: 上次序列被中断 (断电/重启/被杀) 时 N32 警灯残留,
	 * 0x22 幂等清除; 仅空闲时执行一次, 不影响正常序列 (其自会发 0x22) */
	{
		static int boot_clean_done;

		if (!boot_clean_done && sys_ms() > 8000) {
			boot_clean_done = 1;
			if (phase == PH_IDLE) {
				uint8_t end[1] = { 0x00 };

				if (n32_send_cmd(N32_EVT_SEQ_END, end, 1) != 0)
					pending_end = 1;	/* 补发 */
				printf("voiceseq: boot cleanup 0x22\n");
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
		 * 音频失败(-1) → 快速恢复, 降级为 led only
		 * 无音频(语音关/文件不存在) → 按 LED 文字滚动时长保持 */
		if (step_has_audio && audio_player_done() == 0) {
			if (sys_ms() - play_start_ms >
			    step_hold_ms + 60000) {
				printf("voiceseq: %d WATCHDOG timeout!\n",
				       cur_step);
				audio_player_stop();
				phase = PH_GAP;
				gap_end_ms = sys_ms() + SEQ_GAP_MS;
			}
			break;
		}
		if (step_has_audio && audio_player_done() == -1) {
			/* 音频失败(文件不存在/驱动错误): 快速降级 */
			printf("voiceseq: %d audio failed, led only\n",
			       cur_step);
			step_has_audio = 0;
		}
		if (!step_has_audio || audio_player_done() == 1) {
			/* V3.1.6 6.2: 字串滚动与音频两遍同起同止 —
			 * 音频播完但文字还在滚 → 继续等 (文字时长是下限) */
			if (sys_ms() - play_start_ms < step_hold_ms)
				break;

		/* 标记本步完成 */
		if (cur_step >= 1 && cur_step <= SEQ_MAX_STEPS) {
			step_stat[cur_step - 1].text_done = 1;
			step_stat[cur_step - 1].voice_done = 1;
		}
		printf("voiceseq: %d done%s\n", cur_step,
		       step_has_audio ? "" : " (led only)");
		if (cur_step >= seq_steps) {
			/* 最后一步: 直接进确认 (无尾间隔),
			 * 音频+文字一结束即发 0x22 关警灯 */
			confirm_start_ms = sys_ms();
			phase = PH_CONFIRM;
		} else {
			phase = PH_GAP;
			gap_end_ms = sys_ms() + SEQ_GAP_MS;
		}
	}
	break;

	case PH_GAP:
		if (sys_ms() >= gap_end_ms) {
			cur_step++;
			if (cur_step > seq_steps) {
				/* 所有步完成 → 进最终确认 */
				confirm_start_ms = sys_ms();
				phase = PH_CONFIRM;
			} else {
				play_step();
				phase = PH_PLAYING;
			}
		}
		break;

	case PH_CONFIRM:
		/* 最终确认: 所有步的文字已滚完 + 所有步的音频已播完
		 * 逐项检查 step_stat[] 中每一步的完成状态
		 * 超时 5s → 强制发 0x22 (防死锁) */
		{
			int confirmed = 1;
			int i;
			uint64_t now = sys_ms();
			const char *reason = "";

			/* 检查: 音频线程是否还在跑 */
			if (confirm_audio_pending) {
				if (audio_player_done() == 0) {
					confirmed = 0;
					reason = "audio playing";
				}
			}

			/* 检查: 最后一步文字是否已滚完 */
			if (now < confirm_text_end_ms) {
				confirmed = 0;
				reason = "text scrolling";
			}

			/* 检查: 每一步是否都标记完成 */
			for (i = 0; i < seq_steps; i++) {
				if (step_stat[i].has_text && !step_stat[i].text_done) {
					confirmed = 0;
					reason = "text not done";
					break;
				}
				if (step_stat[i].has_voice && !step_stat[i].voice_done) {
					confirmed = 0;
					reason = "voice not done";
					break;
				}
			}

			if (confirmed) {
				printf("voiceseq: all %d steps confirmed\n",
				       seq_steps);
				send_end();
				cooldown_until_ms = now +
					(uint64_t)cooldown_s * 1000;
				phase = PH_DONE;
			} else if (now - confirm_start_ms > 5000) {
				printf("voiceseq: confirm timeout (%s)\n",
				       reason);
				/* 强制发 0x22 (防死锁) */
				send_end();
				cooldown_until_ms = now +
					(uint64_t)cooldown_s * 1000;
				phase = PH_DONE;
			}
		}
		break;

	case PH_DONE:
		/* 冷却过期后回到 IDLE, 允许下次雷达触发 */
		if (sys_ms() >= cooldown_until_ms) {
			printf("voiceseq: cooldown end, ready\n");
			phase = PH_IDLE;
		}
		break;

	case PH_PAUSED:
		/* 6.9 对讲中: 保持暂停. 开机自动续播在下方处理 */
		break;
	}

	/* 6.9.1 开机自动续播: 重启时处于对讲抢占状态 → 直接从断点续播
	 * (5s 等待 N32/音频子系统就绪; 只在空闲时执行一次) */
	{
		static int boot_resume_done;

		if (!boot_resume_done && sys_ms() > 5000) {
			FILE *fp;

			boot_resume_done = 1;
			if (phase == PH_IDLE) {
				fp = fopen(IC_BP_PATH, "r");
				if (fp) {
					struct seq_breakpoint bp;
					unsigned t = 0, e = 0, p = 0, s = 0;
					char line[32];

					while (fgets(line, sizeof(line), fp)) {
						char key[8];
						unsigned v;

						if (sscanf(line, "%7[^=]=%u",
							   key, &v) != 2)
							continue;
						if (!strcmp(key, "track"))
							t = v;
						else if (!strcmp(key, "elapsed"))
							e = v;
						else if (!strcmp(key, "policy"))
							p = v;
						else if (!strcmp(key, "single"))
							s = v;
					}
					fclose(fp);
					if (t < SEQ_MAX_STEPS && e < 65535) {
						bp.track = (uint8_t)t;
						bp.elapsed_s = (uint16_t)e;
						resume_policy_saved =
							(uint8_t)p;
						seq_single = s ? 1 : 0;
						printf("voiceseq: boot auto-resume (bp=%u+%us)\n",
						       t, e);
						resume_core((uint8_t)p, &bp,
							    NULL, 1);
					}
				}
			}
		}
	}
}

/* === 6.1.2 播报开始记录 (0x83 类型 0x06) ===
 * 开关开启 + 时钟有效时, 每实际开始一轮普通播报上报一次;
 * QoS 0, 无确认/无重试/无补传 (status_report 即发即弃) */
static void report_broadcast_start(uint8_t source)
{
	uint8_t tlv[16];
	struct tlv_writer w;
	uint64_t ms = clk_wall_ms();

	if (!record_on || ms == 0)
		return;
	tlv_writer_init(&w, tlv, sizeof(tlv));
	tlv_add_u64be(&w, 0x46, ms);
	tlv_add_u8(&w, 0x47,
		   source == TRIGGER_MANUAL ? 0x02 : 0x01);
	status_report(ST_TYPE_BROADCAST, tlv, w.len);
}

/* === 次数窗口 (6.1) === */

static void win_state_save(void)
{
	FILE *fp;
	char buf[96];
	int n;

	fp = fopen(WIN_STATE_PATH, "w");
	if (!fp)
		return;
	n = snprintf(buf, sizeof(buf),
		     "secs=%u\nmax=%u\ncnt=%u\nend=%lld\n",
		     win_secs, win_max, win_count,
		     (long long)win_end_sec);
	fwrite(buf, 1, n, fp);
	fclose(fp);
}

static void win_state_load(void)
{
	FILE *fp;
	char line[32];

	fp = fopen(WIN_STATE_PATH, "r");
	if (!fp)
		return;
	while (fgets(line, sizeof(line), fp)) {
		char key[8];
		unsigned v;

		if (strcmp(line, "end=") == 0 ||
		    (strlen(line) > 4 && strncmp(line, "end=", 4) == 0)) {
			long long e;

			if (sscanf(line, "end=%lld", &e) == 1)
				win_end_sec = (int64_t)e;
			continue;
		}
		if (sscanf(line, "%7[^=]=%u", key, &v) != 2)
			continue;
		if (strcmp(key, "secs") == 0)
			win_secs = v;
		else if (strcmp(key, "max") == 0 && v <= 0xFFFF)
			win_max = (uint16_t)v;
		else if (strcmp(key, "cnt") == 0 && v <= 0xFFFF)
			win_count = (uint16_t)v;
	}
	fclose(fp);
	/* 窗口已过期 / 时钟无效: 重置计数 (下次实际播报开新窗口) */
	if (win_end_sec >= 0 &&
	    (!clk_time_valid() || (int64_t)time(NULL) >= win_end_sec)) {
		win_count = 0;
		win_end_sec = -1;
	}
	printf("voiceseq: win restore secs=%u max=%u cnt=%u\n",
	       win_secs, win_max, win_count);
}

/* 触发时检查: 是否允许开始新一轮 */
static int count_window_allow(void)
{
	if (win_secs == 0 || win_max == 0)
		return 1;		/* 未配置次数限制 */
	if (win_end_sec >= 0 && clk_time_valid() &&
	    (int64_t)time(NULL) >= win_end_sec) {
		win_count = 0;		/* 窗口结束: 重置 */
		win_end_sec = -1;
	}
	if (win_end_sec >= 0 && win_count >= win_max)
		return 0;		/* 达限: 等窗口结束, 不补播 */
	return 1;
}

/* 实际开始一轮后计数 (开窗或计数) */
static void count_window_record(void)
{
	if (win_secs == 0 || win_max == 0)
		return;
	if (win_end_sec < 0)		/* 首次实际播报: 固定窗口起点 */
		win_end_sec = (int64_t)time(NULL) + win_secs;
	win_count++;
	win_state_save();		/* 重启不绕过未结束窗口 */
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

	/* 6.7 时间段: 时间段外/时钟无效 → 忽略 */
	if (!timer_in_window()) {
		printf("voiceseq: reject: out of time window / clock invalid\n");
		return -1;
	}

	/* 6.1 次数上限: 达限 → 等窗口结束, 不补播 */
	if (!count_window_allow()) {
		printf("voiceseq: reject: count limit reached (cnt=%u/%u)\n",
		       win_count, win_max);
		return -1;
	}

	/* 雷达触发需确认触发模式为雷达 */
	if (source == TRIGGER_RADAR) {
		uint8_t mode, voice, led, vol;

		trigger_get_state(&mode, &voice, &led, &vol);
		if (mode != TRIGGER_RADAR)
			return -1;
	}

	/* 动态发现步数 (扫描 /voice/text_N.txt) */
	seq_steps = discover_steps();
	if (seq_steps < 1) {
		printf("voiceseq: no content, skip\n");
		return -1;
	}

	/* 起始槽: 第一个非空槽 (跳过空前部) */
	{
		int first = first_nonempty();

		if (first < 1) {
			printf("voiceseq: no content, skip\n");
			return -1;
		}
		if (source == TRIGGER_RADAR) {
			/* 雷达轮转: 每次触发播一个槽 (音频+匹配文字),
			 * 下一次触发播下一槽; 遇空槽或播完最后一槽后
			 * 回卷到第 1 个非空槽重新开始 */
			int slot = radar_next_slot;

			if (slot < 1 || slot > SEQ_MAX_STEPS ||
			    (!step_stat[slot - 1].has_text &&
			     !step_stat[slot - 1].has_voice))
				slot = first;	/* 空槽: 回卷 */
			seq_single = 1;
			seq_steps = slot;
			cur_step = slot;
			radar_next_slot =
				(slot >= SEQ_MAX_STEPS) ? 1 : slot + 1;
			printf("voiceseq: start (src=radar, slot %d, next %d)\n",
			       slot, radar_next_slot);
		} else {
			seq_single = 0;
			cur_step = first;
			printf("voiceseq: start (src=manual, slots %d..%d)\n",
			       first, seq_steps);
		}
	}
	pending_led_step = 0;
	pending_end = 0;
	confirm_audio_pending = 0;
	phase = PH_PLAYING;
	play_step();

	/* 实际开始: 计数窗口 + 播报开始记录 (6.1.2) */
	count_window_record();
	report_broadcast_start(source);
	return 0;
}


/* ===== 6.9 对讲抢占: 暂停/恢复 ===== */

static void ic_bp_save(uint8_t policy, const struct seq_breakpoint *bp)
{
	FILE *fp;

	fp = fopen(IC_BP_PATH, "w");
	if (!fp)
		return;
	fprintf(fp, "track=%u\nelapsed=%u\npolicy=%u\nsingle=%u\n",
		bp->track, bp->elapsed_s, policy, seq_single);
	fclose(fp);
}

static void ic_bp_clear(void)
{
	unlink(IC_BP_PATH);
}

/* 停掉音频并等线程退出 (≤2s, 协议 T0+2s 窗口) */
static void stop_audio_wait(void)
{
	uint64_t deadline;

	if (!step_has_audio)
		return;
	audio_player_stop();
	deadline = sys_ms() + 2000;
	while (sys_ms() < deadline) {
		if (audio_player_done() != 0)
			break;		/* 完成/失败/未启动 */
		usleep(50000);
	}
	if (audio_player_done() == 0)
		audio_player_stop();	/* 再踢一次 (ioctl EINTR) */
}

/* 0x06 开始时调用: 记录 Tag 0x32 恢复策略 (断点文件带上, 供重启续播) */
void voice_seq_set_pending_policy(uint8_t policy)
{
	resume_policy_saved = policy;
}

int voice_seq_pause(struct seq_breakpoint *bp)
{
	if (phase == PH_PAUSED)
		return 0;		/* 已在暂停 (会话去重后不应到这) */

	if (phase == PH_PLAYING || phase == PH_GAP) {
		stop_audio_wait();
		if (bp) {
			if (phase == PH_PLAYING) {
				bp->track = (uint8_t)(cur_step - 1);
				bp->elapsed_s =
					(uint16_t)((sys_ms() - play_start_ms) / 1000);
			} else {
				/* GAP: 本曲已完, 断点=下一曲开头 */
				bp->track = (uint8_t)cur_step;
				bp->elapsed_s = 0;
			}
			ic_bp_save(resume_policy_saved, bp);
		}
		printf("voiceseq: paused by intercom (bp=%u+%us)\n",
		       bp ? bp->track : 0, bp ? bp->elapsed_s : 0);
		phase = PH_PAUSED;
		return 0;
	}

	/* CONFIRM/DONE: 音频已完 (若残留音频立即停), LED 自然滚完,
	 * 轮次自行收尾 — 无断点, 不需 0x07/0x08 */
	if (phase == PH_CONFIRM && confirm_audio_pending &&
	    audio_player_done() == 0)
		stop_audio_wait();
	return 1;
}

/* 恢复核心: force=1 供开机自动续播 (绕过 PH_PAUSED 检查) */
static int resume_core(uint8_t policy, const struct seq_breakpoint *bp,
		       struct seq_breakpoint *bp_out, int force)
{
	struct seq_breakpoint def_bp;
	int track_1based;
	uint32_t skip_s = 0;

	if (!force && phase != PH_PAUSED) {
		ic_bp_clear();
		return 1;		/* 无被抢占的播报 */
	}

	if (!bp) {
		def_bp.track = 0;
		def_bp.elapsed_s = 0;
		bp = &def_bp;
		policy = 0x02;		/* 无断点: 第一首从头 */
	}

	seq_steps = discover_steps();
	if (seq_steps < 1) {
		phase = PH_IDLE;
		ic_bp_clear();
		return 1;		/* 内容已清空: 无可恢复 */
	}

	switch (policy) {
	case 0x00:			/* 断点续播 */
		track_1based = bp->track + 1;
		skip_s = bp->elapsed_s;
		break;
	case 0x01:			/* 当前曲目从头 */
		track_1based = bp->track + 1;
		break;
	default:			/* 第一首从头 */
		track_1based = 1;
		break;
	}
	if (track_1based > seq_steps)
		track_1based = seq_steps;	/* 曲目被删: 退到最后 */

	if (seq_single) {
		/* 雷达单槽模式: 本轮只含断点所在槽,
		 * 恢复即继续该槽 (0x00 断点续播, 其余策略该槽从头) */
		int slot = bp->track + 1;

		if (slot < 1 || slot > SEQ_MAX_STEPS ||
		    (!step_stat[slot - 1].has_text &&
		     !step_stat[slot - 1].has_voice)) {
			/* 槽内容已删/异常: 回退第一个非空槽 */
			slot = first_nonempty();
			skip_s = 0;
		} else if (policy != 0x00) {
			skip_s = 0;
		}
		if (slot < 1) {
			phase = PH_IDLE;
			ic_bp_clear();
			return 1;	/* 内容已清空: 无可恢复 */
		}
		track_1based = slot;
		seq_steps = slot;
	}

	pending_led_step = 0;
	pending_end = 0;
	confirm_audio_pending = 0;
	cur_step = track_1based;
	resume_skip_s = skip_s;
	phase = PH_PLAYING;
	play_step();

	if (bp_out) {
		bp_out->track = (uint8_t)(cur_step - 1);
		bp_out->elapsed_s = (uint16_t)skip_s;
	}
	ic_bp_clear();
	printf("voiceseq: resumed (policy=%u track=%d skip=%us)\n",
	       policy, track_1based, skip_s);
	return 0;
}

int voice_seq_resume(uint8_t policy, const struct seq_breakpoint *bp,
		     struct seq_breakpoint *bp_out)
{
	resume_policy_saved = policy;
	return resume_core(policy, bp, bp_out, 0);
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

/* 次数限制配置 (Tag 0x43/0x44): 成功修改后重置计数,
 * 下一次实际播报启用新统计窗口 (6.1) */
void voice_seq_set_count_limit(uint32_t win_s, uint16_t max_cnt)
{
	win_secs = win_s;
	win_max = max_cnt;
	win_count = 0;
	win_end_sec = -1;
	win_state_save();
}

void voice_seq_get_count_limit(uint32_t *win_s, uint16_t *max_cnt)
{
	if (win_s)
		*win_s = win_secs;
	if (max_cnt)
		*max_cnt = win_max;
}

void voice_seq_factory_reset(void)
{
	cooldown_s = SEQ_COOLDOWN_DEF_S;
	cooldown_until_ms = 0;
	record_on = 1;
	seq_single = 0;
	radar_next_slot = 1;
	win_secs = 0;
	win_max = 0;
	win_count = 0;
	win_end_sec = -1;
	unlink(WIN_STATE_PATH);
	unlink(IC_BP_PATH);
	phase = PH_IDLE;
}

static int voice_seq_sysinit(void)
{
	phase = PH_IDLE;
	win_state_load();
	return 0;
}
initcall_core(voice_seq_sysinit);
pumpcall(voice_seq_pump);
