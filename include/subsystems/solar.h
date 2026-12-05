#ifndef SUB_SOLAR_H
#define SUB_SOLAR_H
#include <stdint.h>
struct solar_data {
    uint16_t battery_mv, charge_ma, load_ma;
    uint8_t load_on, soc;
};
int solar_get_data(struct solar_data *data);
void solar_set_threshold(uint16_t threshold_mv);
uint16_t solar_get_threshold(void);
uint8_t solar_get_alarm_state(void);
void solar_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len);
#endif
