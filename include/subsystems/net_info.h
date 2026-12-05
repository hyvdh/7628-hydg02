#ifndef SUB_NET_INFO_H
#define SUB_NET_INFO_H
#include <stdint.h>
int net_info_get_signal(int16_t *rsrp, int16_t *rsrq, int16_t *sinr);
void net_info_handle_0x0C(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
void net_info_handle_0x0D(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
#endif
