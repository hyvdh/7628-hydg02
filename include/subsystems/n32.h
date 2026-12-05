#ifndef SUBSYS_N32_H
#define SUBSYS_N32_H

#include <stdint.h>

#define N32_EVT_PING	0x01
#define N32_EVT_LED	0x11
#define N32_EVT_RADAR	0x21
#define N32_EVT_SEQ_END	0x22	/* 联动结束: N32 关警灯+关显示灯板 (空负载) */

#define N32_LED_RC_OK		0x00
#define N32_LED_RC_UNSUPP	0x01
#define N32_LED_RC_PARAM	0x02
#define N32_LED_RC_NO_TEXT	0x03

typedef void (*n32_evt_fn)(uint8_t evt_id, uint8_t seq,
			   const uint8_t *data, int data_len);

int n32_init(void);
int n32_send_cmd(uint8_t evt_id, const uint8_t *data, int data_len);
int n32_register_evt(uint8_t evt_id, n32_evt_fn handler);
void n32_pump(void);
int n32_link_ok(void);

#endif
