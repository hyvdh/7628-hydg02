/*
 * subsystems/gps/gps_core.c - 北斗/GPS NMEA 定位子系统
 *
 * 修订5 6.4: 定位来源为北斗模块 (UART NMEA-0183)。
 * 本模块是 /dev/gps 的唯一读者: 持久打开, pump 逐行解析。
 *   RMC → 有效标志 + UTC 时间 + 经纬度 (必报项数据源)
 *   GGA → 海拔 (Tag 0x33, 0.1m)
 *   VTG → 速度/方向 (Tag 0x34 0.01km/h / Tag 0x35 0.1°)
 * 数据消费者: status 定位上报 (5min 周期) + clk_sync 启动校时。
 */
#include <subsystems/gps.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>

#include <subsystems/fault.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <time.h>
#include <poll.h>

#define GPS_LINE_MAX	128	/* NMEA 语句最长 82 + 裕量 */
#define GPS_READ_MAX	512	/* 单轮 pump 最多读取字节 */

static int gps_fd = -1;

/* === 最新定位状态 (RMC 状态 A 时有效) === */
static volatile int fix_valid;
static float cur_lat, cur_lon;
static struct tm fix_tm;
static uint64_t fix_epoch_ms;

/* RMC 时间 (与定位状态解耦: 状态 V 无定位时时间依然有效,
 * clk_sync 只需要时间 — 无卫星定位也能校时, 修复 1970 问题) */
static struct tm time_tm;
static uint8_t time_valid;

/* 可选上报项 */
static int16_t cur_alt_dm;		/* 0.1m, Tag 0x33 */
static uint8_t have_alt;
static uint16_t cur_speed_cmh;		/* 0.01km/h, Tag 0x34 */
static uint8_t have_speed;
static uint16_t cur_heading_d10;	/* 0.1°, Tag 0x35 */
static uint8_t have_heading;

/* === NMEA 字段工具 === */

/* 取第 idx 个字段的内容指针 (0 起; 返回 NULL 表示字段不足) */
static const char *nmea_field(const char *line, int idx)
{
	const char *p = line;
	int i;

	for (i = 0; i < idx; i++) {
		p = strchr(p, ',');
		if (!p)
			return NULL;
		p++;
	}
	return p;
}

/* 拷贝字段内容 (遇 , * 行尾截止) */
static int field_copy(const char *p, char *buf, int cap)
{
	int n = 0;

	if (!p)
		return -1;
	while (p[n] && p[n] != ',' && p[n] != '*' && n < cap - 1) {
		buf[n] = p[n];
		n++;
	}
	buf[n] = '\0';
	return n;
}

/* ddmm.mmmm/dddmm.mmmm + 半球 → 十进制度
 * 度数位数纬度 2 / 经度 3 不定, 统一按"值/100 取整为度"拆分 */
static int nmea_coord(const char *str, char hemi, float *out)
{
	float val, minutes;
	int deg;

	val = strtof(str, NULL);
	if (val == 0.0f && str[0] != '0')
		return -1;
	deg = (int)(val / 100.0f);
	minutes = val - (float)deg * 100.0f;
	*out = (float)deg + minutes / 60.0f;
	if (hemi == 'S' || hemi == 'W')
		*out = -*out;
	return 0;
}

/* UTC tm → Unix 毫秒 (避开本地时区) */
static uint64_t tm2epoch_ms(const struct tm *t)
{
	time_t secs;
	char *tz = getenv("TZ");

	setenv("TZ", "UTC", 1);
	tzset();
	secs = mktime((struct tm *)t);
	if (tz)
		setenv("TZ", tz, 1);
	else
		unsetenv("TZ");
	tzset();
	return secs > 0 ? (uint64_t)secs * 1000 : 0;
}

/* === 语句解析 ===
 * $--RMC 字段: 1时间 2状态 3纬度 4N/S 5经度 6E/W 7速度节 8航向 9日期 */
