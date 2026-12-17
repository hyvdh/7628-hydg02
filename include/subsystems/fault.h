#ifndef SUB_FAULT_H
#define SUB_FAULT_H
#include <stdint.h>

/* ===== 模块故障上报 (V3.1.8 增补 6.17, 0x83 状态类型 0x0C) =====
 * 故障段 (episode) 式: 单条消息自包含 {故障码, 发生时刻, 恢复时刻};
 * 在线直接上报; 离线持久化 /etc/platform-conf/fault.state
 * (每检测一条, 参数原地更新) → 注册后逐条补发逐条删除;
 * 注册快照 (A5 位图) 对账。故障码与 6.17.1 对齐 (v1: 0x01~0x05) */

#define FAULT_GPS	0x01	/* 定位模块 */
#define FAULT_N32	0x02	/* N32 MCU */
#define FAULT_AOUT	0x03	/* 音频输出 (喇叭/codec) */
#define FAULT_AIN	0x04	/* 音频输入 (麦克风) */
#define FAULT_4G	0x05	/* 4G 模组 */
#define FAULT_RS485	0x06	/* v1.1 预留 */
#define FAULT_CLK	0x07	/* v1.1 预留 */
#define FAULT_MAX	7

/* 子系统埋点 (线程安全): 报告故障症状出现/消失。
 * 内部去抖后生成故障段上报 — 频繁调用无副作用 */
void fault_set(uint8_t id);
void fault_clear(uint8_t id);

/* 注册成功后调用 (online.c): 补发暂存故障段 (升序) + 注册快照 */
void fault_report_online(void);

#endif
