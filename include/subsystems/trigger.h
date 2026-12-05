#ifndef SUBSYS_TRIGGER_H
#define SUBSYS_TRIGGER_H

#include <stdint.h>

#define TRIGGER_IR	0
#define TRIGGER_CAMERA	1
#define TRIGGER_RADAR	2
#define TRIGGER_MANUAL	3

void trigger_fire(uint8_t source);
void trigger_handle_cmd(uint64_t seq, uint8_t op,
			const uint8_t *params, int param_len);
void trigger_get_state(uint8_t *trigger_mode, uint8_t *voice_on,
		       uint8_t *led_on, uint8_t *volume);
void trigger_on_radar(uint8_t channel, uint8_t status);

#endif
