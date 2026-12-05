#include <subsystems/audio.h>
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
#include <signal.h>
#include <errno.h>

#define MP3_MAX 3
#define MP3_DIR_SZ 128

static char mp3_dir[MP3_DIR_SZ];
static uint8_t mp3_volume = 5;
static int playing = 0;

static int mp3_count(void)
{
	int n = 0, i;
	char path[MP3_DIR_SZ + 32];

	for (i = 1; i <= MP3_MAX; i++) {
		snprintf(path, sizeof(path), "%s/mp3_%d.mp3", mp3_dir, i);
		if (access(path, F_OK) == 0)
			n++;
	}
	return n;
}

static int mp3_next_slot(void)
{
	int i;
	char path[MP3_DIR_SZ + 32];

	for (i = 1; i <= MP3_MAX; i++) {
		snprintf(path, sizeof(path), "%s/mp3_%d.mp3", mp3_dir, i);
		if (access(path, F_OK) != 0)
			return i;
	}
	return -1;
}

static int mp3_slot_of(uint64_t seq)
{
	(void)seq;
	return mp3_next_slot();
}

int audio_mp3_download(uint64_t seq, const char *url, const uint8_t *sm3, const char *ver)
{
	char path[MP3_DIR_SZ + 32];
	int slot, ret;
	uint8_t digest[32];

	(void)ver;
	slot = mp3_slot_of(seq);
	if (slot < 0) {
		printf("audio: MP3 slotbit full (3/3)\n");
		return -1;
	}

	snprintf(path, sizeof(path), "%s/mp3_%d.mp3", mp3_dir, slot);
	printf("audio: download MP3 → %s\n", path);
	proto_send_progress(seq, 0x04, 0x01, 0, 0x00, NULL, 0);	/* 已接收 */
	proto_send_progress(seq, 0x04, 0x02, 0, 0x00, NULL, 0);

	ret = https_get_file(url, path, conf_get("ca_cert", ""), NULL, NULL);
	if (ret != 200) {
		printf("audio: downloadfailed (%d)\n", ret);
		proto_send_progress(seq, 0x04, 0x07, 0, 0x05, NULL, 0);
		unlink(path);
		return -1;
	}
	proto_send_progress(seq, 0x04, 0x02, 100, 0x00, NULL, 0);

	proto_send_progress(seq, 0x04, 0x03, 0, 0x00, NULL, 0);
	if (sm3_file(path, digest) != 0 ||
	    memcmp(digest, sm3, 32) != 0) {
		printf("audio: SM3 verifyfailed\n");
		proto_send_progress(seq, 0x04, 0x07, 0, 0x04, NULL, 0);
		unlink(path);
		return -1;
	}
	proto_send_progress(seq, 0x04, 0x03, 100, 0x00, NULL, 0);

	printf("audio: MP3 savedslotbit %d ( %d/%d)\n", slot, mp3_count(), MP3_MAX);
	proto_send_progress(seq, 0x04, 0x06, 100, 0x00, NULL, 0);
	return 0;
}

int audio_mp3_clear(void)
{
	int i;
	char path[MP3_DIR_SZ + 32];

	for (i = 1; i <= MP3_MAX; i++) {
		snprintf(path, sizeof(path), "%s/mp3_%d.mp3", mp3_dir, i);
		unlink(path);
	}
	printf("audio: MP3 cleared\n");
	return 0;
}

int audio_mp3_count(void)
{
	return mp3_count();
}

int audio_play_start(void)
{
	if (mp3_count() == 0) {
		printf("audio: no MP3 text , noplay\n");
		return -1;
	}
	playing = 1;
	printf("audio: startplay (%d text , %d)\n", mp3_count(), mp3_volume);
	return 0;
}

int audio_play_stop(void)
{
	playing = 0;
	printf("audio: stopplay\n");
	return 0;
}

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

