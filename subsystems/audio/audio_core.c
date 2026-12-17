#include <subsystems/audio.h>
#include <subsystems/fault.h>
#include <subsystems/trigger.h>
#include <pal/sysio.h>
#include <common/tlv.h>
#include <common/sm3.h>
#include <net/https.h>
#include <net/mqtt.h>
#include <app/online.h>
#include <app/proto.h>
#include <pal/config.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <dirent.h>
#include <sys/stat.h>
#include <signal.h>
#include <errno.h>

#define SLOT_MAX		6	/* V3.1.6 6.2/6.3 槽位(匹配码) 1..6 */
#define MP3_DIR_SZ 128
#define AUD_SOFT_LIMIT	(3 * 1024 * 1024)	/* audio 目录软限额 3MB */

static char aud_dir[MP3_DIR_SZ];	/* /voice-led/audio */
static uint8_t mp3_volume = 5;

/* 前置: 时长计算 (实现在播放引擎区, minimp3 之后) */
static long wav_duration_ms(const char *path);
static long mp3_scan_duration_ms(const char *path);

void audio_set_volume(uint8_t vol)
{
	if (vol > 10) vol = 10;
	mp3_volume = vol;
	printf("audio: set %d\n", vol);
}

uint8_t audio_get_volume(void)
{
	return mp3_volume;
}

/* ===== V3.1.6 6.2 槽位音频存储 =====
 * /voice-led/audio/slot_N.wav|.mp3 + slot_N.sm3 (文字在 /voice-led/text,
 * n32_led 模块管理); 单槽单文件, 替换时清除另一格式残留 */

static void slot_path(char *buf, int sz, int slot, int is_mp3)
{
	snprintf(buf, sz, "%s/slot_%d.%s", aud_dir, slot,
		 is_mp3 ? "mp3" : "wav");
}

/* 槽位音频格式: 0=wav 1=mp3 -1=无 */
int audio_slot_format(int slot)
{
	char path[384];

	if (slot < 1 || slot > SLOT_MAX)
		return -1;
	slot_path(path, sizeof(path), slot, 0);
	if (access(path, R_OK) == 0)
		return 0;
	slot_path(path, sizeof(path), slot, 1);
	if (access(path, R_OK) == 0)
		return 1;
	return -1;
}

/* 播放路径填充, 返回格式 (-1=无) */
int audio_slot_path(int slot, char *buf, int sz)
{
	int fmt = audio_slot_format(slot);

	if (fmt >= 0)
		slot_path(buf, sz, slot, fmt);
	else if (buf && sz > 0)
		buf[0] = '\0';
	return fmt;
}

/* audio 目录占用字节数 (软限额) */
static long audio_dir_bytes(void)
{
	DIR *d = opendir(aud_dir);
	struct dirent *e;
	long total = 0;

	if (!d)
		return 0;
	while ((e = readdir(d))) {
		char p[384];
		struct stat st;

		if (e->d_name[0] == '.')
			continue;
		snprintf(p, sizeof(p), "%s/%s", aud_dir, e->d_name);
		if (stat(p, &st) == 0 && S_ISREG(st.st_mode))
			total += st.st_size;
	}
	closedir(d);
	return total;
}

/* 格式识别 (魔数): 0=wav 1=mp3 -1=不支持 */
static int detect_audio_format(const char *path)
{
	FILE *fp = fopen(path, "rb");
	uint8_t h[12];

	if (!fp)
		return -1;
	if (fread(h, 1, 12, fp) != 12) {
		fclose(fp);
		return -1;
	}
	fclose(fp);
	if (memcmp(h, "RIFF", 4) == 0 && memcmp(h + 8, "WAVE", 4) == 0)
		return 0;
	if (memcmp(h, "ID3", 3) == 0)
		return 1;
	if (h[0] == 0xFF && (h[1] & 0xE0) == 0xE0)
		return 1;
	return -1;
}

/* 6.2.1 槽位音频下载: 临时文件 → SM3 → 格式识别 → 原子替换
 * 失败保留旧音频; 同槽覆盖; 软限额 3MB */
