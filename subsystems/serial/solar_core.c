#include <subsystems/solar.h>
#include <subsystems/rs485.h>
#include <common/tlv.h>
#include <common/modbus_rt.h>
#include <app/proto.h>
#include <pal/sysio.h>
#include <sal/initcall.h>
#include <subsystems/status.h>
#include <common/tlv.h>
#include <stdio.h>
#include <string.h>

#define EPEVER_ADDR 1
#define SOLAR_POLL_MS 30000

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
    status_report(0x05, tlv, w.len);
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
                       alarm_state != 0x01 && alarm_state != 0x02) {
                /* 持续欠压 10s → 欠压告警 */
                alarm_state = 0x01;
                printf("solar: extract (%.2fV < %.2fV)\n",
                       latest.battery_mv / 1000.0,
                       threshold_mv / 1000.0);
                solar_report_alarm();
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
