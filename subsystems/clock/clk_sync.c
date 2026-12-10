/*
 * clk_sync.c - 时钟同步模块 (简化版)
 *
 * 策略:
 *   1. 启动时: GPS → 4G AT (首次成功即停止, 失败 60s 重试)
 *   2. 后续: 平台校时 (0x82 请求 → 0x02 回复 Tag 0x16)
 *      调度: 启动后 20min → 40min → 1h → 之后每 1h
 *   3. TLS 时钟保护: HTTPS 前确保时间 >= 证书 notBefore
 *      (由 online.c 处理, 此处不再干预)
 */

#include <subsystems/clk_sync.h>
#include <subsystems/gps.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <app/online.h>
#include <app/proto.h>
#include <net/mqtt.h>
#include <common/tlv.h>
#include <sal/initcall.h>

#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <poll.h>
#include <termios.h>
#include <sys/time.h>

#define CLK_AT_TIMEOUT_MS	2000	/* 4G AT 响应超时 */
#define CLK_RETRY_MS		60000	/* 启动同步失败重试间隔 */
#define CLK_DRIFT_SEC		30	/* 时差超过此值才更新 */
#define CLK_VALID_TS		1735689600 /* 2025-01-01 UTC (秒) */

/* === 内部状态 === */

static int clk_synced = 0;		/* 启动同步完成标志 */

/* === 工具: UTC tm → epoch === */

static time_t sysclk_tm2epoch(const struct tm *tm_utc)
{
	time_t t;
	char *tz;

	tz = getenv("TZ");
	setenv("TZ", "UTC", 1);
	tzset();
	t = mktime((struct tm *)tm_utc);
	if (tz)
		setenv("TZ", tz, 1);
	else
		unsetenv("TZ");
	tzset();
	return t;
}



/* === 4G: AT+CCLK? === */

static int ec200a_read_time(const char *dev, struct tm *tm)
{
	struct termios tio;
	char cmd[16], resp[256];
	int resp_len = 0, fd, ret;
	struct pollfd pfd;

	fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
	if (fd < 0)
		return -1;

	tcgetattr(fd, &tio);
	cfmakeraw(&tio);
	cfsetispeed(&tio, B115200);
	cfsetospeed(&tio, B115200);
	tcsetattr(fd, TCSANOW, &tio);
	tcflush(fd, TCIOFLUSH);

	snprintf(cmd, sizeof(cmd), "AT+CCLK?\r\n");
	if (write(fd, cmd, strlen(cmd)) != (int)strlen(cmd)) {
		close(fd);
		return -1;
	}

	{
		uint64_t deadline = sys_ms() + CLK_AT_TIMEOUT_MS;

		pfd.fd = fd;
		pfd.events = POLLIN;
		resp[0] = '\0';

		while (resp_len < (int)sizeof(resp) - 1 &&
		       sys_ms() < deadline) {
			ret = poll(&pfd, 1, 500);
			if (ret <= 0) {
				if (resp_len > 0)
					break;
				continue;
			}
			if (!(pfd.revents & POLLIN)) {
				if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
					break;
				continue;
			}
			ret = read(fd, resp + resp_len,
				   sizeof(resp) - 1 - resp_len);
			if (ret <= 0)
				break;
			resp_len += ret;
			resp[resp_len] = '\0';
			if (strstr(resp, "OK"))
				break;
		}
	}

	close(fd);

	/* 解析 +CCLK: "yy/mm/dd,hh:mm:ss±zz" */
	{
		const char *p = strstr(resp, "+CCLK:");

		if (!p)
			return -1;
		p += 6;
		while (*p == ' ')
			p++;
		{
			int yy, mon, dd, hh, mm, ss;
			char tz_sign;
			int tz_h;

			if (sscanf(p, "\"%02d/%02d/%02d,%02d:%02d:%02d%c%02d",
				   &yy, &mon, &dd, &hh, &mm, &ss,
				   &tz_sign, &tz_h) < 8)
				return -1;

			tm->tm_year = yy + 100;
			tm->tm_mon = mon - 1;
			tm->tm_mday = dd;
			tm->tm_hour = hh;
			tm->tm_min = mm;
			tm->tm_sec = ss;

			if (tz_sign == '+')
				tm->tm_hour -= tz_h;
			else if (tz_sign == '-')
				tm->tm_hour += tz_h;
			return 0;
		}
	}
}

/* === 设置系统时钟 === */

static void sysclk_set_if_drifted(const struct tm *tm_utc)
{
	struct timeval cur, new_tv;
	time_t new_t = sysclk_tm2epoch(tm_utc);

	if (new_t <= 0)
		return;

	gettimeofday(&cur, NULL);
	if (cur.tv_sec > CLK_VALID_TS &&
	    labs(cur.tv_sec - new_t) < CLK_DRIFT_SEC)
		return;

	new_tv.tv_sec = new_t;
	new_tv.tv_usec = 0;
	settimeofday(&new_tv, NULL);
}

