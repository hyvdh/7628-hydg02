#ifndef SUB_AUDIO_H
#define SUB_AUDIO_H
#include <stdint.h>
#include <sys/types.h>

/* V3.1.6 6.2 槽位音频: /voice-led/audio/slot_N.wav|.mp3 (匹配码=槽位号) */
void audio_set_volume(uint8_t vol);
uint8_t audio_get_volume(void);
void audio_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
void audio_handle_download(uint64_t seq, const char *url, const uint8_t *sm3,
			   int slot);
int audio_slot_format(int slot);			/* 0=wav 1=mp3 -1=无 */
int audio_slot_path(int slot, char *buf, int sz);	/* 播放路径 */
void audio_factory_reset(void);		/* 出厂: 清槽位音频 */

/* 槽位音频单遍时长 (ms): .dur 缓存/头解析/MP3 预扫; 无音频 -1
 * (voice_seq 反推 LED 滚动速度用) */
long audio_slot_duration_ms(int slot);

/* WAV 播放引擎 (fork 子进程, 非阻塞) */
void audio_shutdown(void);		/* 关机静音: pop 抑制 */
int audio_play_direct(const char *path, uint8_t vol);
int audio_play_file(const char *path, uint8_t volume, int repeat);
/* 6.9 断点续播: 从 skip_s 秒处开始播放 */
int audio_play_file_seek(const char *path, uint8_t volume, int repeat,
			 uint32_t skip_s);
int audio_player_done(void);		/* 1=完成 0=播放中 -1=无 */
void audio_player_stop(void);

/* 6.9 对讲拉流播放: mono 48k 帧 → stereo persistent PCM (网络线程调用) */
int audio_intercom_write(const int16_t *mono, int frames);
void audio_intercom_done(void);	/* 会话结束停 DMA */
unsigned int audio_intercom_underruns(void);	/* 累计 xrun (诊断) */

#endif
