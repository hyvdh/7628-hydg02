#ifndef SUB_AUDIO_H
#define SUB_AUDIO_H
#include <stdint.h>
#include <sys/types.h>

int audio_mp3_download(uint64_t seq, const char *url, const uint8_t *sm3, const char *ver);
int audio_mp3_clear(void);
int audio_mp3_count(void);
int audio_play_start(void);
int audio_play_stop(void);
void audio_set_volume(uint8_t vol);
uint8_t audio_get_volume(void);
void audio_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
void audio_handle_download(uint64_t seq, const char *url, const uint8_t *sm3);

/* WAV 播放引擎 (fork 子进程, 非阻塞) */
void audio_shutdown(void);		/* 关机静音: pop 抑制 */
int audio_play_direct(const char *path, uint8_t vol);
int audio_play_file(const char *path, uint8_t volume, int repeat);
int audio_player_done(void);		/* 1=完成 0=播放中 -1=无 */
void audio_player_stop(void);

/* 文字库 (与语音文件 1:1) */
int voice_text_get(int slot, char *buf, int cap);

#endif
