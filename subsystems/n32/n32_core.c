#include <subsystems/n32.h>
#include <subsystems/voice_seq.h>
#include <sal/initcall.h>
#include <pal/config.h>
#include <pal/sysio.h>

#include <stdio.h>
#include <string.h>
#include <stdint.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <termios.h>
#include <sys/ioctl.h>
#include <poll.h>

#define CHDEV_IOC_MAGIC 'C'
#define CHDEV_IOC_SET_BAUD _IOW(CHDEV_IOC_MAGIC, 3, unsigned int)
#define CHDEV_IOC_FLUSH    _IO(CHDEV_IOC_MAGIC, 4)

#define N32_DEFAULT_DEV		"/dev/mcu3"
#define N32_DEFAULT_BAUD	115200
#define N32_HDR1		0xA5
#define N32_HDR2		0x5A
#define N32_MAX_DATA		255
#define N32_MAX_EVT		16
#define N32_RX_GAP_MS		50
#define N32_TIMEOUT_MS		1000	/* ACK 窗口: 容忍 N32 雷达忙 + solar 轮询阻塞叠加 */
#define N32_RETRIES		3
#define N32_PING_PERIOD_MS	10000
#define N32_LINK_TIMEOUT_MS	(6 * N32_PING_PERIOD_MS)
					/* 60s: 序列(~30s)期间抑制 PING 的余量 */
#define N32_RX_DRAIN_MAX	2048

enum n32_rx_state {
	ST_HDR1,
	ST_HDR2,
	ST_LEN,
	ST_DIR,
	ST_SEQ,
	ST_DATA,
	ST_CRC_L,
	ST_CRC_H,
};

struct n32_evt {
	uint8_t evt_id;
	n32_evt_fn fn;
};

static int n32_fd = -1;
static enum n32_rx_state rx_state;
static uint8_t rx_len;
static uint8_t rx_dir;
static uint8_t rx_seq;
static uint8_t rx_idx;
static uint8_t rx_crc_l;
static uint16_t rx_crc;
static uint8_t rx_data[N32_MAX_DATA];
static uint64_t rx_last_ms;

static struct n32_evt evts[N32_MAX_EVT];
static int evt_count;

static uint8_t seq_counter;
static int tx_active;
static uint8_t tx_evt;
static uint8_t tx_seq;
static uint8_t tx_len;
static uint8_t tx_retries;
static uint8_t tx_data[N32_MAX_DATA];
static uint64_t tx_sent_ms;

static uint64_t last_pong_ms;
static uint64_t next_ping_ms;

static uint16_t crc16_update(uint16_t crc, uint8_t b)
{
	int i;

	crc ^= b;
	for (i = 0; i < 8; i++) {
		if (crc & 1)
			crc = (uint16_t)((crc >> 1) ^ 0xA001);
		else
			crc >>= 1;
	}
	return crc;
}

static speed_t baud_to_speed(long baud)
{
	switch (baud) {
	case 9600:
		return B9600;
	case 19200:
		return B19200;
	case 38400:
		return B38400;
	case 57600:
		return B57600;
	case 230400:
		return B230400;
	case 460800:
		return B460800;
	default:
		return B115200;
	}
}