int audio_slot_download(uint64_t seq, const char *url,
			const uint8_t *sm3, uint8_t slot)
{
	char tmp[384], dst[384];
	uint8_t digest[32];
	int fmt, ret;
	long fsize = 0;

	if (slot < 1 || slot > SLOT_MAX) {
		printf("audio: bad slot %u\n", slot);
		proto_send_progress(seq, 0x04, 0x07, 0, 0x01, NULL, 0);
		return -1;
	}

	snprintf(tmp, sizeof(tmp), "%s/tmp_dl", aud_dir);
	printf("audio: download slot %u\n", slot);
	proto_send_progress(seq, 0x04, 0x01, 0, 0x00, NULL, 0);
	proto_send_progress(seq, 0x04, 0x02, 0, 0x00, NULL, 0);

	ret = https_get_file(url, tmp, conf_get("ca_cert", ""), NULL, NULL);
	if (ret != 200) {
		printf("audio: downloadfailed (%d)\n", ret);
		proto_send_progress(seq, 0x04, 0x07, 0, 0x05, NULL, 0);
		unlink(tmp);
		return -1;
	}
	proto_send_progress(seq, 0x04, 0x02, 100, 0x00, NULL, 0);

	proto_send_progress(seq, 0x04, 0x03, 0, 0x00, NULL, 0);
	if (!sm3 || sm3_file(tmp, digest) != 0 ||
	    memcmp(digest, sm3, 32) != 0) {
		printf("audio: SM3 verifyfailed\n");
		proto_send_progress(seq, 0x04, 0x07, 0, 0x04, NULL, 0);
		unlink(tmp);
		return -1;
	}

	/* 主板能力识别: WAV / MP3, 其他拒收 (84 阶段07 结果7F) */
	fmt = detect_audio_format(tmp);
	if (fmt < 0) {
		printf("audio: unsupported format, reject\n");
		proto_send_progress(seq, 0x04, 0x07, 0, 0x7F, NULL, 0);
		unlink(tmp);
		return -1;
	}

	/* 软限额 3MB (替换时旧文件不计) */
	{
		struct stat st;
		long used = audio_dir_bytes();
		long old_sz = 0;
		int of = audio_slot_format(slot);

		if (of >= 0) {
			char p[384];

			slot_path(p, sizeof(p), slot, of);
			if (stat(p, &st) == 0)
				old_sz = st.st_size;
		}
		if (stat(tmp, &st) == 0)
			fsize = st.st_size;
		if (used - old_sz + fsize > AUD_SOFT_LIMIT) {
			printf("audio: soft limit exceeded\n");
			proto_send_progress(seq, 0x04, 0x07, 0, 0x7F, NULL, 0);
			unlink(tmp);
			return -1;
		}
	}

	/* 原子替换: 目标文件 + 删另一格式残留 + 存 SM3 */
	slot_path(dst, sizeof(dst), slot, fmt);
	if (rename(tmp, dst) != 0) {
		printf("audio: replace failed\n");
		proto_send_progress(seq, 0x04, 0x07, 0, 0x7F, NULL, 0);
		unlink(tmp);
		return -1;
	}
	{
		char p[384];

		slot_path(p, sizeof(p), slot, !fmt);
		unlink(p);
		snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, slot);
		unlink(p);
		snprintf(p, sizeof(p), "%s/slot_%d.sm3", aud_dir, slot);
		{
			FILE *f = fopen(p, "wb");

			if (f) {
				fwrite(sm3, 1, 32, f);
				fclose(f);
			}
		}
	}
	/* 预生成时长缓存 (.dur): 播放时零开销反推 LED 滚动速度 */
	{
		long dur;
		char p[384];
		FILE *df;

		slot_path(p, sizeof(p), slot, fmt);
		dur = fmt == 0 ? wav_duration_ms(p) : mp3_scan_duration_ms(p);
		if (dur > 0) {
			snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, slot);
			df = fopen(p, "w");
			if (df) {
				fprintf(df, "%ld\n", dur);
				fclose(df);
			}
			printf("audio: slot %u duration %ldms\n", slot, dur);
		}
	}
	proto_send_progress(seq, 0x04, 0x03, 100, 0x00, NULL, 0);
	proto_send_progress(seq, 0x04, 0x06, 100, 0x00, NULL, 0);
	printf("audio: slot %u saved (%s %ldB)\n", slot,
	       fmt ? "mp3" : "wav", fsize);
	return 0;
}

/* 6.2.3 清除指定槽位音频 (36=02+66): 删音频+SM3, 保留同槽文字 */
static void audio_slot_clear(uint64_t seq, uint8_t slot)
{
	char p[384];

	/* 82 受理确认 → 清除 → 84 最终结果 */
	proto_send_ack(seq, 0x02, 0x03, 0x00, NULL, 0);
	mqtt_flush_tx(online_mqtt());

	slot_path(p, sizeof(p), slot, 0);
	unlink(p);
	slot_path(p, sizeof(p), slot, 1);
	unlink(p);
	snprintf(p, sizeof(p), "%s/slot_%d.sm3", aud_dir, slot);
	unlink(p);
	snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, slot);
	unlink(p);

	proto_send_progress(seq, 0x04, 0x06, 100, 0x00, NULL, 0);
	printf("audio: slot %u audio cleared (text kept)\n", slot);
}

/* 恢复出厂: 清全部槽位音频+SM3 (文字由 led 侧清理) */
void audio_factory_reset(void)
{
	char p[384];
	int i;

	for (i = 1; i <= SLOT_MAX; i++) {
		slot_path(p, sizeof(p), i, 0);
		unlink(p);
		slot_path(p, sizeof(p), i, 1);
		unlink(p);
		snprintf(p, sizeof(p), "%s/slot_%d.sm3", aud_dir, i);
		unlink(p);
		snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, i);
		unlink(p);
	}
	printf("audio: recoverfactoryset (slot audio bit)\n");
}

