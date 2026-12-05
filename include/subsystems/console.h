#ifndef SUB_CONSOLE_H
#define SUB_CONSOLE_H

#include <stdint.h>
#include <stddef.h>

#define CONSOLE_PROTO_ID  0xC1

#define CONSOLE_OP_START  0x01
#define CONSOLE_OP_DATA   0x02
#define CONSOLE_OP_STOP   0x03

#define CONSOLE_RC_OK     0x00
#define CONSOLE_RC_BUSY   0x01
#define CONSOLE_RC_ERR    0x02
#define CONSOLE_RC_TIMEOUT 0x03
#define CONSOLE_RC_SHELL_EXIT 0x04

#define CONSOLE_IDLE_TIMEOUT_MS (5 * 60 * 1000)
#define CONSOLE_MAX_CHUNK  512

void console_handle_msg(const uint8_t *payload, int len);
int console_is_active(void);
void console_stop(int reason);

#endif
