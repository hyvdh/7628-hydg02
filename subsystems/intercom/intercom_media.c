/*
 * intercom_media.c - 对讲媒体面 (A.9 首版: RTSP interleaved)
 *
 * Tag53 下行: DESCRIBE/SETUP/PLAY 拉流 → opus 解码 → 喇叭
 * Tag52 上行: ANNOUNCE/SETUP/RECORD 推流 ← mic 采集 ← opus 编码
 * 双向建链完成才置 est_ok (0x87/02 由 core 上报)。
 */
#include "intercom_priv.h"
#include "rtp.h"
#include <subsystems/audio.h>
#include <subsystems/fault.h>
#include <pal/sysio.h>
#include <pal/config.h>
#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/ioctl.h>
#include <tinyalsa/pcm.h>

/* === SDP 音频 track control URL 提取 === */
static int sdp_track_url(const char *desc_resp, const char *req_url,
			 char *out, int cap)
{
	const char *m = strstr(desc_resp, "m=audio");
	const char *ctl;
	char base[256];

	if (!m)
		return -1;
	ctl = strstr(m, "a=control:");
	if (!ctl)
		return -1;
	ctl += 10;
	while (*ctl == ' ')
		ctl++;
	{
		const char *eol = strstr(ctl, "\r\n");

		if (!eol)
			eol = ctl + strlen(ctl);
		if (eol - ctl >= cap)
			return -1;
		if (strncmp(ctl, "rtsp://", 7) == 0) {
			memcpy(out, ctl, eol - ctl);
			out[eol - ctl] = 0;
			return 0;
		}
		{
			const char *cb = strstr(desc_resp, "Content-Base:");

			if (cb) {
				cb += 13;
				while (*cb == ' ')
					cb++;
				{
					const char *ce = strstr(cb, "\r\n");

					if (ce && ce - cb < (int)sizeof(base)) {
						memcpy(base, cb, ce - cb);
						base[ce - cb] = 0;
					} else {
						snprintf(base, sizeof(base),
							 "%s", req_url);
					}
				}
			} else {
				snprintf(base, sizeof(base), "%s", req_url);
			}
		}
		{
			int bl = strlen(base);

			if (bl > 0 && base[bl - 1] == '/')
				base[bl - 1] = 0;
		}
		snprintf(out, cap, "%s/%.*s", base, (int)(eol - ctl), ctl);
		return 0;
	}
}

/* === 上行 SDP (opus/48000/2) === */
static const char *push_sdp =
	"v=0\r\n"
	"o=- 0 0 IN IP4 0.0.0.0\r\n"
	"s=HY-DG02\r\n"
	"c=IN IP4 0.0.0.0\r\n"
	"t=0 0\r\n"
	"m=audio 0 RTP/AVP 97\r\n"
	"a=rtpmap:97 opus/48000/2\r\n"
	"a=fmtp:97 sprop-stereo=0\r\n"
	"a=control:trackID=0\r\n";