void audio_handle_cmd(uint64_t seq, uint8_t op,
		      const uint8_t *params, int param_len)
{
	const uint8_t *val;
	uint16_t vlen;

	if (op == 0x01) {
		/* 6.2.2 槽位音频查询: 必带 Tag 66 */
		uint8_t slot;

		if (tlv_find(params, (uint16_t)param_len, 0x66,
			     &val, &vlen) != 0 || vlen != 1 ||
		    val[0] < 1 || val[0] > SLOT_MAX) {
			proto_send_ack(seq, 0x02, 0x01, 0x01, NULL, 0);
			return;
		}
		slot = val[0];
		{
			uint8_t tlv[48];
			struct tlv_writer w;
			int fmt = audio_slot_format(slot);

			tlv_writer_init(&w, tlv, sizeof(tlv));
			tlv_add_u8(&w, 0x66, slot);
			tlv_add_u8(&w, 0x67, fmt >= 0 ? 1 : 0);
			if (fmt >= 0) {
				/* SM3: 存档优先, 缺失现场计算 */
				char p[384];
				uint8_t dig[32];
				const uint8_t *use = NULL;
				FILE *f;

				snprintf(p, sizeof(p), "%s/slot_%d.sm3",
					 aud_dir, slot);
				f = fopen(p, "rb");
				if (f) {
					if (fread(dig, 1, 32, f) == 32)
						use = dig;
					fclose(f);
				}
				if (!use) {
					slot_path(p, sizeof(p), slot, fmt);
					if (sm3_file(p, dig) == 0)
						use = dig;
				}
				if (use)
					tlv_add(&w, 0x11, use, 32);
			}
			proto_send_ack(seq, 0x02, 0x01, 0x00, tlv, w.len);
		}
	} else if (op == 0x03) {
		/* 6.2.3 清除: 36=02 + 66 (旧 36=01 全清停用) */
		uint8_t slot;

		if (tlv_find(params, (uint16_t)param_len, 0x36,
			     &val, &vlen) != 0 || vlen != 1 || val[0] != 0x02 ||
		    tlv_find(params, (uint16_t)param_len, 0x66,
			     &val, &vlen) != 0 || vlen != 1 ||
		    val[0] < 1 || val[0] > SLOT_MAX) {
			proto_send_ack(seq, 0x02, 0x03, 0x01, NULL, 0);
			return;
		}
		slot = val[0];
		audio_slot_clear(seq, slot);
	} else if (op == 0x02) {
		/* V3.1.6 6.2 无设置操作 (音量在 6.1 Tag 0x03) */
		proto_send_ack(seq, 0x02, 0x02, 0x02, NULL, 0);
	} else {
		proto_send_ack(seq, 0x02, op, 0x02, NULL, 0);
	}
}

void audio_handle_download(uint64_t seq, const char *url,
			   const uint8_t *sm3, int slot)
{
	if (slot < 1 || slot > SLOT_MAX) {
		/* 6.2.1: 0x04 语音下载必带 Tag 66, 缺失/非法 → 84 参数错误 */
		printf("audio: download missing slot tag\n");
		proto_send_progress(seq, 0x04, 0x07, 0, 0x01, NULL, 0);
		return;
	}
	audio_slot_download(seq, url, sm3, (uint8_t)slot);
}

/* === WAV/MP3 播放 (pthread 线程, 不用 fork/system) ===
 * 缓冲 8×1024 帧 = 170ms: 吸收系统负载爆发
 * (MQTT SM2 软浮点解密可抢占 50-200ms → 浅缓冲 xrun) */

#include <fcntl.h>
#include <pthread.h>
#include <tinyalsa/pcm.h>

#define AUD_PERIOD_SZ	1024
#define AUD_PERIOD_CNT	8

static pthread_t play_thread;
static struct pcm *persistent_pcm = NULL;	/* 启动时打开, 永不关闭 */

/* === Pop 音抑制 (对齐音频测试程序被验证的配方) ===
 * 内核 es8311 驱动在 PCM open/close 时已做无噪声电源时序
 * (上电软启动/关流 VMID 2->1 弱偏置), 应用层配方:
 *   - 每次播放前导静默 200ms (codec 唤醒稳定窗)
 *   - 音频数据 80ms 线性淡入 / 50ms 线性淡出 (削除波形突变咔哒)
 *   - 不做任何 mixer 静音 (驱动从不禁音 DAC, mixer 写入是噪声源) */
#define AUD_LEAD_MS	200	/* 播放前导静默 */
#define AUD_FADE_IN_MS	 80	/* 淡入时长 */
#define AUD_FADE_OUT_MS	 50	/* 淡出时长 */
static volatile int play_running = 0;
static volatile int play_result = 0;
static volatile int play_stop_flag = 0;

/* SIGUSR1 空处理器: 无 SA_RESTART → 阻塞的 ioctl 返回 EINTR */
static void audio_sig_handler(int sig)
{
	(void)sig;
}

/* 线程体: 在独立线程中打开 PCM 并播放 */
/* ===== V3.1.6: minimp3 流式解码 + 任意采样率 → 48k stereo 重采样 ===== */
#include "minimp3.h"

/* 定点线性插值重采样器: 输入帧流 → 48k 输出
 * (MT7628 无 FPU — double 软浮点每采样 ~100+ 周期, 全部改 Q32 定点)
 *
 * 结构: 每输入帧的输出数由比率累加器 out_acc 决定
 * (out_acc += 48000<<32/in_rate; 本帧输出 = 新旧 floor 之差)
 * — 精确比率 (16k→48k=3) 无逐周期漂移 (相位法截断会 4/周期);
 *   非精确比率误差 ≤ 毫帧级/30min。插值相位由全局输出序号
 *   m×step (in_rate<<32/48000) 低 32 位直接给出, 无累积误差。
 * in_rate ≥ 8k → 每帧输出 ≤ 6 < cap */
struct rsmp {
	uint64_t ratio_q32;		/* 48000<<32/in_rate: 每输入帧输出增量 */
	uint64_t out_acc;		/* 累计输出位置 Q32 */
	uint64_t out_k;		/* 全局输出序号 */
	int32_t prev[2];
	int in_rate;
	int primed;
};

static void rsmp_init(struct rsmp *r, int in_rate)
{
	memset(r, 0, sizeof(*r));
	if (in_rate <= 0)
		in_rate = 48000;
	r->in_rate = in_rate;
	r->ratio_q32 = ((uint64_t)48000 << 32) / (uint64_t)in_rate;
}

