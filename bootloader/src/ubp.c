#include "ubp.h"
#include "crc16.h"
#include <string.h>

void ubp_parser_reset(ubp_parser_t *p)
{
    p->pos    = 0;
    p->expect = 0;
    p->len    = 0;
}

/* 组帧公共部分: hdr[0..1] SOF, hdr[2] field2, hdr[3] field3 */
static uint16_t PackFrame(uint8_t *out, uint8_t s0, uint8_t s1,
                          uint8_t f2, uint8_t f3, uint16_t seq,
                          const uint8_t *payload, uint16_t len)
{
    uint16_t crc;
    uint32_t total = (uint32_t)UBP_HDR_SIZE + len + UBP_CRC_SIZE;

    out[0] = s0;
    out[1] = s1;
    out[2] = f2;
    out[3] = f3;
    out[4] = (uint8_t)(seq & 0xFFu);
    out[5] = (uint8_t)(seq >> 8);
    out[6] = (uint8_t)(len & 0xFFu);
    out[7] = (uint8_t)(len >> 8);

    if (len > 0 && payload != 0)
        memcpy(&out[UBP_HDR_SIZE], payload, len);

    crc = Crc16_Calc(&out[2], (uint32_t)(UBP_HDR_SIZE - 2u) + len);
    out[UBP_HDR_SIZE + len]     = (uint8_t)(crc & 0xFFu);
    out[UBP_HDR_SIZE + len + 1] = (uint8_t)(crc >> 8);
    return (uint16_t)total;
}

uint16_t ubp_pack_response(uint8_t *out, uint8_t cmd, uint8_t status,
                           uint16_t seq, const uint8_t *payload, uint16_t len)
{
    return PackFrame(out, UBP_RSP_SOF0, UBP_RSP_SOF1, cmd, status, seq,
                     payload, len);
}

static int FeedOne(ubp_parser_t *p, uint8_t byte, ubp_frame_t *frame)
{
    if (p->pos == 0)
    {
        if (byte == UBP_REQ_SOF0)
            p->buf[p->pos++] = byte;
        return 0;
    }
    if (p->pos == 1)
    {
        if (byte == UBP_REQ_SOF1)
            p->buf[p->pos++] = byte;
        else if (byte != UBP_REQ_SOF0)
            p->pos = 0;
        return 0;
    }

    p->buf[p->pos++] = byte;

    if (p->pos == UBP_HDR_SIZE)
    {
        uint16_t len = (uint16_t)(p->buf[6] | ((uint16_t)p->buf[7] << 8));
        if (p->buf[2] != UBP_VERSION || len > UBP_MAX_PAYLOAD)
            return -2;   /* 同步头或长度非法, 需重同步 */
        p->len    = len;
        p->expect = (uint16_t)(UBP_HDR_SIZE + len + UBP_CRC_SIZE);
    }

    if (p->expect != 0 && p->pos >= p->expect)
    {
        uint16_t rx_crc = (uint16_t)(p->buf[p->expect - 2] |
                                     ((uint16_t)p->buf[p->expect - 1] << 8));
        uint16_t calc   = Crc16_Calc(&p->buf[2], (uint32_t)(UBP_HDR_SIZE - 2u) + p->len);
        int ret;

        if (frame != 0)
        {
            frame->cmd     = p->buf[3];
            frame->status  = p->buf[3];
            frame->seq     = (uint16_t)(p->buf[4] | ((uint16_t)p->buf[5] << 8));
            frame->len     = p->len;
            frame->payload = &p->buf[UBP_HDR_SIZE];
        }
        ret = (rx_crc == calc) ? 1 : -1;
        p->pos    = 0;
        p->expect = 0;
        return ret;
    }

    return 0;
}

/* 错位重同步: 找下一个 SOF0 候选位置并重新走完整状态机 (非递归) */
static int Resync(ubp_parser_t *p, ubp_frame_t *frame)
{
    uint8_t tmp[UBP_MAX_FRAME];
    uint16_t n = p->pos;
    uint16_t i, j;

    memcpy(tmp, p->buf, n);
    for (i = 1; i < n; i++)
    {
        if (tmp[i] != UBP_REQ_SOF0)
            continue;

        ubp_parser_reset(p);
        for (j = i; j < n; j++)
        {
            int r = FeedOne(p, tmp[j], frame);
            if (r == 1 || r == -1)
                return r;
            if (r == -2)
                break;   /* 伪候选, 继续找下一个 SOF0 */
        }
    }

    ubp_parser_reset(p);
    return 0;
}

int ubp_parser_feed(ubp_parser_t *p, uint8_t byte, ubp_frame_t *frame)
{
    int r = FeedOne(p, byte, frame);

    if (r == -2)
        return Resync(p, frame);
    return r;
}
