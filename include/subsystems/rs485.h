#ifndef SUB_RS485_H
#define SUB_RS485_H
#include <stdint.h>
#define RS485_CH_BATTERY 0
#define RS485_CH_SENSOR  1
#define RS485_CH_MAX     2
struct rs485_params {
    int baud, parity, stop_bits, data_bits, slave_addr;
};
void rs485_handle_passthrough(uint64_t seq, uint8_t channel, const uint8_t *frame, int frame_len);
void rs485_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
int rs485_modbus_txn(int ch, const uint8_t *req, int req_len, uint8_t *resp, int resp_cap);
void rs485_get_params(int ch, struct rs485_params *p);
int rs485_set_params(int ch, const struct rs485_params *p);
#endif