/* 送入一帧 (mono: in[0]; stereo: in[0],in[1]) → 产出 0..cap 输出帧(stereo) */
static int rsmp_push(struct rsmp *r, int ch, const int16_t *in,
		     int16_t *out, int cap)
{
	int32_t c0 = in[0], c1 = ch > 1 ? in[1] : in[0];
	uint64_t old_floor, n;

	if (!r->primed) {
		r->prev[0] = c0;
		r->prev[1] = c1;
		r->primed = 1;
		r->out_acc = 0;
		r->out_k = 0;
		return 0;			/* 首帧建基准 */
	}
	old_floor = r->out_acc >> 32;
	r->out_acc += r->ratio_q32;
	n = (r->out_acc >> 32) - old_floor;	/* 本帧输出数 */
	if (n > (uint64_t)cap)
		n = cap;			/* 防御 (比率<cap 构造保证) */
	for (uint64_t j = 0; j < n; j++) {
		/* 相位 = (m×in_rate mod 48000)/48000 — 整数精确,
		 * 精确比率边界无 1-LSB 翻转 (m×Q32截断step 会翻) */
		uint64_t m = r->out_k + j;
		uint32_t ph = (uint32_t)((m * (uint64_t)r->in_rate) %
					 48000);
		uint32_t f = (uint32_t)(((uint64_t)ph << 16) / 48000);
		int32_t d0 = c0 - r->prev[0], d1 = c1 - r->prev[1];

		out[j * 2] = (int16_t)(r->prev[0] +
			 (int32_t)(((int64_t)d0 * f) >> 16));
		out[j * 2 + 1] = (int16_t)(r->prev[1] +
			 (int32_t)(((int64_t)d1 * f) >> 16));
	}
	r->out_k += n;
	r->prev[0] = c0;
	r->prev[1] = c1;
	return (int)n;
}

/* MP3 流式解码源: 整文件预读 RAM (JFFS2 NOR 读在解码循环内
 * 会毫秒级停顿 → xrun; ≤3MB 软限额, 128MB RAM 无压力;
 * 预读失败回退 fread 流式) */
#define MP3_INBUF_SZ	(16 * 1024)
struct mp3_src {
	mp3dec_t dec;
	uint8_t in[MP3_INBUF_SZ];
	size_t in_len;
	int16_t pcm[MINIMP3_MAX_SAMPLES_PER_FRAME];
	uint8_t *mem;			/* 整文件 RAM 预读 */
	size_t mem_len, mem_pos;
	int rate, ch;
	int eof;
};

static void mp3_src_init(struct mp3_src *m, FILE *fp)
{
	mp3dec_init(&m->dec);
	m->in_len = 0;
	m->rate = 0;
	m->ch = 1;
	m->eof = 0;
	free(m->mem);
	m->mem = NULL;
	m->mem_len = m->mem_pos = 0;
	fseek(fp, 0, SEEK_END);
	{
		long sz = ftell(fp);

		if (sz > 0 && sz <= 8 * 1024 * 1024) {
			m->mem = malloc((size_t)sz);
			if (m->mem) {
				fseek(fp, 0, SEEK_SET);
				if (fread(m->mem, 1, (size_t)sz, fp) ==
					    (size_t)sz)
					m->mem_len = (size_t)sz;
				else {
					free(m->mem);
					m->mem = NULL;
				}
			}
		}
	}
	fseek(fp, 0, SEEK_SET);
}

/* 解码一批帧样本 (原生采样率, 交织): 返回帧数, 0=EOF */
static int mp3_src_read(struct mp3_src *m, FILE *fp, int16_t *out)
{
	while (!m->eof) {
		mp3dec_frame_info_t info;
		int got = mp3dec_decode_frame(&m->dec, m->in, m->in_len,
					      m->pcm, &info);

		if (info.frame_bytes > 0) {
			memmove(m->in, m->in + info.frame_bytes,
				m->in_len - info.frame_bytes);
			m->in_len -= info.frame_bytes;
		}
		if (m->in_len < MP3_INBUF_SZ) {
			size_t add;

			if (m->mem) {
				size_t avail = m->mem_len - m->mem_pos;

				add = MP3_INBUF_SZ - m->in_len;
				if (add > avail)
					add = avail;
				memcpy(m->in + m->in_len,
				       m->mem + m->mem_pos, add);
				m->mem_pos += add;
			} else {
				add = fread(m->in + m->in_len, 1,
					    MP3_INBUF_SZ - m->in_len, fp);
			}
			m->in_len += add;
			if (add == 0 && info.frame_bytes == 0 && got == 0) {
				m->eof = 1;
				break;
			}
		}
		if (got > 0) {
			if (info.hz)
				m->rate = info.hz;
			if (info.channels)
				m->ch = info.channels;
			memcpy(out, m->pcm, got * m->ch * sizeof(int16_t));
			return got;
		}
	}
	return 0;
}

/* 淡出保持环: 末 AUD_FADE_OUT_MS@48k 帧, EOF 排空并线性淡出
 * (流式解码无法预知总长, 用保持环实现结尾淡出) */
#define HOLD_FRAMES	(48 * AUD_FADE_OUT_MS)
static int16_t hold_ring[HOLD_FRAMES * 2];
static int h_head, h_cnt;

/* 输出行缓冲: 满块一次 pcm_writei — 之前逐帧写 (48000 syscall/s,
 * 580MHz MIPS 上 50-120% CPU) 是 MP3 播放杂音/破音的根因 */
#define OUT_LINE_FRAMES	AUD_PERIOD_SZ
static int16_t out_line[OUT_LINE_FRAMES * 2];
static int out_fill;

static int line_flush(struct pcm *pcm)
{
	if (out_fill <= 0)
		return 0;
	if (pcm_writei(pcm, out_line, out_fill) < 0) {
		fault_set(FAULT_AOUT);	/* 播放写失败 (6.17) */
		return -1;
	}
	fault_clear(FAULT_AOUT);
	out_fill = 0;
	return 0;
}