/* === 网络线程: 双向建链 + 拉流解码播放 + 断流看门狗 === */
void *net_thread_fn(void *arg)
{
	char host[64], path[192];
	int port;
	char resp[1024];
	char track_url[256];
	/* AES 开关 (intercom_aes, 默认开): 浏览器端自带 AEC 的
	 * 全双工联调场景可关; 关闭 = 不刷新 last_play_ms → 不抑制 */
	const int aes_en = conf_get_bool("intercom_aes", 1);

	(void)arg;

	/* 下行建链 (Tag53: DESCRIBE → SETUP → PLAY) */
	if (rtsp_parse_url(S.pull_url, host, sizeof(host), &port,
			   path, sizeof(path)) != 0) {
		printf("intercom: bad pull url\n");
		goto est_fail;
	}
	if (rtsp_connect(&S.pull_c, host, port, S.pull_url, 5) != 0) {
		printf("intercom: pull connect %s:%d failed\n", host, port);
		goto est_fail;
	}
	if (rtsp_request(&S.pull_c, "OPTIONS", S.pull_url, NULL, NULL,
			 NULL, 0) < 0)
		goto est_fail;
	if (rtsp_request(&S.pull_c, "DESCRIBE", S.pull_url,
			 "Accept: application/sdp\r\n", NULL,
			 resp, sizeof(resp)) < 0) {
		printf("intercom: DESCRIBE failed\n");
		goto est_fail;
	}
	if (sdp_track_url(resp, S.pull_url, track_url, sizeof(track_url)) != 0) {
		printf("intercom: no audio track in SDP\n");
		goto est_fail;
	}
	if (rtsp_request(&S.pull_c, "SETUP", track_url,
			 "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n",
			 NULL, resp, sizeof(resp)) < 0) {
		printf("intercom: pull SETUP failed\n");
		goto est_fail;
	}
	/* 诊断: SETUP 响应的 Transport 头 (ZLM 协商结果) */
	{
		const char *tp = strstr(resp, "Transport:");

		if (tp) {
			int n = strcspn(tp, "\r\n");

			printf("intercom: pull SETUP resp: %.*s\n", n, tp);
		} else {
			printf("intercom: pull SETUP no Transport header\n");
		}
	}
	if (rtsp_request(&S.pull_c, "PLAY", S.pull_url, NULL, NULL,
			 NULL, 0) < 0) {
		printf("intercom: PLAY failed\n");
		goto est_fail;
	}

	/* 上行建链 (Tag52: ANNOUNCE → SETUP → RECORD) */
	if (rtsp_parse_url(S.push_url, host, sizeof(host), &port,
			   path, sizeof(path)) != 0) {
		printf("intercom: bad push url\n");
		goto est_fail;
	}
	if (rtsp_connect(&S.push_c, host, port, S.push_url, 5) != 0) {
		printf("intercom: push connect %s:%d failed\n", host, port);
		goto est_fail;
	}
	if (rtsp_request(&S.push_c, "OPTIONS", S.push_url, NULL, NULL,
			 NULL, 0) < 0)
		goto est_fail;
	if (rtsp_request(&S.push_c, "ANNOUNCE", S.push_url,
			 "Content-Type: application/sdp\r\n",
			 push_sdp, NULL, 0) < 0) {
		printf("intercom: ANNOUNCE failed\n");
		goto est_fail;
	}
	{
		char setup_url[300];

		snprintf(setup_url, sizeof(setup_url), "%s/trackID=0",
			 S.push_url);
		if (rtsp_request(&S.push_c, "SETUP", setup_url,
				 "Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n",
				 NULL, NULL, 0) < 0) {
			printf("intercom: push SETUP failed\n");
			goto est_fail;
		}
	}
	if (rtsp_request(&S.push_c, "RECORD", S.push_url, NULL, NULL,
			 NULL, 0) < 0) {
		printf("intercom: RECORD failed\n");
		goto est_fail;
	}
	/* 推流 send 切非阻塞: 网络抖动不阻塞采集线程 (TX 队列吸收) */
	rtsp_set_nonblock(&S.push_c);

	S.dec = opus_decoder_create(IC_OPUS_RATE, IC_OPUS_CH, NULL);
	if (!S.dec)
		goto est_fail;

	/* 双向建链条件满足 → 0x87/02 (core pump 上报) */
	S.est_ok = 1;
	S.start_ms = sys_ms();
	printf("intercom: established (pull+push)\n");

	if (pthread_create(&S.cap_th, NULL, cap_thread_fn, NULL) == 0)
		S.cap_started = 1;
	else
		printf("intercom: cap thread create failed (listen only)\n");

	/* 拉流循环 (断流看门狗; 用户静音≠故障, 无 120s 规则) */
	{
		static int16_t dec_pcm[IC_MAX_DECODE];
		int peek_done = 0;
		uint8_t rtp_pkt[1600];
		long long rx_pkts = 0, rx_bytes = 0, rx_dec = 0;
		long long rx_other_pt = 0;
		int64_t rx_e_sq = 0;
		int rx_e_n = 0;
		uint64_t last_stat = sys_ms();

		/* 延迟守护: 总积压 = socket 未读 + ALSA 已写未播.
		 * socket 积压 (FIONREAD 实测) 是关键 — ZLM 建连/网络
		 * 突发灌入时, 阻塞式 pcm_writei 卡住读循环 → 未读字节
		 * 在内核堆积 → TCP 流控压慢发送端 → 延迟持续增长
		 * (实测 Recv-Q 积到 52KB ≈ 17s); 超标丢帧让读循环
		 * 全速排空 socket. ts-lag 已弃用 (发送端时戳漂移) */
		int lag_init = 0;
		uint64_t play_anchor_ms = 0;
		long long play_frames = 0;	/* 已写帧数 (48k) */
		int32_t lag_ema = 0;
		int32_t bp20_ema = 0;		/* 包均字节的 EMA */
		int32_t drop_budget_ms = 0;
		int was_drop_speech = 0;
		long long drop_total_ms = 0;
		unsigned int xr_last = 0;

		S.last_rx_ms = sys_ms();
		while (S.threads_run) {
			int len = rtsp_read_rtp(&S.pull_c, rtp_pkt,
						sizeof(rtp_pkt),
						IC_READ_TIMEOUT_MS);
			struct rtp_hdr rh;

			if (len < 0)
				break;		/* 连接断 */
			if (len == 0) {
				/* 15s 后诊断 peek: socket 有无待读字节 */
				if (!peek_done && sys_ms() - S.start_ms > 15000) {
					char pk[32];
					int pn = recv(S.pull_c.fd, pk, sizeof(pk),
						      MSG_DONTWAIT | MSG_PEEK);

					peek_done = 1;
					if (pn > 0)
						printf("intercom: peek %dB %02x%02x%02x%02x\n",
						       pn, pk[0], pk[1],
						       pk[2], pk[3]);
					else
						printf("intercom: peek no data (%s)\n",
						       pn == 0 ? "closed" : "EAGAIN");
				}
				/* 超时: 断流判定 (10s) */
				uint64_t now = sys_ms();

				if (S.got_first_rx &&
				    now - S.last_rx_ms > IC_RX_BREAK_MS) {
					printf("intercom: RTP break 10s\n");
					S.finish_state = IC_ST_BROKEN;
					S.finish_reason = IC_RSN_LINK_LOST;
					break;
				}
				continue;
			}
			rx_pkts++;
			rx_bytes += len;
			if (rtp_parse(rtp_pkt, (size_t)len, &rh) < 0) {
				if (rx_pkts <= 5)
					printf("intercom: RTP parse fail v=%02x len=%d\n",
					       rtp_pkt[0] >> 6, len);
				continue;
			}
			if (rx_pkts <= 5)
				printf("intercom: RTP pkt#%lld PT=%u seq=%u len=%d\n",
				       rx_pkts, rh.payload_type, rh.seq, len);
			/* ZLM WebRTC→RTSP 桥接实测 PT=96 (非 SDP 协商的 97)。
			 * 接受动态 PT 96..127, opus_decode 自行拒绝非 opus
			 * 内容; RTCP (PT>=192) 天然排除在范围外 */
			if (rh.payload_type < 96 || rh.payload_type > 127) {
				rx_other_pt++;
				continue;
			}
			{
				int plen = len - RTP_HDR_LEN;
				int n = opus_decode(S.dec,
						    rtp_pkt + RTP_HDR_LEN,
						    plen, dec_pcm,
						    IC_MAX_DECODE, 0);

				if (n > 0) {
					/* 能量 (RMS², 采样 1/8): AES 触发 +
					 * 延迟守护裁剪判定 + RXE 统计共用 */
					int64_t sq = 0;
					int si, sc = 0;
					int speech;

					for (si = 0; si < n; si += 8) {
						sq += (int64_t)
							dec_pcm[si] *
							dec_pcm[si];
						sc++;
					}
					rx_e_sq += sq;
					rx_e_n += sc;
					speech = sc > 0 && sq / sc > 500;
					{
						static int low_cnt;

						if (speech) {
							if (!low_cnt)
								printf("intercom: BURST seq=%u ts=%u rms2=%lld\n",
								       rh.seq, (unsigned)rh.ts,
								       (long long)(sq / sc));
							low_cnt = 0;
						} else if (++low_cnt > 25) {
							low_cnt = 0;
						}
					}

					/* === 延迟守护: lag 超标丢静音帧,
					 * 紧急 (lag>600ms) 才裁语音帧;
					 * 语音裁剪首帧写 5ms 淡出前缀,
					 * 恢复帧首 5ms 淡入 (防咔哒) === */
					/* === 总积压 = socket未读 + ALSA未播
					 * (墙钟, 免疫发送端时戳漂移);
					 * 大突发 (>1s) 直通响应不磨 EMA === */
					if (!lag_init) {
						play_anchor_ms = sys_ms();
						play_frames = 0;
						lag_init = 1;
					}
					bp20_ema += (len - bp20_ema) / 8;
					{
						int32_t backlog =
							(int32_t)(play_frames / 48) -
							(int32_t)(sys_ms() -
								  play_anchor_ms);
						int32_t sock = 0;
						int pending = 0;

						if (bp20_ema > 10 &&
						    ioctl(S.pull_c.fd, FIONREAD,
							  &pending) == 0 &&
						    pending > 0)
							sock = (int32_t)(
								(long long)pending *
								20 / bp20_ema);
						if (backlog < 0)
							backlog = 0;
						{
							int32_t total =
								sock + backlog;

							if (total > 1000 &&
							    total > lag_ema)
								lag_ema = total;
							else
								lag_ema +=
									(total - lag_ema) / 8;
						}
					}
					/* 深度饥饿 (发送端断流/极慢):
					 * 重锚统计, 防负值无意义膨胀 */
					if (lag_ema < -3000) {
						play_anchor_ms = sys_ms();
						play_frames = 0;
						lag_ema = 0;
					}
					if (lag_ema > 250 &&
					    drop_budget_ms < lag_ema - 150)
						drop_budget_ms =
							lag_ema - 150;
					if (drop_budget_ms > 0 &&
					    (!speech || lag_ema > 600)) {
						if (speech &&
						    !was_drop_speech) {
							int fn = n < 240 ?
								 n : 240;
							int16_t fade[240];
							int fi;

							for (fi = 0; fi < fn;
							     fi++)
								fade[fi] = (int16_t)(
									(int32_t)dec_pcm[fi] *
									(fn - fi) / fn);
							audio_intercom_write(fade,
									     fn);
							play_frames += fn;
							was_drop_speech = 1;
						}
						drop_budget_ms -= n / 48;
						drop_total_ms += n / 48;
					} else {
						if (was_drop_speech) {
							int fn = n < 240 ?
								 n : 240;
							int fi;

							for (fi = 0; fi < fn;
							     fi++)
								dec_pcm[fi] = (int16_t)(
									(int32_t)dec_pcm[fi] *
									fi / fn);
							was_drop_speech = 0;
						}
						/* === AES 触发判定 (回声抑制):
						 * 阈值 8000 + 连续 5 帧持续确认 —
						 * 下行低电平底噪 (rms2 500~5000,
						 * 如电脑侧开麦采集的房间噪声)
						 * 不再误触发闭麦; 延迟守护的
						 * speech 判定 (500) 不受影响 === */
						if (aes_en) {
							int64_t avg =
								sc > 0 ?
								sq / sc : 0;

							if (avg > 8000) {
								if (S.aes_cnt < 5)
									S.aes_cnt++;
								if (S.aes_cnt >= 5)
									S.last_play_ms =
										sys_ms();
							} else {
								S.aes_cnt = 0;
							}
						}
						audio_intercom_write(dec_pcm,
								     n);
						play_frames += n;
					}
					rx_dec += n;
					S.last_rx_ms = sys_ms();
					S.got_first_rx = 1;
				}
			}
			if (sys_ms() - last_stat > 5000) {
				unsigned int xr_now =
					audio_intercom_underruns();

				printf("intercom: RX %lldpkts %lldB dec %lldfr dly=%dms drop=%lldms xr=+%u rxe=%lld\n",
				       rx_pkts, rx_bytes, rx_dec,
				       (int)lag_ema, drop_total_ms,
				       xr_now - xr_last,
				       rx_e_n ? (long long)(rx_e_sq / rx_e_n)
					      : 0);
				xr_last = xr_now;
				rx_e_sq = 0;
				rx_e_n = 0;
				last_stat = sys_ms();
			}
		}
		printf("intercom: RX total %lldpkts %lldB dec %lldfr otherPT %lld\n",
		       rx_pkts, rx_bytes, rx_dec, rx_other_pt);
	}

	S.net_done = 1;
	return NULL;

est_fail:
	/* 建立失败: 03 + 原因 08 (媒体连接) — 6.9.7 */
	S.finish_state = IC_ST_REJECT;
	S.finish_reason = IC_RSN_MEDIA_CONN;
	S.net_done = 1;
	return NULL;
}

