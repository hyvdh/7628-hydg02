#include <subsystems/rs485.h>
#include <common/tlv.h>
#include <common/modbus_rt.h>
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

static struct {
    int fd;
    struct rs485_params p;
    char dev[32];
} ch[RS485_CH_MAX];

static const int baud_map[] = { B1200, B2400, B4800, B9600, B19200, B38400, B57600, B115200 };
static const int baud_val[] = { 1200, 2400, 4800, 9600, 19200, 38400, 57600, 115200 };

static int baud_to_const(int baud)
{
    for (int i = 0; i < 8; i++)
        if (baud_val[i] == baud) return baud_map[i];
    return B9600;
}

int rs485_open_channel(int ch_id)
{
    struct termios tio;

    if (ch_id < 0 || ch_id >= RS485_CH_MAX) return -1;
    if (ch[ch_id].fd >= 0) return 0;

    ch[ch_id].fd = open(ch[ch_id].dev, O_RDWR | O_NOCTTY);
    if (ch[ch_id].fd < 0) {
        printf("rs485: open %s failed: %s\n", ch[ch_id].dev, strerror(errno));
        return -1;
    }

    tcgetattr(ch[ch_id].fd, &tio);
    cfmakeraw(&tio);
    cfsetispeed(&ch[ch_id].fd >= 0 ? &tio : &tio, baud_to_const(ch[ch_id].p.baud));
    cfsetospeed(&tio, baud_to_const(ch[ch_id].p.baud));
    tio.c_cflag &= ~CSIZE;
    tio.c_cflag |= (ch[ch_id].p.data_bits == 7) ? CS7 : CS8;
    if (ch[ch_id].p.parity == 1) tio.c_cflag |= PARENB | PARODD;
    else if (ch[ch_id].p.parity == 2) tio.c_cflag |= PARENB;
    else tio.c_cflag &= ~PARENB;
    tio.c_cflag &= ~CSTOPB;
    if (ch[ch_id].p.stop_bits == 2) tio.c_cflag |= CSTOPB;
    tio.c_cc[VTIME] = 5;
    tio.c_cc[VMIN] = 0;
    tcsetattr(ch[ch_id].fd, TCSANOW, &tio);
    return 0;
}

int rs485_close_channel(int ch_id)
{
    if (ch_id < 0 || ch_id >= RS485_CH_MAX) return -1;
    if (ch[ch_id].fd >= 0) {
        close(ch[ch_id].fd);
        ch[ch_id].fd = -1;
    }
    return 0;
}

int rs485_modbus_txn(int ch_id, const uint8_t *req, int req_len,
                     uint8_t *resp, int resp_cap)
{
    struct pollfd pfd;
    int total = 0, ret;
    int deadline = 200;     /* 200ms: 设备离线时 4 组读取总阻塞 < 1s */

    if (rs485_open_channel(ch_id) != 0) return -1;
    tcflush(ch[ch_id].fd, TCIOFLUSH);

    if (write(ch[ch_id].fd, req, req_len) != req_len) {
        printf("rs485: writefailed: %s\n", strerror(errno));
        return -1;
    }

    pfd.fd = ch[ch_id].fd;
    pfd.events = POLLIN;

    for (;;) {
        ret = poll(&pfd, 1, 50);
        if (ret <= 0) {
            if (total > 0) break;
            deadline -= 50;
            if (deadline <= 0) break;
            continue;
        }
        ret = read(ch[ch_id].fd, resp + total, resp_cap - total);
        if (ret <= 0) break;
        total += ret;
        if (total >= 5) {
            if (resp[1] & 0x80) {
                if (total >= 5) break;
            } else if (resp[1] == 0x03 || resp[1] == 0x04) {
                if (total >= 3 + resp[2] + 2) break;
            } else if (total >= 8) {
                break;
            }
        }
    }
    return total;
}

void rs485_handle_passthrough(uint64_t seq, uint8_t channel,
                               const uint8_t *frame, int frame_len)
{
    uint8_t resp[512];
    int resp_len;
    uint8_t msg[600];
    int off = 0;
    char topic[64];

    if (channel >= RS485_CH_MAX) {
        printf("rs485: %d invalid\n", channel);
        return;
    }

    resp_len = rs485_modbus_txn(channel, frame, frame_len, resp, sizeof(resp));

    msg[off++] = 0x86;
    msg[off++] = (uint8_t)(seq >> 56);
    msg[off++] = (uint8_t)(seq >> 48);
    msg[off++] = (uint8_t)(seq >> 40);
    msg[off++] = (uint8_t)(seq >> 32);
    msg[off++] = (uint8_t)(seq >> 24);
    msg[off++] = (uint8_t)(seq >> 16);
    msg[off++] = (uint8_t)(seq >> 8);
    msg[off++] = (uint8_t)seq;
    msg[off++] = channel;
    msg[off++] = resp_len > 0 ? 0x00 : 0x06;
    msg[off++] = (uint8_t)(resp_len >> 8);
    msg[off++] = (uint8_t)resp_len;
    if (resp_len > 0 && resp_len < (int)sizeof(msg) - off) {
        memcpy(msg + off, resp, resp_len);
        off += resp_len;
    }

    snprintf(topic, sizeof(topic), "raw/v1/resp/msg/%s", online_get_cid());
    mqtt_publish(online_mqtt(), topic, msg, off, 1, 0);
    mqtt_flush_tx(online_mqtt());
    printf("rs485: transferdone ch=%d send%d recv%d\n", channel, frame_len, resp_len);
}