/* 产出输出帧 (48k stereo): 淡入/音量定点应用, 先入保持环,
 * 环满弹出最旧入行缓冲, 行满整块写出; skip_out>0 时按断点续播丢弃.
 * 返回 -1=写失败 */
static int emit_out_frame(struct pcm *pcm, int16_t s0, int16_t s1,
			  int gain_q15, int64_t fpos, int64_t fin_frames,
			  int64_t *skip_out)
{
	if (skip_out && *skip_out > 0) {
		(*skip_out)--;
		return 0;
	}
	if (fin_frames > 0 && fpos < fin_frames)
		gain_q15 = (int32_t)((int64_t)gain_q15 * fpos / fin_frames);
	s0 = (int16_t)(((int32_t)s0 * gain_q15) >> 15);
	s1 = (int16_t)(((int32_t)s1 * gain_q15) >> 15);
	if (h_cnt == HOLD_FRAMES) {
		out_line[out_fill * 2] = hold_ring[h_head * 2];
		out_line[out_fill * 2 + 1] = hold_ring[h_head * 2 + 1];
		out_fill++;
		h_head = (h_head + 1) % HOLD_FRAMES;
		h_cnt--;
		if (out_fill == OUT_LINE_FRAMES) {
			if (line_flush(pcm) != 0)
				return -1;
		}
	}
	hold_ring[((h_head + h_cnt) % HOLD_FRAMES) * 2] = s0;
	hold_ring[((h_head + h_cnt) % HOLD_FRAMES) * 2 + 1] = s1;
	h_cnt++;
	return 0;
}

/* EOF 排空: 保持环经行缓冲线性淡出到零 (整块写出) */
static int drain_hold(struct pcm *pcm)
{
	int total = h_cnt, k, rc = 0;

	for (k = 0; k < total; k++) {
		int32_t g = 32767 - (int32_t)(32767LL * k /
					      (total > 0 ? total : 1));
		int16_t w0 = (int16_t)(((int32_t)hold_ring[h_head * 2] *
					g) >> 15);
		int16_t w1 = (int16_t)(((int32_t)hold_ring[h_head * 2 + 1] *
					g) >> 15);

		if (out_fill == OUT_LINE_FRAMES) {
			if (line_flush(pcm) != 0) {
				rc = -1;
				break;
			}
		}
		out_line[out_fill * 2] = w0;
		out_line[out_fill * 2 + 1] = w1;
		out_fill++;
		h_head = (h_head + 1) % HOLD_FRAMES;
		h_cnt--;
	}
	if (line_flush(pcm) != 0)
		rc = -1;
	h_cnt = 0;
	return rc;
}

/* WAV 单遍时长 (ms): 头解析 O(1); 失败 -1 */
static long wav_duration_ms(const char *path)
{
	FILE *fp = fopen(path, "rb");
	uint8_t hdr[512];
	int hdr_len, off, ck_size, data_off = 0;
	unsigned rate = 0, ch = 0, bits = 0;

	if (!fp)
		return -1;
	hdr_len = (int)fread(hdr, 1, sizeof(hdr), fp);
	fclose(fp);
	for (off = 12; off + 8 <= hdr_len; off += 8 + ck_size + (ck_size & 1)) {
		uint8_t *ck = hdr + off;

		ck_size = ck[4] | (ck[5] << 8) | (ck[6] << 16) | (ck[7] << 24);
		if (memcmp(ck, "fmt ", 4) == 0 && ck_size >= 16) {
			ch = ck[10] | (ck[11] << 8);
			rate = ck[12] | (ck[13] << 8) | (ck[14] << 16) |
			       (ck[15] << 24);
			bits = ck[22] | (ck[23] << 8);
		} else if (memcmp(ck, "data", 4) == 0) {
			data_off = ck_size;	/* data chunk 大小 */
			break;
		}
	}
	if (!rate || !ch || bits != 16 || !data_off)
		return -1;
	return (long)((long long)data_off * 1000 / (rate * ch * 2));
}

/* MP3 单遍时长 (ms): minimp3 预扫统计样本; 失败 -1 */
static long mp3_scan_duration_ms(const char *path)
{
	static struct mp3_src m;	/* 复用静态缓冲 (播放互斥: 下载期) */
	FILE *fp = fopen(path, "rb");
	long long samples = 0;
	int rate = 0, got;
	int16_t out[1152 * 2];

	if (!fp)
		return -1;
	mp3_src_init(&m, fp);
	while ((got = mp3_src_read(&m, fp, out)) > 0) {
		samples += got;
		if (m.rate)
			rate = m.rate;
	}
	fclose(fp);
	if (!rate || samples < 480)
		return -1;
	return (long)(samples * 1000 / rate);
}

/* 槽位音频单遍时长 (ms): .dur 缓存优先, 缺失现场算并缓存;
 * 主要给 voice_seq 反推 LED 滚动速度用 (播放与预扫互斥: 主线程) */
long audio_slot_duration_ms(int slot)
{
	char p[384];
	int fmt = audio_slot_format(slot);
	long dur;
	FILE *f;

	if (fmt < 0)
		return -1;
	snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, slot);
	f = fopen(p, "r");
	if (f) {
		if (fscanf(f, "%ld", &dur) == 1 && dur > 0) {
			fclose(f);
			return dur;
		}
		fclose(f);
	}
	slot_path(p, sizeof(p), slot, fmt);
	dur = fmt == 0 ? wav_duration_ms(p) : mp3_scan_duration_ms(p);
	if (dur > 0) {
		/* 缓存写 .dur — 绝不能写回音频源文件 (曾截断 slot WAV) */
		snprintf(p, sizeof(p), "%s/slot_%d.dur", aud_dir, slot);
		f = fopen(p, "w");
		if (f) {
			fprintf(f, "%ld\n", dur);
			fclose(f);
		}
	}
	return dur;
}

