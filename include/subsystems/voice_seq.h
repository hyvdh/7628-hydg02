#ifndef SUBSYS_VOICE_SEQ_H
#define SUBSYS_VOICE_SEQ_H

#include <stdint.h>

/* 播报断点 (内部管理; Tag 0x31/0x32 协议停用) */
struct seq_breakpoint {
	uint8_t track;
	uint16_t elapsed_s;
};

/* 雷达联动序列 (voice_seq.c) */
int voice_seq_try_start(uint8_t source);
uint8_t voice_seq_active(void);	/* 序列进行中(LED/音频播放) = 1 */
void voice_seq_set_cooldown(uint32_t seconds);
uint32_t voice_seq_get_cooldown(void);
void voice_seq_set_record(uint8_t on);
uint8_t voice_seq_get_record(void);

/* 6.1 单位时间次数上限 (Tag 0x43 窗口秒 / Tag 0x44 最大次数) */
void voice_seq_set_count_limit(uint32_t win_s, uint16_t max_cnt);
void voice_seq_get_count_limit(uint32_t *win_s, uint16_t *max_cnt);

/* 6.9 对讲抢占: 暂停当前播报并取断点.
 * 返回 0=已暂停(有播报被打断); 1=无播报无需暂停 */
int voice_seq_pause(struct seq_breakpoint *bp);

/* 0x06 开始时先设置 Tag 0x32 恢复策略 (暂停的断点文件带上) */
void voice_seq_set_pending_policy(uint8_t policy);

/* 6.9 对讲结束: 按策略恢复播报.
 * policy: 0x00 断点/0x01 当前曲目/0x02 第一首 (对讲内部用, 不上报)
 * 返回 0=已恢复; 1=无可恢复 */
int voice_seq_resume(uint8_t policy, const struct seq_breakpoint *bp,
		     struct seq_breakpoint *bp_out);

void voice_seq_factory_reset(void);

#endif
