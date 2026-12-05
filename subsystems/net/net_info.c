#include <subsystems/net_info.h>
#include <common/tlv.h>
#include <app/proto.h>
#include <app/online.h>
#include <net/mqtt.h>
#include <pal/config.h>
#include <sal/initcall.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>
#include <unistd.h>
#include <fcntl.h>
#include <errno.h>
#include <poll.h>
#include <termios.h>

static int at_fd = -1;

static int at_open(void)
{
    struct termios tio;
    const char *dev = conf_get("at_dev", "/dev/ttyUSB2");

    if (at_fd >= 0) return 0;
    at_fd = open(dev, O_RDWR | O_NOCTTY | O_NONBLOCK);
    if (at_fd < 0) return -1;
    tcgetattr(at_fd, &tio);
    cfmakeraw(&tio);
    cfsetispeed(&tio, B115200);
    cfsetospeed(&tio, B115200);
    tcsetattr(at_fd, TCSANOW, &tio);
    return 0;
}

static int at_cmd(const char *cmd, char *resp, int resp_cap, int timeout_ms)
{
    char buf[512];
    struct pollfd pfd;
    int total = 0;

    if (at_open() != 0) return -1;
    tcflush(at_fd, TCIOFLUSH);
    snprintf(buf, sizeof(buf), "%s\r\n", cmd);
    if (write(at_fd, buf, strlen(buf)) < 0) return -1;

    pfd.fd = at_fd;
    pfd.events = POLLIN;
    while (total < resp_cap - 1) {
        int ret = poll(&pfd, 1, 200);
        if (ret <= 0) {
            if (total > 0) break;
            timeout_ms -= 200;
            if (timeout_ms <= 0) break;
            continue;
        }
        if (!(pfd.revents & POLLIN)) {
            if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
                break;      /* 设备异常 */
            continue;
        }
        ret = read(at_fd, resp + total, resp_cap - 1 - total);
        if (ret <= 0) break;
        total += ret;
        resp[total] = '\0';
        if (strstr(resp, "OK")) break;
    }
    return total > 0 ? 0 : -1;
}

int net_info_get_signal(int16_t *rsrp, int16_t *rsrq, int16_t *sinr)
{
    char resp[512];
    int r1 = 0, r2 = 0, r3 = 0;

    if (at_cmd("AT+QENG=\"servingcell\"", resp, sizeof(resp), 3000) != 0)
        return -1;
    {
        char *p = strstr(resp, "RSRP:");
        if (!p) return -1;
        sscanf(p, "RSRP: %d, RSRQ: %d, SINR: %d", &r1, &r2, &r3);
    }
    if (rsrp) *rsrp = (int16_t)r1;
    if (rsrq) *rsrq = (int16_t)r2;
    if (sinr) *sinr = (int16_t)r3;
    return 0;
}

void net_info_handle_0x0C(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
    int16_t rsrp, rsrq, sinr;

    (void)params; (void)param_len;
    if (op == 0x01) {
        if (net_info_get_signal(&rsrp, &rsrq, &sinr) == 0) {
            uint8_t tlv[16];
            struct tlv_writer w;
            uint8_t vb[6];

            tlv_writer_init(&w, tlv, sizeof(tlv));
            vb[0] = (uint8_t)(rsrp >> 8); vb[1] = (uint8_t)rsrp;
            vb[2] = (uint8_t)(rsrq >> 8); vb[3] = (uint8_t)rsrq;
            vb[4] = (uint8_t)(sinr >> 8); vb[5] = (uint8_t)sinr;
            tlv_add(&w, 0x21, vb, 6);
            proto_send_ack(seq, 0x0C, 0x01, 0x00, tlv, w.len);
        } else {
            proto_send_ack(seq, 0x0C, 0x01, 0x06, NULL, 0);
        }
    } else {
        proto_send_ack(seq, 0x0C, op, 0x02, NULL, 0);
    }
}

void net_info_handle_0x0D(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
    const uint8_t *val;
    uint16_t vlen;

    if (op == 0x01) {
        proto_send_ack(seq, 0x0D, 0x01, 0x00, NULL, 0);
    } else if (op == 0x02) {
        if (tlv_find(params, param_len, 0x1F, &val, &vlen) == 0 && vlen > 0) {
            char apn[32] = {0};
            memcpy(apn, val, vlen < 31 ? vlen : 31);
            printf("net_info: APN set %s (needreboot)\n", apn);
        }
        if (tlv_find(params, param_len, 0x1E, &val, &vlen) == 0 && vlen >= 1) {
            printf("net_info: networkset %d\n", val[0]);
        }
        proto_send_ack(seq, 0x0D, 0x02, 0x00, NULL, 0);
    } else {
        proto_send_ack(seq, 0x0D, op, 0x02, NULL, 0);
    }
}

static int net_info_sysinit(void)
{
    at_fd = -1;
    return 0;
}
initcall_app(net_info_sysinit);