static void *play_thread_fn(void *arg)
{
	char **params = (char **)arg;
	char path[256];			/* 本地拷贝, 避免 use-after-free */
	uint8_t vol;
	FILE *fp;
	uint8_t hdr[512];
	int hdr_len, data_off = 0;
	int file_fmt = 0;		/* 1=WAV 2=MP3 */
	unsigned rate = 48000, ch = 1, bits = 16;
	struct pcm_config cfg;
	struct pcm *pcm;
	int i;

	int repeat;
	int play_round;
	uint32_t skip_s;
	uint32_t xrun0;
	uint64_t dec_cpu_ms = 0;	/* MP3 解码累计 CPU ms */
	int64_t total_out = 0;		/* 实际产出 48k 帧数 */
	uint64_t play_t0_ms = 0;	/* xrun 定位时间戳基准 */

	snprintf(path, sizeof(path), "%s", params[0]);
	vol = (uint8_t)atoi(params[1]);
	repeat = atoi(params[2]);
	skip_s = (uint32_t)atoi(params[3]);
	if (repeat < 1)
		repeat = 1;
	free(params[0]);
	free(params[1]);
	free(params[2]);
	free(params[3]);
	free(params);

	/* ==== V3.1.6 格式识别: WAV / MP3 (minimp3 解码) ==== */
	fp = fopen(path, "rb");
	if (!fp) {
		printf("audio: open %s failed\n", path);
		play_result = -1;
		play_running = 0;
		return NULL;
	}
	{
		uint8_t magic[12];
		size_t mn = fread(magic, 1, 12, fp);

		if (mn == 12 && memcmp(magic, "RIFF", 4) == 0 &&
		    memcmp(magic + 8, "WAVE", 4) == 0)
			file_fmt = 1;			/* WAV */
		else if ((mn >= 3 && memcmp(magic, "ID3", 3) == 0) ||
			 (mn >= 2 && magic[0] == 0xFF &&
			  (magic[1] & 0xE0) == 0xE0))
			file_fmt = 2;			/* MP3 */
		else {
			printf("audio: unknown format %s\n", path);
			fclose(fp);
			play_result = -2;
			play_running = 0;
			return NULL;
		}
	}
	rewind(fp);

	if (file_fmt == 1) {
		/* 解析 WAV 头 */
		hdr_len = fread(hdr, 1, sizeof(hdr), fp);
		{
			int off = 12;

			while (off + 8 <= hdr_len) {
				uint8_t *ck = hdr + off;
				int ck_size = ck[4] | (ck[5] << 8) |
					      (ck[6] << 16) | (ck[7] << 24);

				if (memcmp(ck, "fmt ", 4) == 0 && ck_size >= 16) {
					ch = ck[10] | (ck[11] << 8);
					rate = ck[12] | (ck[13] << 8) |
					       (ck[14] << 16) | (ck[15] << 24);
					bits = ck[22] | (ck[23] << 8);
				} else if (memcmp(ck, "data", 4) == 0) {
					data_off = off + 8;
					break;
				}
				off += 8 + ck_size + (ck_size & 1);
			}
		}
		if (data_off == 0 || bits != 16 || ch < 1 || ch > 2) {
			printf("audio: WAV bad (bits=%u ch=%u)\n", bits, ch);
			fclose(fp);
			play_result = -2;
			play_running = 0;
			return NULL;
		}
	} else {
		/* MP3: 采样率/声道首帧解码后确定, 重采样自动适配 */
		ch = 1;
		rate = 48000;
	}
	printf("audio: play %s (%s ch=%u rate=%u vol=%u)\n", path,
	       file_fmt == 1 ? "wav" : "mp3", ch, rate, vol);

	/* 用持久 PCM handle (启动时打开, 避免运行时 open 失败) */
	if (persistent_pcm && pcm_is_ready(persistent_pcm)) {
		pcm = persistent_pcm;
	} else {
		/* 回退: 尝试打开 */
		memset(&cfg, 0, sizeof(cfg));
		cfg.channels = 2;
		cfg.rate = 48000;
		cfg.format = PCM_FORMAT_S16_LE;
		cfg.period_size = AUD_PERIOD_SZ;
		cfg.period_count = AUD_PERIOD_CNT;
		cfg.start_threshold = AUD_PERIOD_SZ;
		cfg.stop_threshold = AUD_PERIOD_SZ * AUD_PERIOD_CNT;

		pcm = pcm_open(0, 0, PCM_OUT, &cfg);
		if (!pcm_is_ready(pcm)) {
			printf("audio: pcm_open failed: %s\n",
			       pcm_get_error(pcm));
			pcm_close(pcm);
			fclose(fp);
			play_result = -3;
			play_running = 0;
			return NULL;
		}
	}

	xrun0 = pcm_get_underruns(pcm);
	{
		uint64_t ps = sys_ms();

		play_t0_ms = ps;
	}

	/* ==== 统一播放: WAV/MP3 → 重采样 48k stereo → persistent PCM
	 * Pop 抑制: 每遍 200ms 前导静默 + 80ms 淡入 + 50ms 淡出(保持环)
	 * 断点续播 skip_s: 按输出帧丢弃 (两种格式统一)
	 * 性能: 定点重采样 + 行缓冲整块写 (MP3 播放破音修复) ==== */
	{
		static struct mp3_src msrc;		/* 单播放线程 */
		int16_t src[1152 * 2];		/* 原生帧 (≤1152帧×2ch) */
		int64_t skip_out = (int64_t)skip_s * 48000;
		int gain_q15 = vol >= 10 ? 32767 : (vol << 15) / 10;

		for (play_round = 0; play_round < repeat; play_round++) {
			struct rsmp rs;
			int src_rate = rate;
			int64_t fpos = 0;
			int64_t fin_frames =
				(int64_t)48000 * AUD_FADE_IN_MS / 1000;
			uint64_t last_write_ms = sys_ms();

			h_head = h_cnt = 0;
			out_fill = 0;
			if (file_fmt == 1)
				rsmp_init(&rs, src_rate);	/* WAV 头率 */
			else
				memset(&rs, 0, sizeof(rs));	/* MP3 首帧后定 */
			/* 遍间隔: 50ms sleep + 前导静默阻塞写 (卡速节奏)
			 * 补足间隙 — 原 200ms sleep 会排干 170ms 缓冲
			 * → 遍边界 xrun (静音内容, 听感无害, 计数不美) */
			if (play_round > 0)
				usleep(50000);
			if (file_fmt == 1) {
				fseek(fp, data_off, SEEK_SET);
			} else {
				mp3_src_init(&msrc, fp);
				src_rate = 0;		/* 首帧后确定 */
			}

			/* 前导静默: codec 唤醒稳定窗 (200ms, 48k 帧) */
			{
				int16_t zeros[512];
				int frames = 48000 * AUD_LEAD_MS / 1000;

				memset(zeros, 0, sizeof(zeros));
				while (frames > 0) {
					int n = frames < 256 ? frames : 256;

					if (pcm_writei(pcm, zeros, n) < 0)
						goto play_done;
					frames -= n;
				}
			}

			for (;;) {
				int n, sch;
				int16_t *sp;

				if (play_stop_flag) {
					printf("audio: stop requested\n");
					goto play_done;
				}
				if (file_fmt == 1) {
					n = (int)(fread(src, 1, 1152 * ch * 2,
							fp) / (ch * 2));
					sch = ch;
					sp = src;
				} else {
					uint64_t t0 = sys_ms();

					n = mp3_src_read(&msrc, fp, src);
					dec_cpu_ms += sys_ms() - t0;
					sch = msrc.ch;
					sp = src;
					if (src_rate == 0 && n > 0) {
						src_rate = msrc.rate;
						rsmp_init(&rs, src_rate);
						printf("audio: mp3 %dHz %dch\n",
						       src_rate, sch);
					}
				}
				if (n <= 0)
					break;		/* EOF → 淡出排空 */

				for (i = 0; i < n; i++) {
					int16_t out[16 * 2];
					int on = rsmp_push(&rs, sch,
							   sp + i * sch,
							   out, 16);
					int k;

					for (k = 0; k < on; k++) {
						if (emit_out_frame(pcm,
							       out[k * 2],
							       out[k * 2 + 1],
							       gain_q15,
							       fpos,
							       fin_frames,
							       &skip_out) != 0)
							goto play_done;
						fpos++;
					}
				}

				/* xrun 定位: 变化即打印 (相对本遍起点) */
				{
					static unsigned int xr_last;
					unsigned int xr = pcm_get_underruns(pcm);

					if (xr != xr_last) {
						printf("audio: xrun +%u @%lums\n",
						       xr - xr_last,
						       (unsigned long)(sys_ms() -
								       play_t0_ms));
						xr_last = xr;
					}
				}

				/* 超时保护: 每次写入不超过 5 秒间隔 */
				if (sys_ms() - last_write_ms > 5000) {
					printf("audio: write timeout, abort\n");
					goto play_done;
				}
				last_write_ms = sys_ms();
			}
			total_out += fpos;

			/* EOF: 排空保持环并线性淡出 */
			if (drain_hold(pcm) != 0)
				goto play_done;
		}
	}
play_done:
	{
		uint32_t xrun_end = pcm_get_underruns(pcm);

		/* 停止 PCM DMA — 防止下次使用时死锁 */
		if (pcm == persistent_pcm) {
			pcm_stop(pcm);	/* DROP: 停 DMA, 丢弃残留数据 */
		} else {
			pcm_close(pcm);
		}
		fclose(fp);
		usleep(300000);
		printf("audio: done xruns=%u (was %u) dec=%lums play=%lldms\n",
		       xrun_end, xrun0,
		       (unsigned long)dec_cpu_ms,
		       (long long)(total_out * 1000 / 48000));
	}
	play_result = 0;
	play_running = 0;
	play_stop_flag = 0;
	return NULL;
}