void audio_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
	const uint8_t *val;
	uint16_t vlen;

	if (op == 0x01) {
		uint8_t tlv[64];
		struct tlv_writer w;

		tlv_writer_init(&w, tlv, sizeof(tlv));
		/* 简化: 返回数量 */
		tlv_add_u8(&w, 0x36, mp3_count());
		proto_send_ack(seq, 0x02, 0x01, 0x00, tlv, w.len);
	} else if (op == 0x02) {
		if (tlv_find(params, param_len, 0x03, &val, &vlen) == 0 && vlen >= 1)
			audio_set_volume(val[0]);
		proto_send_ack(seq, 0x02, 0x02, 0x00, NULL, 0);
	} else if (op == 0x03) {
		if (tlv_find(params, param_len, 0x36, &val, &vlen) == 0 && vlen >= 1 && val[0] == 0x01) {
			/* 修订5 6.2: 先 0x82 接收确认, 清空后 0x84 最终结果 */
			proto_send_ack(seq, 0x02, 0x03, 0x00, NULL, 0);
			mqtt_flush_tx(online_mqtt());
			audio_mp3_clear();
			proto_send_progress(seq, 0x04, 0x06, 100, 0x00, NULL, 0);
		} else {
			proto_send_ack(seq, 0x02, 0x03, 0x01, NULL, 0);
		}
	} else {
		proto_send_ack(seq, 0x02, op, 0x02, NULL, 0);
	}
}

void audio_handle_download(uint64_t seq, const char *url, const uint8_t *sm3)
{
	audio_mp3_download(seq, url, sm3, "");
}

/* === WAV 播放 (参考 audio_test, 直接在主进程播放) === */

#include <fcntl.h>
#include <tinyalsa/pcm.h>

#define AUD_PERIOD_SZ	1024
#define AUD_PERIOD_CNT	4

/* === WAV 播放 (pthread 线程, 不用 fork/system) === */

#include <fcntl.h>
#include <pthread.h>
#include <tinyalsa/pcm.h>

