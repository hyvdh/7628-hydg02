#ifndef SUBSYS_CLK_SYNC_H
#define SUBSYS_CLK_SYNC_H

#include <stdint.h>

/* 平台校时回复时间应用 (proto.c 收 Tag 0x16 后调用) */
void clk_apply_platform_time(uint64_t plat_ms);

#endif