static int frame_write(uint8_t evt_id, uint8_t seq,
		       const uint8_t *data, int len)
{
	uint8_t frame[N32_MAX_DATA + 7];
	uint16_t crc = 0xFFFF;
	int i, n, w;

	frame[0] = N32_HDR1;
	frame[1] = N32_HDR2;
	frame[2] = (uint8_t)len;
	frame[3] = evt_id & 0x7F;
	frame[4] = seq;
	if (len > 0)
		memcpy(frame + 5, data, len);
	for (i = 2; i < 5 + len; i++)
		crc = crc16_update(crc, frame[i]);
	frame[5 + len] = (uint8_t)(crc & 0xFF);
	frame[6 + len] = (uint8_t)(crc >> 8);

	n = 7 + len;
	i = 0;
	while (i < n) {
		w = write(n32_fd, frame + i, n - i);
		if (w < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (w == 0)
			return -1;
		i += w;
	}
	return 0;
}

static void dispatch_frame(void)
{
	uint8_t evt = rx_dir & 0x7F;
	int i;

	if (!(rx_dir & 0x80))
		return;

	if (tx_active && evt == tx_evt && rx_seq == tx_seq)
		tx_active = 0;
	/* 链路活性: 任何合法 N32 帧 (PONG/雷达事件/LED ACK) 都证明
	 * 其存活 — 只认 PING 会在连排语音序列抑制 PING 期间 (>60s)
	 * 产生理论误报; CRC 校验已过, 噪声误刷概率 2^-16 可忽略 */
	last_pong_ms = sys_ms();

	for (i = 0; i < evt_count; i++) {
		if (evts[i].evt_id == evt) {
			evts[i].fn(evt, rx_seq, rx_data, rx_len);
			return;
		}
	}
}

static void rx_feed(uint8_t b)
{
	if (rx_state != ST_HDR1)
		rx_last_ms = sys_ms();

	switch (rx_state) {
	case ST_HDR1:
		if (b == N32_HDR1) {
			rx_state = ST_HDR2;
			rx_last_ms = sys_ms();
		}
		break;

	case ST_HDR2:
		if (b == N32_HDR2)
			rx_state = ST_LEN;
		else if (b != N32_HDR1)
			rx_state = ST_HDR1;
		break;

	case ST_LEN:
		rx_len = b;
		rx_crc = crc16_update(0xFFFF, b);
		rx_state = ST_DIR;
		break;

	case ST_DIR:
		rx_dir = b;
		rx_crc = crc16_update(rx_crc, b);
		rx_state = ST_SEQ;
		break;

	case ST_SEQ:
		rx_seq = b;
		rx_crc = crc16_update(rx_crc, b);
		rx_idx = 0;
		rx_state = rx_len ? ST_DATA : ST_CRC_L;
		break;

	case ST_DATA:
		rx_data[rx_idx++] = b;
		rx_crc = crc16_update(rx_crc, b);
		if (rx_idx >= rx_len)
			rx_state = ST_CRC_L;
		break;

	case ST_CRC_L:
		rx_crc_l = b;
		rx_state = ST_CRC_H;
		break;

	case ST_CRC_H:
		if ((uint16_t)(rx_crc_l | (b << 8)) == rx_crc)
			dispatch_frame();
		rx_state = ST_HDR1;
		break;
	}
}

int n32_send_cmd(uint8_t evt_id, const uint8_t *data, int data_len)
{
	if (n32_fd < 0)
		return -1;
	if (tx_active) {
		printf("n32: tx busy, reject evt=%02x\n", evt_id);
		return -1;
	}
	if (evt_id == 0 || (evt_id & 0x80))
		return -1;
	if (data_len < 0 || data_len > N32_MAX_DATA)
		return -1;
	if (data_len > 0 && !data)
		return -1;

	seq_counter++;
	tx_evt = evt_id;
	tx_seq = seq_counter;
	tx_len = (uint8_t)data_len;
	if (data_len > 0)
		memcpy(tx_data, data, data_len);
	tx_retries = 0;

	if (frame_write(tx_evt, tx_seq, tx_data, tx_len) != 0)
		return -1;

	tx_sent_ms = sys_ms();
	tx_active = 1;
	return 0;
}

int n32_register_evt(uint8_t evt_id, n32_evt_fn handler)
{
	int i;

	if (!handler || evt_id == 0 || (evt_id & 0x80))
		return -1;

	for (i = 0; i < evt_count; i++) {
		if (evts[i].evt_id == evt_id) {
			evts[i].fn = handler;
			return 0;
		}
	}

	if (evt_count >= N32_MAX_EVT)
		return -1;

	evts[evt_count].evt_id = evt_id;
	evts[evt_count].fn = handler;
	evt_count++;
	return 0;
}

void n32_pump(void)
{
	uint64_t now = sys_ms();
	uint8_t buf[256];
	int total = 0;
	int n, i;

	if (n32_fd < 0)
		return;

	if (rx_state != ST_HDR1 && now - rx_last_ms >= N32_RX_GAP_MS)
		rx_state = ST_HDR1;

	while (total < N32_RX_DRAIN_MAX) {
		struct pollfd pfd;

		/* poll 先检查可读, 避免阻塞 (CH9437 O_NONBLOCK 不可靠) */
		pfd.fd = n32_fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 0) <= 0)
			break;

		n = read(n32_fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		for (i = 0; i < n; i++)
			rx_feed(buf[i]);
		total += n;
	}

	/* 重新取时: 读循环内可能刚发出新命令 (雷达事件→触发→LED 文字),
	 * 沿用函数入口的旧 now 会造成无符号下溢 (now < tx_sent_ms),
	 * 差值回绕成天文数字 → 同一拍立即误重发 (双帧根因) */
	now = sys_ms();
	if (tx_active && now >= tx_sent_ms &&
	    now - tx_sent_ms >= N32_TIMEOUT_MS) {
		if (tx_retries < N32_RETRIES) {
			tx_retries++;
			printf("n32: retry evt=%02x seq=%d (%d/%d)\n",
			       tx_evt, tx_seq, tx_retries, N32_RETRIES);
			if (frame_write(tx_evt, tx_seq, tx_data, tx_len) == 0) {
				tx_sent_ms = now;
			} else {
				tx_active = 0;
				printf("n32: write error: %s\n",
				       strerror(errno));
			}
		} else {
			tx_active = 0;
			last_pong_ms = 0;
			printf("n32: evt 0x%02x no response after %d retries\n",
			       tx_evt, N32_RETRIES);
		}
	}

	if (now >= next_ping_ms) {
		next_ping_ms = now + N32_PING_PERIOD_MS;
		/* 序列进行中不抢发送槽: LED 文字/0x22 优先,
		 * 语音序列(~30s)期间链路判定靠 60s 超时兜底 */
		if (!tx_active && !voice_seq_active())
			n32_send_cmd(N32_EVT_PING, NULL, 0);
	}
}