/* 启动播放线程 (非阻塞). 返回 0=线程已启动 */
int audio_play_file(const char *path, uint8_t volume, int repeat)
{
	return audio_play_file_seek(path, volume, repeat, 0);
}

/* 带 WAV 数据偏移的播放 (6.9 断点续播: skip_s 秒处开始) */
int audio_play_file_seek(const char *path, uint8_t volume, int repeat,
			 uint32_t skip_s)
{
	char **params;
	char vol_str[8];

	if (play_running)
		return -1;	/* 已在播放 */
	if (repeat < 1)
		repeat = 1;

	params = malloc(4 * sizeof(char *));
	params[0] = strdup(path);
	snprintf(vol_str, sizeof(vol_str), "%u", volume);
	params[1] = strdup(vol_str);
	snprintf(vol_str, sizeof(vol_str), "%d", repeat);
	params[2] = strdup(vol_str);
	snprintf(vol_str, sizeof(vol_str), "%u", skip_s);
	params[3] = strdup(vol_str);

	play_result = -1;
	play_stop_flag = 0;
	play_running = 1;

	if (pthread_create(&play_thread, NULL, play_thread_fn, params) != 0) {
		printf("audio: pthread_create failed\n");
		free(params[0]);
		free(params[1]);
		free(params[2]);
		free(params[3]);
		free(params);
		play_running = 0;
		return -1;
	}
	pthread_detach(play_thread);
	return 0;
}

