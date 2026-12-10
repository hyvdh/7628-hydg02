#include <subsystems/status.h>
#include <subsystems/gps.h>
#include <subsystems/trigger.h>
#include <subsystems/solar.h>
#include <subsystems/net_info.h>
#include <subsystems/n32_led.h>
#include <subsystems/clk_sync.h>
#include <common/tlv.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <arpa/inet.h>

static uint64_t next_device_ms, next_loc_ms, next_net_ms, next_power_ms;

/* QoS 变体: 通知类=QoS0, 重要上报 (电源告警等 3.3.1)=QoS1;
 * seq_out 回填本次序列号 (确认跟踪用), 可 NULL */
int status_report_ex(uint8_t type, const uint8_t *tlv, int tlv_len,
		     int qos, uint64_t *seq_out)
{
    uint8_t msg[512];
    char topic[64];
    int off = 0;
    uint64_t seq = proto_next_upseq();

    if (seq_out)
        *seq_out = seq;

    msg[off++] = 0x83;
    msg[off++] = (uint8_t)(seq >> 56);
    msg[off++] = (uint8_t)(seq >> 48);
    msg[off++] = (uint8_t)(seq >> 40);
    msg[off++] = (uint8_t)(seq >> 32);
    msg[off++] = (uint8_t)(seq >> 24);
    msg[off++] = (uint8_t)(seq >> 16);
    msg[off++] = (uint8_t)(seq >> 8);
    msg[off++] = (uint8_t)seq;
    msg[off++] = type;
    msg[off++] = (uint8_t)(tlv_len >> 8);
    msg[off++] = (uint8_t)tlv_len;
    if (tlv_len > 0 && off + tlv_len < (int)sizeof(msg)) {
        memcpy(msg + off, tlv, tlv_len);
        off += tlv_len;
    } else if (tlv_len > 0) {
        printf("status: TLV , rejectedreport\n");
        return -1;
    }

    snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s", online_get_cid());
    return mqtt_publish(online_mqtt(), topic, msg, off, qos, 0);
}

/* 兼容旧入口: 周期/统计类 QoS0 */
int status_report(uint8_t type, const uint8_t *tlv, int tlv_len)
{
    return status_report_ex(type, tlv, tlv_len, 0, NULL);
}

void status_report_device(void)
{
    uint8_t tlv[128];
    struct tlv_writer w;
    const char *fw = conf_get("fw_version", "0.0.0");
    uint8_t mode, voice, led, vol;
    char text[8];

    trigger_get_state(&mode, &voice, &led, &vol);
    (void)text;

    tlv_writer_init(&w, tlv, sizeof(tlv));
    {
        uint8_t vb[32];
        int n = strlen(fw);

        if (n > (int)sizeof(vb) - 1)
            n = sizeof(vb) - 1;
        vb[0] = 0x01;
        memcpy(vb + 1, fw, n);
        tlv_add(&w, 0x0F, vb, n + 1);
    }
    /* 算法版本占位 (人车 0x02 / 烟火 0x03): 视频处理器接入前报 N/A */
    {
        uint8_t vb[16];

        vb[0] = 0x02;
        memcpy(vb + 1, "N/A", 3);
        tlv_add(&w, 0x0F, vb, 4);
        vb[0] = 0x03;
        tlv_add(&w, 0x0F, vb, 4);
    }
    tlv_add_u8(&w, 0x01, 0x02);
    tlv_add(&w, 0x01, (uint8_t[]){0x01, voice}, 2);
    tlv_add(&w, 0x01, (uint8_t[]){0x02, led}, 2);
    tlv_add_u8(&w, 0x02, mode);

    status_report(ST_TYPE_DEVICE, tlv, w.len);
    printf("status: setdevice report\n");
}

