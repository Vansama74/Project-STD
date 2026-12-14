/**
 * @file    app_ldi_ol_bridge.c
 * @brief   LDI → 四川治超屏协议转义钩子（FF 定长帧 + BCC + RS485/RS232 双口发送）
 *
 * 映射与 EIDE 开关见 doc/23_LDI到四川MTC与治超转义/README.md。
 */

#include "app_ldi_etc_bridge.h"

#include "app_dispatch.h"
#include "app_uart_baud.h"

const volatile uint8_t app_ldi_ol_bridge_present = 1U;

#define OL_FRAME_HEAD (0xFFU)
#define OL_FRAME_TAIL (0xFFU)

#define OL_CMD_FULL_SCREEN  (0x80U)
#define OL_CMD_CLEAR        (0x94U)
#define OL_CMD_LANE_LIGHT   (0x99U)
#define OL_CMD_YELLOW_FLASH (0x98U)

#define OL_ROW_FULL     (0U)
#define OL_ROW_LINE_MAX (6U)

#define OL_LINE_DATA_LEN      (28U)
#define OL_TEXT_MAX_FULL_96K  (85U)
#define OL_TEXT_MAX_FULL_FAST (128U)
#define OL_FRAME_MAX          (255U)
#define OL_LINE_FRAME_LEN     (34U)

#define OL_GBK_LEAD_MIN (0x81U)

static uint8_t _ol_bcc(const uint8_t *raw, uint16_t raw_len)
{
    uint8_t bcc = 0;

    for (uint16_t i = 0; i + 2U < raw_len; i++)
        bcc ^= raw[i];
    return bcc;
}

static void _ol_send(uint8_t *data, uint16_t len)
{
    static const channel_id_t ids[] = {CH_ID_RS485, CH_ID_RS232};

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        channel_t *ch = app_channel_get(ids[i]);
        if (ch == nullptr)
            continue;
        (void)channel_send(ch, data, len);
    }
}

static void _ol_send_fixed7(uint8_t cmd, uint8_t bright, uint8_t data)
{
    uint8_t frame[7] = {
        OL_FRAME_HEAD, 7U, cmd, bright, data, 0U, OL_FRAME_TAIL};

    frame[5] = _ol_bcc(frame, sizeof(frame));
    _ol_send(frame, sizeof(frame));
}

static uint16_t _ol_full_copy(uint8_t *dst, const uint8_t *text, uint16_t len, uint16_t max)
{
    uint16_t n = 0;

    for (uint16_t i = 0; i < len;) {
        uint8_t c = text[i];

        if (c >= OL_GBK_LEAD_MIN) {
            if ((uint16_t)(i + 1U) >= len)
                break;
            if ((uint16_t)(n + 2U) > max)
                break;
            dst[n++] = c;
            dst[n++] = text[i + 1U];
            i += 2U;
        } else {
            if ((uint16_t)(n + 1U) > max)
                break;
            dst[n++] = c;
            i++;
        }
    }

    return n;
}

static uint16_t _ol_line_copy(uint8_t *dst, const uint8_t *text, uint16_t len, uint16_t max)
{
    uint16_t n = 0;

    for (uint16_t i = 0; i < len;) {
        uint8_t c = text[i];

        if (c == 0x0AU) {
            if ((uint16_t)(n + 1U) > max)
                break;
            dst[n++] = 0x20U;
            i++;
            continue;
        }

        if (c >= OL_GBK_LEAD_MIN) {
            if ((uint16_t)(i + 1U) >= len)
                break;
            if ((uint16_t)(n + 2U) > max)
                break;
            dst[n++] = c;
            dst[n++] = text[i + 1U];
            i += 2U;
        } else {
            if ((uint16_t)(n + 1U) > max)
                break;
            dst[n++] = c;
            i++;
        }
    }

    return n;
}

void app_ldi_etc_display(uint8_t row, const uint8_t *text, uint16_t len)
{
    if (text == nullptr || len == 0U || row > OL_ROW_LINE_MAX)
        return;

    uint8_t frame[OL_FRAME_MAX];

    if (row == OL_ROW_FULL) {
        uint16_t max = (app_uart_baud_get() == APP_UART_BAUD_OFF)
                           ? OL_TEXT_MAX_FULL_96K
                           : OL_TEXT_MAX_FULL_FAST;
        uint16_t n = _ol_full_copy(&frame[4], text, len, max);
        if (n == 0U)
            return;

        uint16_t frame_len = (uint16_t)(n + 6U);
        if (frame_len > OL_FRAME_MAX)
            return;

        frame[0]           = OL_FRAME_HEAD;
        frame[1]           = (uint8_t)frame_len;
        frame[2]           = OL_CMD_FULL_SCREEN;
        frame[3]           = 0xFFU;
        frame[4U + n]      = _ol_bcc(frame, frame_len);
        frame[4U + n + 1U] = OL_FRAME_TAIL;
        _ol_send(frame, frame_len);
    } else {
        uint16_t n = _ol_line_copy(&frame[4], text, len, OL_LINE_DATA_LEN);
        if (n == 0U)
            return;

        while (n < OL_LINE_DATA_LEN)
            frame[4U + n++] = 0x20U;

        frame[0]                          = OL_FRAME_HEAD;
        frame[1]                          = OL_LINE_FRAME_LEN;
        frame[2]                          = (uint8_t)(OL_CMD_FULL_SCREEN + row);
        frame[3]                          = 0xFFU;
        frame[4U + OL_LINE_DATA_LEN]      = _ol_bcc(frame, OL_LINE_FRAME_LEN);
        frame[4U + OL_LINE_DATA_LEN + 1U] = OL_FRAME_TAIL;
        _ol_send(frame, OL_LINE_FRAME_LEN);
    }
}

void app_ldi_etc_clear(void)
{
    _ol_send_fixed7(OL_CMD_CLEAR, 0x00U, 0x00U);
}

void app_ldi_etc_lamp(uint8_t color)
{
    switch (color) {
        case 0x01:
            _ol_send_fixed7(OL_CMD_LANE_LIGHT, 0x00U, 0x01U);
            break;
        case 0x02:
        case 0x03:
            _ol_send_fixed7(OL_CMD_LANE_LIGHT, 0x00U, 0x00U);
            break;
        default:
            break;
    }
}

void app_ldi_etc_alarm(bool on)
{
    _ol_send_fixed7(OL_CMD_YELLOW_FLASH, 0x00U, on ? 0x01U : 0x00U);
}

void app_ldi_etc_heartbeat(void)
{
}
