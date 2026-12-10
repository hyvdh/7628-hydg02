#ifndef SUB_TIMER_H
#define SUB_TIMER_H
#include <stdint.h>

/* 6.7 播报时间段控制: 当前北京时间是否在任一时间段内
 * (限制关闭返回 1; 时钟无效且开启限制返回 0) */
int timer_in_window(void);

/* 0x02 / 功能码 0x07 入口 (查询/整组设置) */
void timer_handle_cmd(uint64_t seq, uint8_t op,
		      const uint8_t *params, int param_len);

/* 恢复出厂默认 (开启 + 07:00-19:00) */
void timer_factory_reset(void);

#endif
