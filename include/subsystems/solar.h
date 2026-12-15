#ifndef SUB_SOLAR_H
#define SUB_SOLAR_H
#include <stdint.h>

/* ===== 太阳能业务 1.0 (V3.1.7 6.14) =====
 * 控制器信息查询 / 电源数据 (能力位+有效位) / 周期与首报 / 整机断电重启 */

/* 3.3.1: 平台 0x12 业务确认回调 (proto.c 路由) — 首报确认跟踪 */
void solar_on_ack(uint64_t seq);

/* 0x0E 命令入口: op01 查询(6C=01/02) / op02 不支持 / op03 整机断电重启 */
void solar_handle_cmd(uint64_t seq, uint8_t op,
		      const uint8_t *params, int param_len);

/* 注册成功后调用: 电源数据首报 (83/05, Tag73=01, QoS1+业务确认) */
void solar_report_first(void);

#endif