static void parse_rmc(const char *line)
{
	char f_time[16] = "", f_status[4] = "", f_lat[16] = "";
	char f_lat_h[4] = "", f_lon[16] = "", f_lon_h[4] = "";
	char f_speed[16] = "", f_course[16] = "", f_date[16] = "";
	struct tm t;
	int hh = 0, mm = 0, ss = 0, dd = 0, mon = 0, yy = 0;

	field_copy(nmea_field(line, 1), f_time, sizeof(f_time));
	field_copy(nmea_field(line, 2), f_status, sizeof(f_status));
	field_copy(nmea_field(line, 3), f_lat, sizeof(f_lat));
	field_copy(nmea_field(line, 4), f_lat_h, sizeof(f_lat_h));
	field_copy(nmea_field(line, 5), f_lon, sizeof(f_lon));
	field_copy(nmea_field(line, 6), f_lon_h, sizeof(f_lon_h));
	field_copy(nmea_field(line, 7), f_speed, sizeof(f_speed));
	field_copy(nmea_field(line, 8), f_course, sizeof(f_course));
	field_copy(nmea_field(line, 9), f_date, sizeof(f_date));

	/* 时间与定位解耦: 状态 V (无定位) 时 RMC 时间字段依然有效
	 * — 只要时间+日期可解析就记录, 供 clk_sync 校时 */
	if (sscanf(f_time, "%02d%02d%02d", &hh, &mm, &ss) == 3 &&
	    sscanf(f_date, "%02d%02d%02d", &dd, &mon, &yy) == 3) {
		struct tm t;

		memset(&t, 0, sizeof(t));
		t.tm_year = yy + 100;
		t.tm_mon = mon - 1;
		t.tm_mday = dd;
		t.tm_hour = hh;
		t.tm_min = mm;
		t.tm_sec = ss;
		time_tm = t;
		time_valid = 1;
	}

	if (f_status[0] != 'A') {
		if (fix_valid)
			printf("gps: fix lost\n");
		fix_valid = 0;
		return;
	}

	if (sscanf(f_time, "%02d%02d%02d", &hh, &mm, &ss) != 3 ||
	    sscanf(f_date, "%02d%02d%02d", &dd, &mon, &yy) != 3)
		return;
	if (nmea_coord(f_lat, f_lat_h[0], &cur_lat) != 0 ||
	    nmea_coord(f_lon, f_lon_h[0], &cur_lon) != 0)
		return;

	memset(&t, 0, sizeof(t));
	t.tm_year = yy + 100;
	t.tm_mon = mon - 1;
	t.tm_mday = dd;
	t.tm_hour = hh;
	t.tm_min = mm;
	t.tm_sec = ss;
	fix_tm = t;
	fix_epoch_ms = tm2epoch_ms(&t);
	fix_valid = 1;

	/* RMC 自带速度(节)/航向, 一并刷新 */
	if (f_speed[0]) {
		float knots = strtof(f_speed, NULL);

		if (knots >= 0.0f) {
			cur_speed_cmh = (uint16_t)(knots * 185.2f);
			have_speed = 1;
		}
	}
	if (f_course[0]) {
		float course = strtof(f_course, NULL);

		if (course >= 0.0f && course < 360.0f) {
			cur_heading_d10 = (uint16_t)(course * 10.0f);
			have_heading = 1;
		}
	}
}

/* $--GGA 字段: 9海拔(米) 10单位 */
static void parse_gga(const char *line)
{
	char f_alt[16] = "", f_unit[4] = "";
	float alt_m;

	field_copy(nmea_field(line, 9), f_alt, sizeof(f_alt));
	field_copy(nmea_field(line, 10), f_unit, sizeof(f_unit));
	if (!f_alt[0])
		return;

	alt_m = strtof(f_alt, NULL);
	/* int16 0.1m 量程 ±3276.7m, 超界截断 */
	if (alt_m > 3276.7f)
		alt_m = 3276.7f;
	else if (alt_m < -3276.7f)
		alt_m = -3276.7f;
	cur_alt_dm = (int16_t)(alt_m * 10.0f);
	have_alt = 1;
}

/* $--VTG 字段: 1真航向 5速度(节) */
static void parse_vtg(const char *line)
{
	char f_course[16] = "", f_speed[16] = "";

	field_copy(nmea_field(line, 1), f_course, sizeof(f_course));
	field_copy(nmea_field(line, 5), f_speed, sizeof(f_speed));

	if (f_course[0]) {
		float course = strtof(f_course, NULL);

		if (course >= 0.0f && course < 360.0f) {
			cur_heading_d10 = (uint16_t)(course * 10.0f);
			have_heading = 1;
		}
	}
	if (f_speed[0]) {
		float knots = strtof(f_speed, NULL);

		if (knots >= 0.0f) {
			cur_speed_cmh = (uint16_t)(knots * 185.2f);
			have_speed = 1;
		}
	}
}

