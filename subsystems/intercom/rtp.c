/*
 * rtp.c - RTP 打包/解析 (RFC 3550 最小子集)
 *
 * opus over RTP: 每个 RTP 包承载一个 opus 帧 (20ms),
 * 时间戳按 48kHz 时钟递增 960/帧 (RFC 7587)。
 */
#include "rtp.h"
#include <string.h>

static void put_be16(uint8_t *p, uint16_t v)
{
	p[0] = (uint8_t)(v >> 8);
	p[1] = (uint8_t)v;
}

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (uint8_t)(v >> 24);
	p[1] = (uint8_t)(v >> 16);
	p[2] = (uint8_t)(v >> 8);
	p[3] = (uint8_t)v;
}

static uint16_t get_be16(const uint8_t *p)
{
	return (uint16_t)((p[0] << 8) | p[1]);
}

static uint32_t get_be32(const uint8_t *p)
{
	return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
	       ((uint32_t)p[2] << 8) | p[3];
}

int rtp_build(uint8_t *out, size_t cap, uint8_t pt, uint16_t seq,
	      uint32_t ts, uint32_t ssrc, const uint8_t *payload, size_t len)
{
	if (cap < RTP_HDR_LEN + len)
		return -1;

	out[0] = 0x80;			/* V=2, P=0, X=0, CC=0 */
	out[1] = (uint8_t)(pt & 0x7F);
	put_be16(out + 2, seq);
	put_be32(out + 4, ts);
	put_be32(out + 8, ssrc);
	if (len)
		memcpy(out + RTP_HDR_LEN, payload, len);
	return (int)(RTP_HDR_LEN + len);
}

int rtp_parse(const uint8_t *pkt, size_t len, struct rtp_hdr *h)
{
	if (len < RTP_HDR_LEN)
		return -1;
	if ((pkt[0] >> 6) != 2)		/* V 必须为 2 */
		return -1;

	h->version = 2;
	h->payload_type = pkt[1] & 0x7F;
	h->seq = get_be16(pkt + 2);
	h->ts = get_be32(pkt + 4);
	h->ssrc = get_be32(pkt + 8);
	return RTP_HDR_LEN;
}