#define AUD_PERIOD_SZ	1024
#define AUD_PERIOD_CNT	4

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
static void *play_thread_fn(void *arg)
{
	char **params = (char **)arg;
	char path[256];			/* 本地拷贝, 避免 use-after-free */
	uint8_t vol;
	FILE *fp;
	uint8_t hdr[512];
	int hdr_len, data_off = 0;
	unsigned rate = 48000, ch = 1, bits = 16;
	struct pcm_config cfg;
	struct pcm *pcm;
	int16_t buf[4096];
	double volume;
	int i;

	int repeat;
	int play_round;

	snprintf(path, sizeof(path), "%s", params[0]);
	vol = (uint8_t)atoi(params[1]);
	repeat = atoi(params[2]);
	if (repeat < 1)
		repeat = 1;
	volume = vol >= 10 ? 1.0 : vol / 10.0;
	free(params[0]);
	free(params[1]);
	free(params[2]);
	free(params);

	/* 解析 WAV */
	fp = fopen(path, "rb");
	if (!fp) {
		printf("audio: open %s failed\n", path);
		play_result = -1;
		play_running = 0;
		return NULL;
	}
	hdr_len = fread(hdr, 1, sizeof(hdr), fp);
	{
		int off = 12;
		while (off + 8 <= hdr_len) {
			uint8_t *ck = hdr + off;
			int ck_size = ck[4] | (ck[5]<<8) | (ck[6]<<16) | (ck[7]<<24);
			if (memcmp(ck, "fmt ", 4) == 0 && ck_size >= 16) {
				ch = ck[10] | (ck[11]<<8);
				rate = ck[12] | (ck[13]<<8) | (ck[14]<<16) | (ck[15]<<24);
				bits = ck[22] | (ck[23]<<8);
			} else if (memcmp(ck, "data", 4) == 0) {
				data_off = off + 8;
				break;
			}
			off += 8 + ck_size + (ck_size & 1);
		}
	}
	if (data_off == 0 || bits != 16) {
		printf("audio: WAV bad (bits=%u)\n", bits);
		fclose(fp);
		play_result = -2;
		play_running = 0;
		return NULL;
	}
	fseek(fp, data_off, SEEK_SET);
	printf("audio: play %s (ch=%u rate=%u vol=%u)\n", path, ch, rate, vol);

	/* 用持久 PCM handle (启动时打开, 避免运行时 open 失败) */
	if (persistent_pcm && pcm_is_ready(persistent_pcm)) {
		pcm = persistent_pcm;
	} else {
		/* 回退: 尝试打开 */
		memset(&cfg, 0, sizeof(cfg));
		cfg.channels = ch;
		cfg.rate = rate;
		cfg.format = PCM_FORMAT_S16_LE;
		cfg.period_size = AUD_PERIOD_SZ;
		cfg.period_count = AUD_PERIOD_CNT;
		cfg.start_threshold = AUD_PERIOD_SZ;
		cfg.stop_threshold = AUD_PERIOD_SZ * AUD_PERIOD_CNT;

		pcm = pcm_open(0, 0, PCM_OUT, &cfg);
		if (!pcm_is_ready(pcm)) {
			printf("audio: pcm_open failed: %s\n", pcm_get_error(pcm));
			pcm_close(pcm);
			fclose(fp);
			play_result = -3;
			play_running = 0;
			return NULL;
		}
	}

	/* 播放 repeat 遍 (音频×文字同步: 音效播 2 遍 ≈ 文字走完屏幕)
	 * Pop 抑制(测试配方): 每遍 200ms 前导静默 + 80ms 淡入 + 50ms 淡出 */
	{
		int64_t data_frames = 0;
		int64_t file_size;

		fseek(fp, 0, SEEK_END);
		file_size = ftell(fp);
		if (file_size > data_off)
			data_frames = (file_size - data_off) / (2 * ch);

		for (play_round = 0; play_round < repeat; play_round++) {
			int64_t fpos = 0;		/* 本遍已播帧位置 */
			int64_t fin_frames =
				(int64_t)rate * AUD_FADE_IN_MS / 1000;
			int64_t fout_frames =
				(int64_t)rate * AUD_FADE_OUT_MS / 1000;
			uint64_t last_write_ms = sys_ms();

			if (play_round > 0)
				usleep(200000);		/* 遍间 200ms */
			fseek(fp, data_off, SEEK_SET);

			/* 前导静默: codec 唤醒稳定窗 (200ms) */
			{
				int16_t zeros[512];	/* 256 stereo 帧 */
				int frames = (int)(rate * AUD_LEAD_MS / 1000);

				memset(zeros, 0, sizeof(zeros));
				while (frames > 0) {
					int n = frames < 256 ? frames : 256;

					if (pcm_writei(pcm, zeros, n) < 0)
						goto play_done;
					frames -= n;
				}
			}

			for (;;) {
				double g0 = 1.0, g1 = 1.0;
				size_t want = ch == 1 ? 4096 : sizeof(buf);
				size_t got;
				int frames;

				if (play_stop_flag) {
					printf("audio: stop requested\n");
					goto play_done;
				}
				got = fread(buf, 1, want, fp);
				if (got == 0)
					break;
				if (volume < 1.0) {
					int n = got / 2;
					for (i = 0; i < n; i++)
						buf[i] = (int16_t)(buf[i] * volume);
				}

				frames = (int)(got / (2 * ch));
				if (data_frames > 0) {
					/* 淡入包络: [0, fin) */
					if (fpos < fin_frames)
						g0 = (double)fpos / fin_frames;
					if (fpos + frames < fin_frames)
						g1 = (double)(fpos + frames) / fin_frames;
					else if (fpos < fin_frames)
						g1 = 1.0;
					/* 淡出包络: [total-fout, total) */
					if (fpos + frames > data_frames - fout_frames) {
						double d0 = (double)(data_frames - fpos) / fout_frames;
						double d1 = (double)(data_frames - fpos - frames) / fout_frames;

						if (d0 > 1.0) d0 = 1.0;
						if (d1 < 0.0) d1 = 0.0;
						g0 *= d0;
						g1 *= d1;
					}
				}

				if (ch == 1) {
					int16_t sbuf[4096];
					int mono_n = got / 2;
					int fi;

					if (mono_n > 2048)
						mono_n = 2048;
					for (fi = 0; fi < mono_n; fi++) {
						double t = frames > 0 ?
							(double)fi / frames : 1.0;
						double g = g0 + (g1 - g0) * t;

						sbuf[fi * 2] = (int16_t)(buf[fi] * g);
						sbuf[fi * 2 + 1] = sbuf[fi * 2];
					}
					if (pcm_writei(pcm, sbuf, mono_n) < 0)
						goto play_done;
				} else {
					int fi;
					int sframes = frames;

					for (fi = 0; fi < sframes; fi++) {
						double t = frames > 0 ?
							(double)fi / frames : 1.0;
						double g = g0 + (g1 - g0) * t;

						buf[fi * 2] = (int16_t)(buf[fi * 2] * g);
						buf[fi * 2 + 1] = (int16_t)(buf[fi * 2 + 1] * g);
					}
					if (pcm_writei(pcm, buf, sframes) < 0)
						goto play_done;
				}
				fpos += frames;

				/* 超时保护: 每次写入不超过 5 秒间隔 */
				if (sys_ms() - last_write_ms > 5000) {
					printf("audio: write timeout, abort\n");
					goto play_done;
				}
				last_write_ms = sys_ms();
			}
		}
	}
play_done:

	/* 停止 PCM DMA — 防止下次使用时死锁 */
	if (pcm == persistent_pcm) {
		pcm_stop(pcm);	/* DROP: 停 DMA, 丢弃残留数据 */
	} else {
		pcm_close(pcm);
	}
	fclose(fp);
	usleep(300000);
	printf("audio: done\n");
	play_result = 0;
	play_running = 0;
	play_stop_flag = 0;
	return NULL;
}