void rs485_get_params(int ch_id, struct rs485_params *p)
{
    if (ch_id >= 0 && ch_id < RS485_CH_MAX && p)
        *p = ch[ch_id].p;
}

int rs485_set_params(int ch_id, const struct rs485_params *p)
{
    if (ch_id < 0 || ch_id >= RS485_CH_MAX || !p) return -1;
    ch[ch_id].p = *p;
    if (ch[ch_id].fd >= 0) {
        rs485_close_channel(ch_id);
        rs485_open_channel(ch_id);
    }
    printf("rs485: ch%d param %d-%d%s%d\n", ch_id, p->baud, p->data_bits,
           p->parity == 1 ? "O" : p->parity == 2 ? "E" : "N", p->stop_bits);
    return 0;
}

void rs485_handle_cmd(uint64_t seq, uint8_t op, const uint8_t *params, int param_len)
{
    const uint8_t *val = NULL;
    uint16_t vlen = 0;
    uint8_t channel = 0;

    if (tlv_find(params, param_len, 0x17, &val, &vlen) == 0 && vlen >= 1)
        channel = val[0];
    if (channel >= RS485_CH_MAX) {
        proto_send_ack(seq, 0x08, op, 0x01, NULL, 0);
        return;
    }

    if (op == 0x01) {
        uint8_t tlv[32];
        struct tlv_writer w;

        tlv_writer_init(&w, tlv, sizeof(tlv));
        tlv_add_u8(&w, 0x17, channel);
        {
            int i;
            for (i = 0; i < 8; i++)
                if (baud_val[i] == ch[channel].p.baud) {
                    tlv_add_u8(&w, 0x39, i);
                    break;
                }
        }
        tlv_add_u8(&w, 0x3A, ch[channel].p.parity);
        tlv_add_u8(&w, 0x3B, ch[channel].p.stop_bits);
        tlv_add_u8(&w, 0x3C, ch[channel].p.data_bits);
        proto_send_ack(seq, 0x08, 0x01, 0x00, tlv, w.len);
    } else if (op == 0x02) {
        struct rs485_params p = ch[channel].p;

        if (tlv_find(params, param_len, 0x39, &val, &vlen) == 0 && vlen >= 1 && val[0] < 8)
            p.baud = baud_val[val[0]];
        if (tlv_find(params, param_len, 0x3A, &val, &vlen) == 0 && vlen >= 1)
            p.parity = val[0];
        if (tlv_find(params, param_len, 0x3B, &val, &vlen) == 0 && vlen >= 1)
            p.stop_bits = val[0];
        if (tlv_find(params, param_len, 0x3C, &val, &vlen) == 0 && vlen >= 1)
            p.data_bits = val[0];
        /* V3.1.6 6.8: Tag 3D 从站地址停用 (RTU 帧携带), 携带即拒绝 */
        if (tlv_find(params, param_len, 0x3D, &val, &vlen) == 0) {
            proto_send_ack(seq, 0x08, 0x02, 0x01, NULL, 0);
            return;
        }
        rs485_set_params(channel, &p);
        proto_send_ack(seq, 0x08, 0x02, 0x00, NULL, 0);
    } else {
        proto_send_ack(seq, 0x08, op, 0x02, NULL, 0);
    }
}

static int rs485_sysinit(void)
{
    int i;

    for (i = 0; i < RS485_CH_MAX; i++) {
        ch[i].fd = -1;
        ch[i].p.baud = conf_get_int("rs485_baud", 115200);
        ch[i].p.parity = 0;
        ch[i].p.stop_bits = 1;
        ch[i].p.data_bits = 8;
        ch[i].p.slave_addr = 1;
    }
    snprintf(ch[0].dev, sizeof(ch[0].dev), "%s", conf_get("rs485_dev", "/dev/rs485"));
    snprintf(ch[1].dev, sizeof(ch[1].dev), "%s", conf_get("rs485_6_dev", "/dev/rs485_6"));
    return 0;
}
initcall_driver(rs485_sysinit);
