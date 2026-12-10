#ifndef SUBSYS_N32_LED_H
#define SUBSYS_N32_LED_H

#include <stdint.h>

#define LED_DIR_UP		0
#define LED_DIR_DOWN		1
#define LED_DIR_LEFT		2
#define LED_DIR_RIGHT		3
#define LED_DIR_IMMEDIATE	4

#define LED_COLOR_DEFAULT	0
#define LED_COLOR_RED		1
#define LED_COLOR_GREEN		2
#define LED_COLOR_YELLOW	3

void led_factory_reset(void);

int led_send_text(const char *utf8_text, uint8_t dir, uint8_t speed, uint8_t color);
void led_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
void led_get_state(uint8_t *on_off, char *text, int text_cap,
		   uint8_t *dir, uint8_t *speed, uint8_t *color);

/* V3.1.6 6.3 槽位文字: 读槽位文字 (序列显示用); 0=有, -1=无 */
int led_slot_text_get(int slot, char *buf, int cap);

#endif
