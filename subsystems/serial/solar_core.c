#include <subsystems/solar.h>
#include <subsystems/rs485.h>
#include <common/tlv.h>
#include <common/modbus_rt.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <pal/config.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <subsystems/status.h>
#include <stdio.h>
#include <string.h>

#define EPEVER_ADDR 1
#define SOLAR_POLL_MS 30000

/* ===== 3.3.1 重要上报: 电源告警 QoS1 + 平台确认跟踪/在线重传 =====
 * 协议: 告警 0x01/0x02/0x03 为重要上报, 平台 0x12 业务确认 (Tag 37);
 * 未确认在线重传 2 次 (5s/15s); 断网补传队列属事件链 (P3 暂缓)。 */
static struct {
    uint64_t seq;		/* 待确认告警序列号 (0=无) */
    uint8_t state;		/* 待确认的告警状态值 */
    uint8_t retries;		/* 已重传次数 */
    uint64_t next_retry_ms;	/* 下次重传时刻 */
} pend;

/* 欠压保护动作: 告警后持续欠压 → Modbus 关负载 (EPEVER 手动负载
 * 寄存器, 可配置; "是否自动关负载由平台预配置对应寄存器" 6.14)。 */
#ifndef SOLAR_PROT_DELAY_MS
#define SOLAR_PROT_DELAY_MS 5000	/* 告警→保护执行延迟 */
#endif

static struct solar_data latest;
static uint16_t threshold_mv = 11000;
static int data_valid = 0;
static uint64_t next_poll_ms;
static uint64_t below_since_ms;
static int below_active = 0;
static uint8_t alarm_state = 0x00;	/* 修订5 6.14 Tag 0x2C:
					   00正常 01欠压告警 02欠压保护 03恢复 */
static uint64_t recover_since_ms;
static int recover_pending = 0;
static uint64_t prot_since_ms;	/* 告警→保护动作计时 */

/* EPEVER 手动负载开关寄存器 (conf 可配, 联调修正);
 * 0x0102: 手动负载控制 (0x0000 关) — 不同型号可能不同 */
/* 告警事件上报: 0x83 type 05 (Tag 0x22 蓄电池 + 0x2C 告警状态) */
static void solar_report_alarm(void)
{
    uint8_t tlv[32];
    struct tlv_writer w;

    tlv_writer_init(&w, tlv, sizeof(tlv));
    {
        uint8_t vb[8];

        vb[0] = (uint8_t)(latest.battery_mv >> 8);
        vb[1] = (uint8_t)latest.battery_mv;
        vb[2] = (uint8_t)(latest.charge_ma >> 8);
        vb[3] = (uint8_t)latest.charge_ma;
        vb[4] = (uint8_t)(latest.load_ma >> 8);
        vb[5] = (uint8_t)latest.load_ma;
        vb[6] = latest.load_on;
        vb[7] = 0;
        tlv_add(&w, 0x22, vb, 8);
    }
    tlv_add_u8(&w, 0x2C, alarm_state);
    /* 3.3.1: 重要上报 QoS1, 记录 seq 待平台 0x12 确认 */
    status_report_ex(0x05, tlv, w.len, 1, &pend.seq);
    pend.state = alarm_state;
    pend.retries = 0;
    pend.next_retry_ms = sys_ms() + 5000;
    mqtt_flush_tx(online_mqtt());
}

static void solar_report_alarm(void);

static int solar_load_off(void)
{
    uint8_t req[8], resp[32];
    int req_len, resp_len;
    uint16_t reg = (uint16_t)conf_get_int("solar_load_reg", 0x0102);

    req_len = modbus_build_write_single(EPEVER_ADDR, reg, 0x0000,
                                        req, sizeof(req));
    if (req_len < 0)
        return -1;
    resp_len = rs485_modbus_txn(RS485_CH_BATTERY, req, req_len,
                                resp, sizeof(resp));
    if (resp_len <= 0) {
        printf("solar: load-off write no response\n");
        prot_since_ms = sys_ms();	/* 下轮再试 */
        return -1;
    }
    alarm_state = 0x02;
    printf("solar: load OFF (protection)\n");
    solar_report_alarm();
    return 0;
}

