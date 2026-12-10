#ifndef SUBSYS_CLK_SYNC_H
#define SUBSYS_CLK_SYNC_H

#include <stdint.h>

/* 平台校时回复时间应用 (proto.c 收 Tag 0x16 后调用) */
void clk_apply_platform_time(uint64_t plat_ms);

/* 墙钟毫秒 (Unix ms); 时钟无效返回 0 */
uint64_t clk_wall_ms(void);

/* 墙钟可信 (已越过 2025 基准, 非出厂 1970 态) */
int clk_time_valid(void);

#endif