/* 应用平台校时回复时间 (Tag 0x16, Unix 毫秒) */
void clk_apply_platform_time(uint64_t plat_ms)
{
	struct timeval tv;

	if (plat_ms == 0)
		return;
	tv.tv_sec = (time_t)(plat_ms / 1000);
	tv.tv_usec = (suseconds_t)((plat_ms % 1000) * 1000);
	settimeofday(&tv, NULL);
	clk_synced = 1;
	printf("sysclk: platform time set (delta %lldms)\n",
	       (long long)((int64_t)plat_ms -
			   (int64_t)sys_ms()));
}

/* 墙钟毫秒; 时钟无效 (出厂 1970 态) 返回 0 */
uint64_t clk_wall_ms(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	if (tv.tv_sec < CLK_VALID_TS)
		return 0;
	return (uint64_t)tv.tv_sec * 1000 + (uint64_t)tv.tv_usec / 1000;
}

int clk_time_valid(void)
{
	struct timeval tv;

	gettimeofday(&tv, NULL);
	return tv.tv_sec >= CLK_VALID_TS;
}

/* === 启动时同步 (GPS → 4G, 只做一次) ===
 * GPS 数据源为 gps_core 子系统 (唯一读者), 本模块不再直接开 /dev/gps */

static int clk_sysinit(void)
{
	return 0;
}
initcall_core(clk_sysinit);

/* === pumpcall: 启动同步重试 + 平台校时调度 === */

static void clk_syspump(void)
{
	static uint64_t next_retry_ms;

	/* Phase 1: 启动同步 (GPS → 4G, 首次成功即停止)
	 * GPS: 等 gps_core 解析到带定位的 RMC 时间 (最多 15s)
	 * 4G : 超时后兜底, 失败每 60s 重试 */
	if (!clk_synced) {
		static uint64_t boot_ms;
		static int gps_wait_done;
		uint64_t now = sys_ms();
		const char *at_dev = conf_get("at_dev", "/dev/ttyUSB2");
		struct tm tm;

		if (!boot_ms)
			boot_ms = now;

		memset(&tm, 0, sizeof(tm));
		if (gps_get_time(&tm) == 0) {
			int st = gps_get_fix_status();

			if (st == 1) {
				/* RMC 状态 A: 卫星授时, 完全可信 */
				sysclk_set_if_drifted(&tm);
				clk_synced = 1;
				printf("sysclk: GPS synced (fix valid)\n");
				return;
			}
			/* RMC 状态 V: 模块 RTC 陈旧风险 (实测慢 32h 污染过
			 * Tag 0x55/0x61 校验) — 仅当时钟完全无效时应用
			 * (保住 TLS notBefore), 不置 synced, 继续 4G/平台 */
			if (!clk_time_valid()) {
				sysclk_set_if_drifted(&tm);
				printf("sysclk: GPS V-time applied (low trust)\n");
			}
			/* 不 return: 继续等 4G 基站校准 */
		}

		if (!gps_wait_done && now - boot_ms < 15000)
			return;			/* GPS 等待窗口内 */
		gps_wait_done = 1;

		if (now < next_retry_ms)
			return;
		next_retry_ms = now + CLK_RETRY_MS;
		if (ec200a_read_time(at_dev, &tm) == 0) {
			sysclk_set_if_drifted(&tm);
			clk_synced = 1;
			printf("sysclk: 4G synced\n");
		} else {
			printf("sysclk: boot sync failed, retry 60s\n");
		}
		return;		/* 未同步前不做平台校时 */
	}

	/* Phase 2: 平台校时调度
	 * 注册成功后 5 秒立即首次校时 (快速修正 GPS V 状态陈旧时间),
	 * 之后 +20min → +40min → +1h → 每 1h */
	{
		static const uint32_t sched_ms[] = {
			20u * 60 * 1000,
			40u * 60 * 1000,
			60u * 60 * 1000,
		};
		static int sched_idx;
		static uint64_t next_plat_ms;
		static uint64_t boot_ms;
		static int inited;
		static int synced_after_reg;

		if (!inited) {
			inited = 1;
			boot_ms = sys_ms();
			next_plat_ms = boot_ms + sched_ms[0];
			sched_idx = 0;
			return;
		}

		/* 注册成功后 5s: 立即首次平台校时 */
		if (!synced_after_reg) {
			if (online_get_state() != ONLINE_ONLINE)
				return;
			if (sys_ms() - boot_ms < 5000)
				return;
			synced_after_reg = 1;
			printf("sysclk: post-register time sync\n");
			proto_send_time_req();
			next_plat_ms = sys_ms() + sched_ms[0];
			return;
		}

		if (sys_ms() < next_plat_ms)
			return;
		if (sched_idx < (int)(sizeof(sched_ms) / sizeof(sched_ms[0])) - 1) {
			sched_idx++;
			next_plat_ms = sys_ms() + sched_ms[sched_idx];
		} else {
			next_plat_ms = sys_ms() + 60u * 60 * 1000;
		}

		if (online_get_state() != ONLINE_ONLINE) {
			printf("sysclk: not online, postpone 60s\n");
			next_plat_ms = sys_ms() + 60000;
			return;
		}
		proto_send_time_req();
	}
}
pumpcall(clk_syspump);