/* === 采集线程: mic → opus 编码 → RTP 推流 === */
void *cap_thread_fn(void *arg)
{
	struct pcm_config cfg = {
		.channels = 2,		/* 硬件要求 (与播放一致) */
		.rate = 48000,
		.format = PCM_FORMAT_S16_LE,
		.period_size = IC_CAP_PERIOD,
		.period_count = IC_CAP_PERIOD_CNT,
		.start_threshold = IC_CAP_PERIOD,
		.stop_threshold = IC_CAP_PERIOD * IC_CAP_PERIOD_CNT,
	};
	struct pcm *cap;
	static int16_t read_buf[IC_CAP_PERIOD * 2];	/* stereo */
	static int16_t mono_acc[IC_FRAME * 50];		/* 编码累积 1s */
	int acc_fill = 0;
	uint8_t opus_pkt[400];
	uint8_t rtp_pkt[420];
	/* === TX 队列: 网络 (4G 上行抖动) 与麦克风采集解耦 ===
	 * 入队永不阻塞; 满丢最旧 (过期音频对实时语音无价值);
	 * 每次采集迭代 (20ms) flush 重试 */
	struct txq_slot {
		int len;
		uint8_t b[2048];		/* $+ch+len+RTP 帧 */
	};
	static struct txq_slot txq[TXQ_CAP];
	static int txq_rd, txq_cnt;
	static long long txq_drops;

	(void)arg;
	txq_rd = 0;
	txq_cnt = 0;
	txq_drops = 0;

	cap = pcm_open(0, 0, PCM_IN, &cfg);
	if (!pcm_is_ready(cap)) {
		printf("intercom: cap pcm open failed: %s\n",
		       pcm_get_error(cap));
		fault_set(FAULT_AIN);	/* 采集设备不可用 (6.17) */
		if (!S.finish_state) {
			S.finish_state = IC_ST_BROKEN;
			S.finish_reason = IC_RSN_LINK_LOST;
		}
		S.cap_done = 1;
		return NULL;
	}

	S.enc = opus_encoder_create(IC_OPUS_RATE, IC_OPUS_CH,
				    OPUS_APPLICATION_VOIP, NULL);
	if (!S.enc) {
		pcm_close(cap);
		if (!S.finish_state) {
			S.finish_state = IC_ST_BROKEN;
			S.finish_reason = IC_RSN_LINK_LOST;
		}
		S.cap_done = 1;
		return NULL;
	}
	opus_encoder_ctl(S.enc, OPUS_SET_BITRATE(IC_BITRATE));
	opus_encoder_ctl(S.enc, OPUS_SET_COMPLEXITY(4));

	printf("intercom: capture running\n");
	{
		long long tx_pkts = 0, tx_bytes = 0;
		uint64_t last_stat = sys_ms();
		/* AES 诊断: mic 原始/推流能量 + 抑制帧数 */
		long long cap_raw_sq = 0, cap_push_sq = 0;
		int cap_raw_n = 0, cap_push_n = 0, sup_frames = 0;
		uint64_t last_cap_stat = 0;

		while (S.threads_run) {
		int n;
		int i;

		/* TX 队列 flush (非阻塞 send, EAGAIN 留待下轮 20ms 重试) */
		while (txq_cnt > 0 && S.threads_run) {
			struct txq_slot *s = &txq[txq_rd];
			ssize_t w = send(S.push_c.fd, s->b, (size_t)s->len,
					 MSG_NOSIGNAL);

			if (w == s->len) {
				txq_rd = (txq_rd + 1) % TXQ_CAP;
				txq_cnt--;
				continue;
			}
			if (w < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
				break;		/* 发送缓冲满: 下轮再试 */
			if (w < 0 && errno == EINTR)
				continue;
			printf("intercom: push write failed (TX %lldpkts %lldB)\n",
			       tx_pkts, tx_bytes);
			if (!S.finish_state) {
				S.finish_state = IC_ST_BROKEN;
				S.finish_reason = IC_RSN_LINK_LOST;
			}
			goto cap_out;
		}

		n = pcm_readi(cap, read_buf, IC_CAP_PERIOD);

		if (n <= 0) {
			printf("intercom: readi fail: %s\n",
			       pcm_get_error(cap));
			fault_set(FAULT_AIN);	/* 采集读失败 (6.17) */
			break;
		}
		fault_clear(FAULT_AIN);
		/* stereo → mono downmix
		 * 声学回声抑制 (AES): 下行真实语音 (阈值 8000, 连续 5 帧
		 * 确认) 播放期间 mic 置零 — 底噪不触发;
		 * 停止后 800ms 尾音窗口静音 + 400ms 渐变恢复
		 * — 覆盖混响并切断回声循环;
		 * conf intercom_aes=0 可整体关闭 (浏览器端 AEC 场景) */
		{
			static int was_suppressed;
			int suppressed = 0;

			/* 诊断: mic 原始能量 (抑制前) */
			for (i = 0; i < n * 2; i += 8)
				cap_raw_sq += (long long)read_buf[i] *
					      read_buf[i], cap_raw_n++;

			if (S.last_play_ms) {
				uint32_t since = (uint32_t)(sys_ms() -
							    S.last_play_ms);

				if (since < 800) {
					memset(read_buf, 0,
					       n * 2 * sizeof(int16_t));
					suppressed = 1;
				} else if (since < 1200) {
					int32_t g = (int32_t)(since - 800) *
						    32768 / 400;
					int ii;

					for (ii = 0; ii < n * 2; ii++) {
						read_buf[ii] = (int16_t)(
							((int32_t)read_buf[ii] *
							 g) >> 15);
					}
					suppressed = 1;
				}
			}
			/* 状态转换: 从未抑制→抑制 = 回溯清零已累积帧 */
			if (suppressed && !was_suppressed) {
				acc_fill = 0;
				printf("intercom: AES ON (flush %d acc)\n",
				       acc_fill);
			}
			was_suppressed = suppressed;
			if (suppressed)
				sup_frames += n;
		}
		if (acc_fill + n > (int)(sizeof(mono_acc) / 2))
			acc_fill = 0;
		for (i = 0; i < n; i++) {
			mono_acc[acc_fill++] =
				(int16_t)(((int)read_buf[i * 2] +
					   (int)read_buf[i * 2 + 1]) / 2);
		}
		/* push socket drain: 服务器回发的 RTCP/keep-alive 需要消费,
		 * 否则 Recv-Q 堆积 → TCP 流控 → 推流阻塞 */
		{
			static uint64_t last_drain_ms;
			char drain[512];

			if (sys_ms() - last_drain_ms > 2000) {
				while (recv(S.push_c.fd, drain, sizeof(drain),
					   MSG_DONTWAIT) > 0)
					;
				last_drain_ms = sys_ms();
			}
		}

		/* 每 20ms (960 样本) 编码一包 */
		while (acc_fill >= IC_FRAME && S.threads_run) {
			int olen = opus_encode(S.enc, mono_acc, IC_FRAME,
					       opus_pkt, sizeof(opus_pkt));
			int rlen;

			if (olen < 0)
				break;
			/* 诊断: 实际推流能量 (抑制后) */
			{
				int di;

				for (di = 0; di < IC_FRAME; di += 16)
					cap_push_sq += (long long)
						mono_acc[di] * mono_acc[di],
						cap_push_n++;
			}
			S.rtp_seq++;
			S.rtp_ts += IC_FRAME;
			rlen = rtp_build(rtp_pkt, sizeof(rtp_pkt),
					 RTP_PT_OPUS, S.rtp_seq, S.rtp_ts,
					 S.session_id, opus_pkt, olen);
			if (rlen < 0)
				break;
			tx_pkts++;
			tx_bytes += rlen;
			/* 入队 (非阻塞): 满 → 丢最旧, 保新鲜音频 */
			{
				struct txq_slot *s =
					&txq[(txq_rd + txq_cnt) % TXQ_CAP];

				if (txq_cnt >= TXQ_CAP) {
					txq_rd = (txq_rd + 1) % TXQ_CAP;
					txq_cnt--;
					txq_drops++;
				}
				s = &txq[(txq_rd + txq_cnt) % TXQ_CAP];
				s->b[0] = '$';
				s->b[1] = 0;
				s->b[2] = (uint8_t)(rlen >> 8);
				s->b[3] = (uint8_t)rlen;
				memcpy(s->b + 4, rtp_pkt, (size_t)rlen);
				s->len = rlen + 4;
				txq_cnt++;
			}
			memmove(mono_acc, mono_acc + IC_FRAME,
				(acc_fill - IC_FRAME) * sizeof(int16_t));
			acc_fill -= IC_FRAME;
		}
		if (sys_ms() - last_cap_stat > 5000) {
			printf("intercom: CAP raw=%lld push=%lld sup=%d/%d q=%d qdrop=%lld\n",
			       cap_raw_n ? cap_raw_sq / cap_raw_n : -1,
			       cap_push_n ? cap_push_sq / cap_push_n : -1,
			       sup_frames, cap_raw_n / 128,
			       txq_cnt, txq_drops);
			cap_raw_sq = cap_push_sq = 0;
			cap_raw_n = cap_push_n = sup_frames = 0;
			last_cap_stat = sys_ms();
		}
	}

		if (sys_ms() - last_stat > 5000) {
			printf("intercom: TX %lldpkts %lldB\n",
			       tx_pkts, tx_bytes);
			last_stat = sys_ms();
		}
	}

cap_out:
	if (S.enc) {
		opus_encoder_destroy(S.enc);
		S.enc = NULL;
	}
	pcm_close(cap);
	S.cap_done = 1;
	printf("intercom: capture stopped\n");
	return NULL;
}