/* 平台 0x12 业务确认 (proto.c 路由): 清除待确认 */
void solar_on_ack(uint64_t seq)
{
    if (pend.seq == seq && seq != 0) {
        printf("solar: alarm confirmed (seq %llu)\n",
               (unsigned long long)seq);
        pend.seq = 0;
    }
}

/* 告警重传: 5s/15s 沿用原序列号 (3.3.1 在线重传 2 次) */
static void solar_ack_pump(uint64_t now)
{
    if (pend.seq == 0 || now < pend.next_retry_ms)
        return;
    if (pend.retries >= 2) {
        printf("solar: alarm unconfirmed after retries, drop\n");
        pend.seq = 0;		/* 补传队列属事件链, P3 暂缓 */
        return;
    }
    if (online_get_state() != 2) {	/* 不在线: 顺延 */
        pend.next_retry_ms = now + 30000;
        return;
    }
    {
        uint8_t tlv[32];
        struct tlv_writer w;
        char topic[64];
        uint8_t msg[64];
        int off = 0;

        /* 原序列号原样重发 (3.3.1) */
        tlv_writer_init(&w, tlv, sizeof(tlv));
        {
            uint8_t vb[8];

            vb[0] = (uint8_t)(latest.battery_mv >> 8);
            vb[1] = (uint8_t)latest.battery_mv;
            vb[2] = (uint8_t)(latest.charge_ma >> 8);
            vb[3] = (uint8_t)latest.charge_ma;
            vb[4] = (uint8_t)(latest.load_ma >> 8);
            vb[5] = (uint8_t)latest.load_ma;
            vb[6] = latest.load_on;
            vb[7] = 0;
            tlv_add(&w, 0x22, vb, 8);
        }
        tlv_add_u8(&w, 0x2C, pend.state);
        msg[off++] = 0x83;
        be64_put(msg + off, pend.seq); off += 8;
        msg[off++] = 0x05;
        be16_put(msg + off, w.len); off += 2;
        memcpy(msg + off, tlv, w.len); off += w.len;
        snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s",
                 online_get_cid());
        mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
        mqtt_flush_tx(online_mqtt());
    }
    pend.retries++;
    pend.next_retry_ms = now + (pend.retries == 1 ? 15000 : 60000);
    printf("solar: alarm retry %u (seq %llu)\n", pend.retries,
           (unsigned long long)pend.seq);
}

int solar_get_data(struct solar_data *data)
{
    if (!data_valid) return -1;
    *data = latest;
    return 0;
}

void solar_set_threshold(uint16_t mv)
{
    threshold_mv = mv;
    printf("solar: lowextract %.2fV\n", mv / 100.0);
}

uint16_t solar_get_threshold(void)
{
    return threshold_mv;
}

static int solar_read_regs(uint16_t start, uint16_t qty, uint16_t *regs)
{
    uint8_t req[8], resp[64];
    int req_len, resp_len;

    req_len = modbus_build_read(EPEVER_ADDR, 0x04, start, qty, req, sizeof(req));
    if (req_len < 0) return -1;
    resp_len = rs485_modbus_txn(RS485_CH_BATTERY, req, req_len, resp, sizeof(resp));
    if (resp_len <= 0) return -1;
    return modbus_parse_resp(resp, resp_len, EPEVER_ADDR, 0x04, regs, qty, NULL);
}

static void solar_poll(void)
{
    uint16_t regs[2];
    int ok = 0;

    if (solar_read_regs(0x3104, 2, regs) == 0) {
        latest.battery_mv = regs[0];
        latest.charge_ma = regs[1] * 10;
        ok = 1;			/* 电池电压读取成功即视为有效 */
    }
    if (solar_read_regs(0x310D, 1, regs) == 0)
        latest.load_ma = regs[0] * 10;
    if (solar_read_regs(0x311A, 1, regs) == 0)
        latest.soc = (uint8_t)regs[0];
    if (solar_read_regs(0x3120, 1, regs) == 0)
        latest.load_on = regs[0] ? 1 : 0;

    data_valid = ok;
    if (ok)
        printf("solar: V=%.2fV I=%.2fA L=%.2fA SOC=%d%% %s\n",
               latest.battery_mv / 1000.0, latest.charge_ma / 1000.0,
               latest.load_ma / 1000.0, latest.soc,
               latest.load_on ? "" : "");
    else
        printf("solar: EPEVER no response (offline)\n");
}

