/*
 * rtp.h - RTP 打包/解析 (RFC 3550 最小子集, opus 裸帧载荷)
 */
#ifndef INTERCOM_RTP_H
#define INTERCOM_RTP_H

#include <stdint.h>
#include <stddef.h>

#define RTP_HDR_LEN		12
#define RTP_PT_OPUS		97	/* 动态载荷类型 (SDP 一致) */
#define RTP_CLOCK_HZ		48000	/* opus RTP 时钟恒 48k */

struct rtp_hdr {
	uint8_t version;	/* = 2 */
	uint8_t payload_type;	/* 7bit */
	uint16_t seq;
	uint32_t ts;
	uint32_t ssrc;
};

/* 构建带 12 字节头的 RTP 包: payload 拷到 out+12
 * 返回总长度, 失败 -1 */
int rtp_build(uint8_t *out, size_t cap, uint8_t pt, uint16_t seq,
	      uint32_t ts, uint32_t ssrc, const uint8_t *payload, size_t len);

/* 解析 12 字节头; 返回头长度, 失败 -1 (版本/长度非法) */
int rtp_parse(const uint8_t *pkt, size_t len, struct rtp_hdr *h);

#endif /* INTERCOM_RTP_H */
