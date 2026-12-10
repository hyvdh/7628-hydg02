#ifndef SUBSYS_WG_H
#define SUBSYS_WG_H

#include <stdint.h>

/* V3.1.6 6.15 WireGuard 临时内网页面访问 (功能码 0x13) */
void wg_handle_cmd(uint64_t seq, uint8_t op,
		   const uint8_t *params, int param_len);

/* MQTT 注册成功: 主动上报公钥 83/08 + 调度探测 (online.c 调用) */
void wg_on_registered(void);

#endif /* SUBSYS_WG_H */