void solar_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
    const uint8_t *val;
    uint16_t vlen;

    if (op == 0x01) {
        uint8_t tlv[32];
        struct tlv_writer w;
        uint8_t vb[8];

        tlv_writer_init(&w, tlv, sizeof(tlv));
        vb[0] = (uint8_t)(threshold_mv >> 8);
        vb[1] = (uint8_t)threshold_mv;
        tlv_add(&w, 0x2B, vb, 2);
        if (data_valid) {
            vb[0] = (uint8_t)(latest.battery_mv >> 8);
            vb[1] = (uint8_t)latest.battery_mv;
            vb[2] = (uint8_t)(latest.charge_ma >> 8);
            vb[3] = (uint8_t)latest.charge_ma;
            vb[4] = (uint8_t)(latest.load_ma >> 8);
            vb[5] = (uint8_t)latest.load_ma;
            vb[6] = latest.load_on;
            vb[7] = 0;
            tlv_add(&w, 0x22, vb, 8);
        }
        proto_send_ack(seq, 0x0E, 0x01, 0x00, tlv, w.len);
    } else if (op == 0x02) {
        if (tlv_find(params, param_len, 0x2B, &val, &vlen) == 0 && vlen >= 2)
            solar_set_threshold((val[0] << 8) | val[1]);
        proto_send_ack(seq, 0x0E, 0x02, 0x00, NULL, 0);
    } else {
        proto_send_ack(seq, 0x0E, op, 0x02, NULL, 0);
    }
}

static void solar_syspump(void)
{
    uint64_t now = sys_ms();

    solar_ack_pump(now);
    if (now < next_poll_ms) return;
    /* 离线退避: 设备不在线时降到 5min, 减少主循环阻塞(200ms/次)与日志刷屏 */
    next_poll_ms = now + (data_valid ? SOLAR_POLL_MS : 300000);
    solar_poll();

    if (data_valid) {
        if (latest.battery_mv < threshold_mv) {
            if (!below_active) {
                below_since_ms = now;
                below_active = 1;
            } else if (now - below_since_ms > 10000 &&
                       alarm_state == 0x00) {
                /* 持续欠压 10s → 欠压告警 */
                alarm_state = 0x01;
                prot_since_ms = now;
                printf("solar: extract (%.2fV < %.2fV)\n",
                       latest.battery_mv / 1000.0,
                       threshold_mv / 1000.0);
                solar_report_alarm();
            } else if (alarm_state == 0x01 &&
                       now - prot_since_ms > SOLAR_PROT_DELAY_MS) {
                /* 6.14 欠压保护动作: 告警后持续欠压 → RS485 关负载 */
                solar_load_off();
            }
            recover_pending = 0;
        } else if (alarm_state == 0x01 || alarm_state == 0x02) {
            /* 恢复判定: 阈值 + 0.5V 回差 */
            if (latest.battery_mv >= threshold_mv + 500) {
                if (!recover_pending) {
                    recover_pending = 1;
                    recover_since_ms = now;
                } else if (now - recover_since_ms > 10000) {
                    alarm_state = 0x03;
                    recover_pending = 0;
                    printf("solar: extractrecover (%.2fV)\n",
                           latest.battery_mv / 1000.0);
                    solar_report_alarm();
                }
            } else {
                recover_pending = 0;
            }
        } else {
            below_active = 0;
            if (alarm_state == 0x03)
                alarm_state = 0x00;
        }
    }
}

uint8_t solar_get_alarm_state(void)
{
    return alarm_state;
}

static int solar_sysinit(void)
{
    memset(&latest, 0, sizeof(latest));
    return 0;
}
initcall_app(solar_sysinit);
pumpcall(solar_syspump);