/* === pump: 非阻塞读 + 行组帧 === */

static void gps_pump(void)
{
	static char line[GPS_LINE_MAX];
	static int line_len;
	char buf[GPS_READ_MAX];
	struct pollfd pfd;
	int n, i, total;

	if (gps_fd < 0) {
		fault_set(FAULT_GPS);	/* 串口打开失败 (6.17) */
		return;
	}

	total = 0;
	while (total < GPS_READ_MAX) {
		pfd.fd = gps_fd;
		pfd.events = POLLIN;
		if (poll(&pfd, 1, 0) <= 0)
			break;
		n = read(gps_fd, buf, sizeof(buf));
		if (n <= 0)
			break;
		total += n;
		/* 故障埋点 (6.17): NMEA 字节到达 = 模块在工作 */
		fault_clear(FAULT_GPS);

		for (i = 0; i < n; i++) {
			char c = buf[i];

			if (c == '\n') {
				if (line_len > 0) {
					line[line_len] = '\0';
					if (line[line_len - 1] == '\r')
						line[line_len - 1] = '\0';
					if (line[0] == '$') {
						if (strstr(line, "RMC"))
							parse_rmc(line);
						else if (strstr(line, "GGA"))
							parse_gga(line);
						else if (strstr(line, "VTG"))
							parse_vtg(line);
					}
				}
				line_len = 0;
			} else if (line_len < GPS_LINE_MAX - 1) {
				line[line_len++] = c;
			} else {
				line_len = 0;	/* 超长行丢弃 */
			}
		}
	}

	/* 故障埋点 (6.17): 120s 无任何串口数据 = 模块故障 */
	{
		static uint64_t last_any_ms;
		uint64_t now = sys_ms();

		if (total > 0)
			last_any_ms = now;
		else if (!last_any_ms)
			last_any_ms = now;
		else if (now - last_any_ms > 120000)
			fault_set(FAULT_GPS);
	}
}

/* === 对外接口 === */

int gps_get_fix(void)
{
	return fix_valid;
}

void gps_get_position(float *lat, float *lon,
		      int16_t *alt_dm, uint8_t *has_alt,
		      uint16_t *speed_cmh, uint8_t *has_speed,
		      uint16_t *heading_d10, uint8_t *has_heading,
		      uint64_t *fix_ms)
{
	if (lat) *lat = cur_lat;
	if (lon) *lon = cur_lon;
	if (alt_dm) *alt_dm = cur_alt_dm;
	if (has_alt) *has_alt = have_alt;
	if (speed_cmh) *speed_cmh = cur_speed_cmh;
	if (has_speed) *has_speed = have_speed;
	if (heading_d10) *heading_d10 = cur_heading_d10;
	if (has_heading) *has_heading = have_heading;
	if (fix_ms) *fix_ms = fix_epoch_ms;
}

int gps_get_time(struct tm *tm)
{
	/* 不要求定位有效: RMC 状态 V 时时间也可用 (1970 修复) */
	if (!time_valid)
		return -1;
	*tm = time_tm;
	return 0;
}

/* 最近 RMC 的 A/V 状态 (时间可信度: V=模块 RTC 陈旧风险) */
int gps_get_fix_status(void)
{
	return time_valid ? (fix_valid ? 1 : 0) : -1;
}

/* === 初始化 === */

static int gps_sysinit(void)
{
	const char *dev = conf_get("gps_dev", "/dev/gps");

	gps_fd = open(dev, O_RDONLY | O_NOCTTY | O_NONBLOCK);
	if (gps_fd < 0) {
		printf("gps: open %s failed\n", dev);
		return 0;	/* 不阻断启动: 无 GPS 降级运行 */
	}
	printf("gps: listening on %s\n", dev);
	return 0;
}
initcall_core(gps_sysinit);
pumpcall(gps_pump);
