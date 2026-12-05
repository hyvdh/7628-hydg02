#ifndef SUB_STATUS_H
#define SUB_STATUS_H
#include <stdint.h>
#define ST_TYPE_DEVICE   0x01
#define ST_TYPE_LOCATION 0x02
#define ST_TYPE_NETWORK  0x03
#define ST_TYPE_POWER    0x05
#define ST_TYPE_BROADCAST 0x06		/* 播报开始记录 (修订5 6.1.2) */
int status_report(uint8_t type, const uint8_t *tlv, int tlv_len);
void status_pump(void);
void status_report_device(void);
void status_report_location(void);
void status_report_network(void);
void status_report_power(void);
#endif
