#include <subsystems/console.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <common/msg_crypto.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <signal.h>
#include <poll.h>
#include <termios.h>
#include <sys/wait.h>
#include <sys/ioctl.h>
#include <pty.h>

static int con_active = 0;
static int con_pty_fd = -1;
static pid_t con_shell_pid = -1;
static uint64_t con_last_input_ms;
static uint64_t con_start_ms;
static uint64_t con_tx_bytes, con_rx_bytes;

static void console_publish(uint8_t op, const uint8_t *data, int data_len)
{
	uint8_t msg[CONSOLE_MAX_CHUNK + 4];
	int msg_len = 0;
	char topic[80];
	const char *cid;
	struct mqtt *mq;

	msg[msg_len++] = CONSOLE_PROTO_ID;
	msg[msg_len++] = op;
	if (data_len > 0 && data_len < (int)sizeof(msg) - 2) {
		memcpy(msg + msg_len, data, data_len);
		msg_len += data_len;
	}

	/* 加密由 mqtt_publish 统一处理 (协议适配层) */
	cid = online_get_cid();
	mq = online_mqtt();
	if (!mq)
		return;
	snprintf(topic, sizeof(topic), "raw/v1/resp/console/%s", cid);
	mqtt_publish(mq, topic, msg, msg_len, 0, 0);
	mqtt_flush_tx(mq);
}

static void console_send_status(uint8_t op, uint8_t rc)
{
	console_publish(op, &rc, 1);
}

static void console_cleanup(void)
{
	if (con_shell_pid > 0) {
		int status, i;

		kill(con_shell_pid, SIGKILL);
		/* 短暂等待子进程真正死亡, 防止僵尸泄漏 */
		for (i = 0; i < 20; i++) {
			if (waitpid(con_shell_pid, &status, WNOHANG) > 0)
				break;
			usleep(5000);
		}
		con_shell_pid = -1;
	}
	if (con_pty_fd >= 0) {
		close(con_pty_fd);
		con_pty_fd = -1;
	}
	con_active = 0;
}

void console_stop(int reason)
{
	if (!con_active)
		return;

	printf("console: stop (reason=%d, recv=%lluB send=%lluB, timelen=%llus)\n",
	       reason,
	       (unsigned long long)con_rx_bytes,
	       (unsigned long long)con_tx_bytes,
	       (unsigned long long)(sys_ms() - con_start_ms) / 1000);
	console_cleanup();
	console_send_status(CONSOLE_OP_STOP, (uint8_t)reason);
}

static int console_start(void)
{
	struct winsize ws;
	pid_t pid;
	char term_env[8];

	if (con_active) {
		console_send_status(CONSOLE_OP_START, CONSOLE_RC_BUSY);
		return -1;
	}

	ws.ws_row = 24;
	ws.ws_col = 80;
	ws.ws_xpixel = 0;
	ws.ws_ypixel = 0;

	pid = forkpty(&con_pty_fd, NULL, NULL, &ws);
	if (pid < 0) {
		printf("console: forkpty failed: %s\n", strerror(errno));
		console_send_status(CONSOLE_OP_START, CONSOLE_RC_ERR);
		return -1;
	}

	if (pid == 0) {
		int fd;

		setenv("TERM", "dumb", 1);
		setenv("PS1", "# ", 1);
		unsetenv("COLUMNS");
		unsetenv("LINES");
		snprintf(term_env, sizeof(term_env), "80x24");
		setenv("stty_size", term_env, 0);
		signal(SIGINT, SIG_DFL);
		signal(SIGTERM, SIG_DFL);
		signal(SIGQUIT, SIG_DFL);
		/* 关闭继承的所有业务 fd (N32 UART/4G/TLS 套接字) */
		for (fd = 3; fd < 1024; fd++)
			close(fd);
		execl("/bin/ash", "ash", "--login", (char *)NULL);
		_exit(127);
	}

	con_shell_pid = pid;
	con_active = 1;
	con_start_ms = sys_ms();
	con_last_input_ms = con_start_ms;
	con_tx_bytes = 0;
	con_rx_bytes = 0;

	fcntl(con_pty_fd, F_SETFL, O_NONBLOCK);

	printf("console: start (shell pid=%d)\n", pid);
	console_send_status(CONSOLE_OP_START, CONSOLE_RC_OK);
	return 0;
}

static int console_write_input(const uint8_t *data, int len)
{
	if (!con_active || con_pty_fd < 0)
		return -1;

	con_rx_bytes += len;
	con_last_input_ms = sys_ms();

	{
		int off = 0;
		int retry = 0;

		while (off < len) {
			int n = write(con_pty_fd, data + off, len - off);

			if (n <= 0) {
				if (errno == EAGAIN || errno == EINTR) {
					/* 有界重试: 最多 200ms,
					 * 之后丢弃剩余输入 (shell 卡死
					 * 时不能挂死主循环) */
					if (++retry > 200) {
						printf("console: pty write, dropped \n");
						return 0;
					}
					usleep(1000);
					continue;
				}
				console_stop(CONSOLE_RC_ERR);
				return -1;
			}
			off += n;
		}
	}
	return 0;
}

void console_handle_msg(const uint8_t *payload, int len)
{
	uint8_t op;
	const uint8_t *data;
	int data_len;

	if (len < 2)
		return;

	/* 解密由 proto_on_mqtt_msg 统一处理 */
	data = payload;
	data_len = len;

	if (data_len < 2)
		return;

	op = data[1];

	switch (op) {
	case CONSOLE_OP_START:
		console_start();
		break;

	case CONSOLE_OP_DATA:
		if (data_len > 2)
			console_write_input(data + 2, data_len - 2);
		break;

	case CONSOLE_OP_STOP:
		console_stop(CONSOLE_RC_OK);
		break;

	default:
		break;
	}
}

int console_is_active(void)
{
	return con_active;
}

static void console_pump(void)
{
	if (!con_active || con_pty_fd < 0)
		return;

	{
		int status;

		if (waitpid(con_shell_pid, &status, WNOHANG) > 0) {
			printf("console: shell exit (status=%d)\n", status);
			console_stop(CONSOLE_RC_SHELL_EXIT);
			return;
		}
	}

	{
		struct pollfd pfd;
		uint8_t buf[CONSOLE_MAX_CHUNK];
		int total = 0;

		pfd.fd = con_pty_fd;
		pfd.events = POLLIN;

		while (total < (int)sizeof(buf)) {
			int ret = poll(&pfd, 1, 10);

			if (ret <= 0)
				break;
			ret = read(con_pty_fd, buf + total,
				   sizeof(buf) - total);
			if (ret <= 0)
				break;
			total += ret;
			if (total >= (int)sizeof(buf))
				break;
		}

		if (total > 0) {
			con_tx_bytes += total;
			console_publish(CONSOLE_OP_DATA, buf, total);
		}
	}

	if (sys_ms() - con_last_input_ms > CONSOLE_IDLE_TIMEOUT_MS) {
		printf("console: 5 minno , disconnect\n");
		console_stop(CONSOLE_RC_TIMEOUT);
	}
}

static int console_init(void)
{
	con_active = 0;
	con_pty_fd = -1;
	con_shell_pid = -1;
	return 0;
}
initcall_app(console_init);
pumpcall(console_pump);