int n32_link_ok(void)
{
	if (n32_fd < 0 || last_pong_ms == 0)
		return 0;
	return (sys_ms() - last_pong_ms) < N32_LINK_TIMEOUT_MS;
}

int n32_init(void)
{
	const char *dev = conf_get("n32_dev", N32_DEFAULT_DEV);
	long baud = conf_get_int("n32_baud", N32_DEFAULT_BAUD);
	struct termios tio;
	speed_t speed;

	n32_fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (n32_fd < 0) {
		printf("n32: open %s failed: %s\n", dev, strerror(errno));
		return -1;
	}

	/* CH9437 出厂 9600bps, 必须用驱动 ioctl 切到 115200 */
	{
		unsigned int baud_val = (unsigned int)baud;

		if (ioctl(n32_fd, CHDEV_IOC_SET_BAUD, &baud_val) < 0)
			printf("n32: ioctl failed: %s\n", strerror(errno));
	}

	tcgetattr(n32_fd, &tio);
	cfmakeraw(&tio);
	speed = baud_to_speed(baud);
	cfsetispeed(&tio, speed);
	cfsetospeed(&tio, speed);
	tio.c_cflag |= CLOCAL | CREAD;
	tio.c_cflag &= ~CRTSCTS;
	tio.c_iflag &= ~(IXON | IXOFF | IXANY);
	tio.c_cc[VMIN] = 0;
	tio.c_cc[VTIME] = 0;
	tcsetattr(n32_fd, TCSANOW, &tio);

	/* CH9437 波特率切换后需要短暂稳定 */
	usleep(50000);
	tcflush(n32_fd, TCIOFLUSH);

	next_ping_ms = sys_ms();

	printf("n32: %s @ %ld 8N1 ready\n", dev, baud);
	return 0;
}

initcall_driver(n32_init);
pumpcall(n32_pump);
