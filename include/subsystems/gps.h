/*
 * include/subsystems/gps.h - 北斗/GPS 定位子系统 (gps_core.c)
 *
 * 唯一 NMEA 读者: 持久打开 /dev/gps, pump 解析 RMC/GGA/VTG。
 * clk_sync 校时与 status 定位上报均从本子系统取数。
 */
#ifndef SUBSYS_GPS_H
#define SUBSYS_GPS_H

#include <time.h>
#include <stdint.h>

/* 是否有有效定位 (RMC 状态 A) */
int gps_get_fix(void);

/* 取定位数据 (须 gps_get_fix()==1 时调用):
 *   lat/lon     十进制度 (南/西为负)
 *   alt_dm      海拔 0.1m, Tag 0x33 单位 (GGA 有效时 *has_alt=1)
 *   speed_cmh   速度 0.01km/h, Tag 0x34 单位 (VTG 有效时 *has_speed=1)
 *   heading_d10 方向 0.1°, Tag 0x35 单位 (VTG 有效时 *has_heading=1)
 *   fix_ms      定位时刻 Unix 毫秒 (Tag 0x16) */
void gps_get_position(float *lat, float *lon,
		      int16_t *alt_dm, uint8_t *has_alt,
		      uint16_t *speed_cmh, uint8_t *has_speed,
		      uint16_t *heading_d10, uint8_t *has_heading,
		      uint64_t *fix_ms);

/* 取定位时刻的 UTC 时间 (校时用; 无有效定位返回 -1) */
int gps_get_time(struct tm *tm);

/* 最近一条 RMC 的定位状态: 1=A(有定位, 时间完全可信)
 * 0=V(无定位, 模块 RTC 陈旧风险) -1=未收到 RCM */
int gps_get_fix_status(void);

#endif /* SUBSYS_GPS_H */
