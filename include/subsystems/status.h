#ifndef SUB_STATUS_H
#define SUB_STATUS_H
#include <stdint.h>
#define ST_TYPE_DEVICE   0x01
#define ST_TYPE_LOCATION 0x02
#define ST_TYPE_NETWORK  0x03
#define ST_TYPE_POWER    0x05
#define ST_TYPE_BROADCAST 0x06		/* 播报开始记录 (修订5 6.1.2) */
#define ST_TYPE_FAULT    0x0C		/* 模块故障段/快照 (V3.1.9 6.17) */
int status_report(uint8_t type, const uint8_t *tlv, int tlv_len);
/* QoS 变体: 3.3.1 重要上报用 QoS1; seq_out 回填 (确认跟踪) */
int status_report_ex(uint8_t type, const uint8_t *tlv, int tlv_len,
		     int qos, uint64_t *seq_out);
void status_pump(void);
void status_report_device(void);
void status_report_location(void);
void status_report_network(void);
#endif
