#ifndef SUB_COLLECT_H
#define SUB_COLLECT_H
#include <stdint.h>

/* ===== RS485 / Modbus 定时采集 (V3.1.8 6.16, 功能码 0x14) =====
 * 任务新增/删除/全量查询, 周期执行只读 RTU, 83/0B 结果上报,
 * 断网重注册后每任务补报最新一条 */

/* 0x14 命令入口: op01 全量查询 / op02 新增 / op03 删除 */
void collect_handle_cmd(uint64_t seq, uint8_t op,
			const uint8_t *params, int param_len);

/* 注册成功后调用: 每任务补报最新结果 (6.16.3) */
void collect_report_backlog(void);

#endif
