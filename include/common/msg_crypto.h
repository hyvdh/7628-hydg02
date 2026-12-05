#ifndef COMMON_MSG_CRYPTO_H
#define COMMON_MSG_CRYPTO_H

#include <stdint.h>

int msg_crypto_uplink(const uint8_t *v3_pkt, int len, uint8_t *out, int cap);
int msg_crypto_downlink(const uint8_t *cipher, int cipher_len, const char *imei,
			uint8_t *out, int cap);
int msg_crypto_enabled(void);
int msg_crypto_init(void);

#endif
