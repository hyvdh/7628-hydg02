#ifndef SUB_TIMER_H
#define SUB_TIMER_H
#include <stdint.h>
int timer_set(uint8_t enable, const char *start, const char *end);
void timer_get(uint8_t *enable, char *start, int start_cap, char *end, int end_cap);
int timer_in_window(void);
void timer_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
#endif
