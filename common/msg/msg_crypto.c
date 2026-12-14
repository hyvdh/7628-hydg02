#include <common/msg_crypto.h>
#include <common/sm2.h>
#include <pal/config.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <string.h>

#define MSGCRYPTO_PLAIN_MAX	512

static int mc_enabled;
static uint8_t mc_plat_pub[SM2_PUBKEY_SIZE];
static uint8_t mc_dev_priv[SM2_PRIV_SIZE];

/* IMEI (运行时自动跟随 conf_set_runtime 注入的真实模组号) */
static const char *mc_imei(void)
{
	return conf_get("imei", "000000000000001");
}

struct sha256_ctx {
	uint32_t h[8];
	uint64_t bits;
	uint8_t buf[64];
	uint32_t buf_len;
};

static const uint32_t sha256_k[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5,
	0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
	0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc,
	0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7,
	0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
	0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3,
	0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5,
	0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
	0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

static uint32_t sha256_ror(uint32_t x, int n)
{
	return (x >> n) | (x << (32 - n));
}

static void sha256_compress(struct sha256_ctx *c, const uint8_t *p)
{
	uint32_t w[64];
	uint32_t a, b, cc, d, e, f, g, h;
	int i;

	for (i = 0; i < 16; i++)
		w[i] = ((uint32_t)p[4 * i] << 24) |
		       ((uint32_t)p[4 * i + 1] << 16) |
		       ((uint32_t)p[4 * i + 2] << 8) |
		       (uint32_t)p[4 * i + 3];

	for (i = 16; i < 64; i++) {
		uint32_t s0 = sha256_ror(w[i - 15], 7) ^
			      sha256_ror(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = sha256_ror(w[i - 2], 17) ^
			      sha256_ror(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}

	a = c->h[0];
	b = c->h[1];
	cc = c->h[2];
	d = c->h[3];
	e = c->h[4];
	f = c->h[5];
	g = c->h[6];
	h = c->h[7];

	for (i = 0; i < 64; i++) {
		uint32_t s1 = sha256_ror(e, 6) ^ sha256_ror(e, 11) ^ sha256_ror(e, 25);
		uint32_t ch = (e & f) ^ (~e & g);
		uint32_t t1 = h + s1 + ch + sha256_k[i] + w[i];
		uint32_t s0 = sha256_ror(a, 2) ^ sha256_ror(a, 13) ^ sha256_ror(a, 22);
		uint32_t maj = (a & b) ^ (a & cc) ^ (b & cc);
		uint32_t t2 = s0 + maj;

		h = g;
		g = f;
		f = e;
		e = d + t1;
		d = cc;
		cc = b;
		b = a;
		a = t1 + t2;
	}

	c->h[0] += a;
	c->h[1] += b;
	c->h[2] += cc;
	c->h[3] += d;
	c->h[4] += e;
	c->h[5] += f;
	c->h[6] += g;
	c->h[7] += h;
}

static void sha256_init(struct sha256_ctx *c)
{
	c->h[0] = 0x6a09e667;
	c->h[1] = 0xbb67ae85;
	c->h[2] = 0x3c6ef372;
	c->h[3] = 0xa54ff53a;
	c->h[4] = 0x510e527f;
	c->h[5] = 0x9b05688c;
	c->h[6] = 0x1f83d9ab;
	c->h[7] = 0x5be0cd19;
	c->bits = 0;
	c->buf_len = 0;
}

static void sha256_update(struct sha256_ctx *c, const uint8_t *p, int len)
{
	c->bits += (uint64_t)len * 8;

	while (len > 0) {
		int n = 64 - (int)c->buf_len;

		if (n > len)
			n = len;
		memcpy(c->buf + c->buf_len, p, n);
		c->buf_len += (uint32_t)n;
		p += n;
		len -= n;
		if (c->buf_len == 64) {
			sha256_compress(c, c->buf);
			c->buf_len = 0;
		}
	}
}

static void sha256_final(struct sha256_ctx *c, uint8_t out[32])
{
	uint64_t bits = c->bits;
	int i;

	c->buf[c->buf_len++] = 0x80;
	if (c->buf_len > 56) {
		memset(c->buf + c->buf_len, 0, 64 - c->buf_len);
		sha256_compress(c, c->buf);
		c->buf_len = 0;
	}
	memset(c->buf + c->buf_len, 0, 56 - c->buf_len);
	for (i = 0; i < 8; i++)
		c->buf[56 + i] = (uint8_t)(bits >> (56 - 8 * i));
	sha256_compress(c, c->buf);

	for (i = 0; i < 8; i++) {
		out[4 * i] = (uint8_t)(c->h[i] >> 24);
		out[4 * i + 1] = (uint8_t)(c->h[i] >> 16);
		out[4 * i + 2] = (uint8_t)(c->h[i] >> 8);
		out[4 * i + 3] = (uint8_t)c->h[i];
	}
}

static void sha256_buf(const uint8_t *data, int len, uint8_t out[32])
{
	struct sha256_ctx c;

	sha256_init(&c);
	sha256_update(&c, data, len);
	sha256_final(&c, out);
}

static int hex_nibble(char c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static int hex_parse(const char *s, uint8_t *out, int out_len)
{
	int i, hi, lo;

	for (i = 0; i < out_len; i++) {
		hi = hex_nibble(s[2 * i]);
		lo = hex_nibble(s[2 * i + 1]);
		if (hi < 0 || lo < 0)
			return -1;
		out[i] = (uint8_t)((hi << 4) | lo);
	}
	if (s[2 * out_len] != '\0')
		return -1;
	return 0;
}

int msg_crypto_uplink(const uint8_t *v3_pkt, int len, uint8_t *out, int cap)
{
	/* 修订5 3.5.1: P = B || H[32] || 0040[2] || S[64], 再 C1C3C2 加密
	 * H = SHA-256(IMEI), S = SM2-with-SM3 签名(设备私钥, M=B||H) */
	uint8_t p_buf[MSGCRYPTO_PLAIN_MAX + 98];
	int plen;
	uint8_t digest[32];
	int n;

	if (!v3_pkt || !out || len <= 0)
		return -1;

	/* 上行明文前 48 字节 hex (平台联调排障) */
	{
		int i, n = len < 48 ? len : 48;

		printf("msgcrypto: ul hex:");
		for (i = 0; i < n; i++)
			printf(" %02X", v3_pkt[i]);
		printf("%s\n", len > 48 ? " ..." : "");
	}

	if (!mc_enabled) {
		if (cap < len)
			return -1;
		memcpy(out, v3_pkt, len);
		return len;
	}
	if (len > MSGCRYPTO_PLAIN_MAX)
		return -1;

	/* H */
	sha256_buf((const uint8_t *)mc_imei(), strlen(mc_imei()), digest);

	memcpy(p_buf, v3_pkt, len);
	memcpy(p_buf + len, digest, 32);
	p_buf[len + 32] = 0x00;
	p_buf[len + 33] = 0x40;

	/* 设备私钥签名 M = B || H */
	if (sm2_sign(mc_dev_priv, p_buf, len + 32,
		     p_buf + len + 34) != 0) {
		printf("msgcrypto: uplinksignaturefailed\n");
		return -1;
	}
	plen = len + 98;

	if (cap < plen)
		return -1;
	n = sm2_encrypt(mc_plat_pub, p_buf, plen, out, cap);
	return n;
}

int msg_crypto_downlink(const uint8_t *cipher, int cipher_len, const char *imei,
			uint8_t *out, int cap)
{
	/* 修订5 3.5.1: 解密得 P = B||H||0040||S → 拆签名 → 平台公钥验签
	 * → 核对 H = SHA-256(IMEI) → 取 B */
	uint8_t plain[MSGCRYPTO_PLAIN_MAX + 98];
	uint8_t digest[32];
	int n, payload_len;

	if (!cipher || !out || !imei || cipher_len <= 0)
		return -1;

	if (!mc_enabled) {
		if (cap < cipher_len)
			return -1;
		memcpy(out, cipher, cipher_len);
		return cipher_len;
	}

	n = sm2_decrypt(mc_dev_priv, cipher, cipher_len, plain, sizeof(plain));
	printf("msgcrypto: dl n=%d clen=%d\n", n, cipher_len);
	if (n < 0)
		return -1;
	/* debug: dump key positions */
	if (n > 70) {
		printf("msgcrypto: dl hex [n-70..n-60]: ");
		for (int di = n - 70; di < n - 60 && di < n; di++)
			printf("%02x ", plain[di]);
		printf("\n");
		printf("msgcrypto: dl hex [n-66..n-64]: ");
		for (int di = n - 66; di < n - 64 && di < n; di++)
			printf("%02x ", plain[di]);
		printf("\n");
		printf("msgcrypto: dl hex [0..9]: ");
		for (int di = 0; di < 10 && di < n; di++)
			printf("%02x ", plain[di]);
		printf("\n");
		/* 参数区 [12..31]: 诊断动作 TLV (40/04 值) */
		if (n > 12) {
			printf("msgcrypto: dl params [12..%d]: ", n < 32 ? n : 32);
			for (int di = 12; di < n && di < 32; di++)
				printf("%02x ", plain[di]);
			printf("\n");
		}
	}

	/* 兼容: 平台可能未实现双向签名层 (修订5 3.5.1)
	 * 新格式: B||H||0040||S (有签名, 验签)
	 * 旧格式: B||H (无签名, 跳过验签) */
	if (n >= 98 && plain[n - 66] == 0x00 && plain[n - 65] == 0x40) {
		/* 新格式: 验签 */
		if (sm2_verify(mc_plat_pub, plain, n - 66,
			       plain + n - 64) != 1) {
			printf("msgcrypto: dl sig verify fail\n");
			return -1;
		}
		n -= 66;		/* 剩 B || H (0040+S=66 已去) */
	} else if (n > 32) {
		/* 旧格式: 无签名层, 直接 B || H */
		printf("msgcrypto: dl old fmt (no sig, n=%d)\n", n);
	} else {
		printf("msgcrypto: dl too short (n=%d)\n", n);
		return -1;
	}
	if (n <= 32)
		return -1;

	sha256_buf((const uint8_t *)imei, (int)strlen(imei), digest);
	if (memcmp(plain + n - 32, digest, 32) != 0) {
		printf("msgcrypto: downlinktext IMEI verifyfailed\n");
		return -2;
	}

	payload_len = n - 32;
	if (cap < payload_len)
		return -1;

	memcpy(out, plain, payload_len);
	return payload_len;
}

int msg_crypto_enabled(void)
{
	return mc_enabled;
}

int msg_crypto_init(void)
{
	const char *pub;
	const char *priv;

	mc_enabled = conf_get_bool("msg_encrypt", 0);
	if (!mc_enabled) {
		printf("msgcrypto: textencryptionclose, plaintexttransfer\n");
		return 0;
	}

	pub = conf_get("sm2_platform_pubkey", "");
	if (strlen(pub) != 2 + 2 * SM2_PUBKEY_SIZE ||
	    pub[0] != '0' || pub[1] != '4' ||
	    hex_parse(pub + 2, mc_plat_pub, SM2_PUBKEY_SIZE) != 0) {
		printf("msgcrypto: sm2_platform_pubkey invalid (need 04+X+Y shared 130 bit hex)\n");
		return -1;
	}

	priv = conf_get("sm2_device_privkey", "");
	if (strlen(priv) != 2 * SM2_PRIV_SIZE ||
	    hex_parse(priv, mc_dev_priv, SM2_PRIV_SIZE) != 0) {
		printf("msgcrypto: sm2_device_privkey invalid (need 64 bit hex)\n");
		return -1;
	}

	printf("msgcrypto: SM2 textencryptionuse (GB/T 32918.4 C1C3C2)\n");
	return 0;
}

initcall_core(msg_crypto_init);
