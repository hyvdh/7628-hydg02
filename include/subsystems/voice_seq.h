#ifndef SUBSYS_VOICE_SEQ_H
#define SUBSYS_VOICE_SEQ_H

#include <stdint.h>

/* 雷达联动序列 (voice_seq.c) */
int voice_seq_try_start(uint8_t source);
uint8_t voice_seq_active(void);	/* 序列进行中(LED/音频播放) = 1 */
void voice_seq_set_cooldown(uint32_t seconds);
uint32_t voice_seq_get_cooldown(void);
void voice_seq_set_record(uint8_t on);
uint8_t voice_seq_get_record(void);
void voice_seq_factory_reset(void);

#endif