/* 播放是否完成: 1=完成 0=播放中 -1=未开始 */
int audio_player_done(void)
{
	if (!play_running && play_result != -1)
		return 1;
	if (!play_running)
		return -1;
	return 0;
}

void audio_player_stop(void)
{
	if (!play_running)
		return;
	play_stop_flag = 1;
	/* 信号踢醒可能阻塞在 pcm_writei 内核 ioctl 中的线程
	 * (处理器无 SA_RESTART, ioctl 以 EINTR 返回, 线程退出) */
	pthread_kill(play_thread, SIGUSR1);
}

/* 关机路径: 停码流; 无噪声的 VMID 弱偏置由内核在 fd close 完成 */
void audio_shutdown(void)
{
	if (persistent_pcm && pcm_is_ready(persistent_pcm))
		pcm_stop(persistent_pcm);
}

int audio_play_direct(const char *path, uint8_t vol)
{
	return audio_play_file(path, vol, 1);
}


static int audio_sysinit(void)
{
	struct pcm_config cfg;
	struct sigaction sa;

	/* SIGUSR1: 用于踢醒阻塞在音频 ioctl 的线程 */
	memset(&sa, 0, sizeof(sa));
	sa.sa_handler = audio_sig_handler;
	sigemptyset(&sa.sa_mask);
	sa.sa_flags = 0;		/* 无 SA_RESTART: 中断阻塞 syscall */
	sigaction(SIGUSR1, &sa, NULL);

	snprintf(aud_dir, sizeof(aud_dir), "%s/audio",
		 conf_get("voice_dir", "/voice-led"));
	mkdir(aud_dir, 0755);
	printf("audio: slots=%d dir=%s\n", SLOT_MAX, aud_dir);

	/* 启动时打开 PCM 并保持 (运行时 open 会因 TLS/MQTT 状态而失败) */
	memset(&cfg, 0, sizeof(cfg));
	cfg.channels = 2;	/* stereo (硬件要求) */
	cfg.rate = 48000;
	cfg.format = PCM_FORMAT_S16_LE;
	cfg.period_size = AUD_PERIOD_SZ;
	cfg.period_count = AUD_PERIOD_CNT;
	cfg.start_threshold = AUD_PERIOD_SZ;
	cfg.stop_threshold = AUD_PERIOD_SZ * AUD_PERIOD_CNT;

	persistent_pcm = pcm_open(0, 0, PCM_OUT, &cfg);
	if (pcm_is_ready(persistent_pcm)) {
		/* 内核 es8311_pcm_startup 上电时序无噪声 (实测),
		 * codec 唤醒稳定窗由每次播放的 200ms 前导静默覆盖 */
		printf("audio: persistent pcm OK\n");
	} else {
		printf("audio: persistent pcm FAILED: %s\n",
		       pcm_get_error(persistent_pcm));
		pcm_close(persistent_pcm);
		persistent_pcm = NULL;
		fault_set(FAULT_AOUT);	/* codec/播放设备不可用 (6.17) */
	}
	return 0;
}
initcall_app(audio_sysinit);

/* ===== 6.9 对讲拉流播放: mono 48k → stereo 写入 persistent PCM =====
 * 调用方: intercom 网络线程 (对讲期间 WAV 播放器已暂停, 独占写入) */
int audio_intercom_write(const int16_t *mono, int frames)
{
	static const int CHUNK = AUD_PERIOD_SZ;	/* 1024 帧 ≈ 21ms */
	int16_t sbuf[AUD_PERIOD_SZ * 2];
	uint8_t vol;
	double volume;
	int done = 0;

	if (!persistent_pcm || !pcm_is_ready(persistent_pcm))
		return -1;
	if (frames <= 0)
		return 0;

	{
		uint8_t mode, voice, led;

		trigger_get_state(&mode, &voice, &led, &vol);
	}
	volume = vol >= 10 ? 1.0 : vol / 10.0;

	while (done < frames) {
		int n = frames - done;
		int i, w;

		if (n > CHUNK)
			n = CHUNK;
		for (i = 0; i < n; i++) {
			int32_t s = (int32_t)(mono[done + i] * volume);

			if (s > 32767)
				s = 32767;
			else if (s < -32768)
				s = -32768;
			sbuf[i * 2] = (int16_t)s;
			sbuf[i * 2 + 1] = (int16_t)s;
		}
		w = pcm_writei(persistent_pcm, sbuf, n);
		if (w < 0) {
			printf("audio: intercom writei fail: %s\n",
			       pcm_get_error(persistent_pcm));
			fault_set(FAULT_AOUT);	/* 播放写失败 (6.17) */
			return -1;
		}
		fault_clear(FAULT_AOUT);
		done += n;
	}
	return done;
}

/* 对讲结束: 停 DMA 清残留 (下次 WAV 播放重新启动) */
void audio_intercom_done(void)
{
	if (persistent_pcm && pcm_is_ready(persistent_pcm))
		pcm_stop(persistent_pcm);
}

/* 对讲播放累计 underrun 次数 (延迟守护/欠载诊断) */
unsigned int audio_intercom_underruns(void)
{
	if (!persistent_pcm)
		return 0;
	return pcm_get_underruns(persistent_pcm);
}