/* 启动播放线程 (非阻塞). 返回 0=线程已启动 */
int audio_play_file(const char *path, uint8_t volume, int repeat)
{
	char **params;
	char vol_str[8];

	if (play_running)
		return -1;	/* 已在播放 */
	if (repeat < 1)
		repeat = 1;

	params = malloc(3 * sizeof(char *));
	params[0] = strdup(path);
	snprintf(vol_str, sizeof(vol_str), "%u", volume);
	params[1] = strdup(vol_str);
	snprintf(vol_str, sizeof(vol_str), "%d", repeat);
	params[2] = strdup(vol_str);

	play_result = -1;
	play_stop_flag = 0;
	play_running = 1;

	if (pthread_create(&play_thread, NULL, play_thread_fn, params) != 0) {
		printf("audio: pthread_create failed\n");
		free(params[0]);
		free(params[1]);
		free(params[2]);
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

/* === 文字库 (与语音文件 1:1) === */

static const char *def_texts[] = {
	"\xe6\xa3\xae\xe6\x9e\x97\xe9\x98\xb2\xe7\x81\xab\xef\xbc\x8c\xe4\xba\xba\xe4\xba\xba\xe6\x9c\x89\xe8\xb4\xa3",
	"\xe9\x98\xb2\xe7\x81\xab\xe5\xae\x89\xe5\x85\xa8\xef\xbc\x8c\xe4\xba\xba\xe4\xba\xba\xe9\x81\xb5\xe5\xae\x88",
	"\xe7\xa6\x81\xe6\xad\xa2\xe6\x90\xba\xe5\xb8\xa6\xe6\x98\x93\xe7\x87\x83\xe6\x98\x93\xe7\x88\x86\xe7\x89\xa9\xe5\x93\x81\xe8\xbf\x9b\xe5\x85\xa5\xe6\xa3\xae\xe6\x9e\x97",
};

#define VOICE_MAX 3

int voice_text_get(int slot, char *buf, int cap)
{
	char path[160];
	FILE *fp;

	if (slot < 1 || slot > VOICE_MAX || !buf || cap < 2)
		return -1;
	snprintf(path, sizeof(path), "%s/text_%d.txt", mp3_dir, slot);
	fp = fopen(path, "r");
	if (fp) {
		if (fgets(buf, cap, fp)) {
			int n = strcspn(buf, "\r\n");
			buf[n] = '\0';
			fclose(fp);
			if (buf[0])
				return 0;
		} else {
			fclose(fp);
		}
	}
	snprintf(buf, cap, "%s", def_texts[slot - 1]);
	return 0;
}

static void voice_texts_init(void)
{
	int i;

	for (i = 1; i <= VOICE_MAX; i++) {
		char path[160];
		FILE *fp;

		snprintf(path, sizeof(path), "%s/text_%d.txt", mp3_dir, i);
		if (access(path, F_OK) == 0)
			continue;
		fp = fopen(path, "w");
		if (fp) {
			fprintf(fp, "%s\n", def_texts[i - 1]);
			fclose(fp);
		}
	}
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

	snprintf(mp3_dir, sizeof(mp3_dir), "%s", conf_get("voice_dir", "/voice"));
	voice_texts_init();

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
	}
	return 0;
}
initcall_app(audio_sysinit);