void status_report_location(void)
{
    uint8_t tlv[64];
    struct tlv_writer w;
    float lat, lon;
    int16_t alt_dm;
    uint16_t speed_cmh, heading_d10;
    uint8_t has_alt, has_speed, has_heading;
    uint64_t fix_ms;

    /* 修订5 6.4: 必报 Tag 0x15 经纬度 + Tag 0x16 定位时间;
     * 可选 Tag 0x33 海拔 / 0x34 速度 / 0x35 方向。
     * 无有效定位时跳过本周期 (不报 0,0 垃圾数据) */
    if (!gps_get_fix()) {
        printf("status: no GPS fix, skip loc\n");
        return;
    }

    gps_get_position(&lat, &lon, &alt_dm, &has_alt,
                     &speed_cmh, &has_speed, &heading_d10, &has_heading,
                     &fix_ms);

    tlv_writer_init(&w, tlv, sizeof(tlv));
    {
        uint8_t vb[8];
        uint32_t lat_i, lon_i;

        memcpy(&lat_i, &lat, 4);        /* IEEE754 单精度大端 */
        memcpy(&lon_i, &lon, 4);
        lat_i = htonl(lat_i);
        lon_i = htonl(lon_i);
        memcpy(vb, &lat_i, 4);
        memcpy(vb + 4, &lon_i, 4);
        tlv_add(&w, 0x15, vb, 8);
    }
    {
        uint8_t vb[8];
        int i;

        /* 无定位时间时回退墙钟; 时钟未同步发 0 (而非 1970) */
        if (fix_ms == 0)
            fix_ms = clk_wall_ms();
        for (i = 0; i < 8; i++)
            vb[i] = (uint8_t)(fix_ms >> (56 - i * 8));
        tlv_add(&w, 0x16, vb, 8);
    }
    if (has_alt) {
        uint8_t vb[2];

        vb[0] = (uint8_t)((uint16_t)alt_dm >> 8);     /* 有符号 0.1m 大端 */
        vb[1] = (uint8_t)alt_dm;
        tlv_add(&w, 0x33, vb, 2);
    }
    if (has_speed) {
        uint8_t vb[2];

        vb[0] = (uint8_t)(speed_cmh >> 8);            /* 0.01km/h 大端 */
        vb[1] = (uint8_t)speed_cmh;
        tlv_add(&w, 0x34, vb, 2);
    }
    if (has_heading) {
        uint8_t vb[2];

        vb[0] = (uint8_t)(heading_d10 >> 8);          /* 0.1° 大端 */
        vb[1] = (uint8_t)heading_d10;
        tlv_add(&w, 0x35, vb, 2);
    }

    status_report(ST_TYPE_LOCATION, tlv, w.len);
    printf("status: loc %.5f,%.5f%s%s%s\n", lat, lon,
           has_alt ? " alt" : "", has_speed ? " spd" : "",
           has_heading ? " hdg" : "");
}

void status_report_network(void)
{
    int16_t rsrp, rsrq, sinr;
    uint8_t tlv[32];
    struct tlv_writer w;

    if (net_info_get_signal(&rsrp, &rsrq, &sinr) != 0) {
        printf("status: networkgetfailed\n");
        return;
    }
    tlv_writer_init(&w, tlv, sizeof(tlv));
    {
        uint8_t vb[6];
        uint16_t r = (uint16_t)rsrp, q = (uint16_t)rsrq, s = (uint16_t)sinr;

        vb[0] = r >> 8; vb[1] = r;
        vb[2] = q >> 8; vb[3] = q;
        vb[4] = s >> 8; vb[5] = s;
        tlv_add(&w, 0x21, vb, 6);
    }
    status_report(ST_TYPE_NETWORK, tlv, w.len);
    printf("status: network report\n");
}

void status_report_power(void)
{
    struct solar_data sd;
    uint8_t tlv[32];
    struct tlv_writer w;

    if (solar_get_data(&sd) != 0) {
        printf("status: sourcenum canuse\n");
        return;
    }
    tlv_writer_init(&w, tlv, sizeof(tlv));
    {
        uint8_t vb[8];

        vb[0] = sd.battery_mv >> 8; vb[1] = sd.battery_mv;
        vb[2] = sd.charge_ma >> 8; vb[3] = sd.charge_ma;
        vb[4] = sd.load_ma >> 8; vb[5] = sd.load_ma;
        vb[6] = sd.load_on; vb[7] = 0;
        tlv_add(&w, 0x22, vb, 8);
    }
    tlv_add_u8(&w, 0x2C, solar_get_alarm_state());
    status_report(ST_TYPE_POWER, tlv, w.len);
    printf("status: source report\n");
}

/* VPN (WireGuard) 状态上报: Tag 0x50
 * 0x00 = VPN 关闭/未配置
 * 0x01 = VPN 接口 UP (但未连接)
 * 0x02 = VPN 已连接 (有 peer handshake)
 */
void status_pump(void)
{
    uint64_t now = (uint64_t)sys_ms();

    if (!online_get_cid()[0]) return;

    if (now >= next_device_ms) {
        next_device_ms = now + 300000;
        status_report_device();
    }
    if (now >= next_loc_ms) {
        next_loc_ms = now + 300000;
        status_report_location();
    }
    if (now >= next_net_ms) {
        next_net_ms = now + 300000;
        status_report_network();
    }
    if (now >= next_power_ms) {
        next_power_ms = now + 300000;
        status_report_power();
    }
}

static int status_sysinit(void)
{
    next_device_ms = next_loc_ms = next_net_ms = next_power_ms = 0;
    return 0;
}
initcall_app(status_sysinit);
pumpcall(status_pump);
