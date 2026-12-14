/**
 * @file    app_ldi_mtc_bridge.c
 * @brief   LDI → 四川 MTC 费显协议转义钩子（`7B` 帧族组帧 + RS485/RS232 双口发送）
 *
 * 映射与 EIDE 开关见 doc/23_LDI到四川MTC与治超转义/README.md。
 */

#include "app_ldi_etc_bridge.h"

#include "app_dispatch.h"

const volatile uint8_t app_ldi_mtc_bridge_present = 1U;

#define MTC_FRAME_HEAD      (0x7BU)
#define MTC_FRAME_TAIL      (0x7DU)
#define MTC_CMD_ONE_LINE    (0x33U)
#define MTC_CMD_FULL_SCREEN (0x34U)
#define MTC_CMD_CLEAR       (0x35U)

#define MTC_ROW_FULL        (0U)
#define MTC_ROW_LINE_MAX    (6U)
#define MTC_TEXT_MAX_LINE   (70U)
#define MTC_TEXT_MAX_FULL   (71U)
#define MTC_FRAME_MAX       (74U)

#define MTC_GBK_LEAD_MIN (0x81U)
#define MTC_ASCII_ROW_BASE ('0')

static uint16_t _mtc_copy_text(uint8_t *dst, const uint8_t *text, uint16_t len, uint16_t max)
{
    uint16_t n = 0;

    for (uint16_t i = 0; i < len;) {
        uint8_t c = text[i];

        if (c == MTC_FRAME_TAIL) {
            i++;
            continue;
        }

        if (c >= MTC_GBK_LEAD_MIN) {
            if ((uint16_t)(i + 1U) >= len || text[i + 1U] == MTC_FRAME_TAIL) {
                i++;
                continue;
            }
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

static void _mtc_send(uint8_t *data, uint16_t len)
{
    static const channel_id_t ids[] = {CH_ID_RS485, CH_ID_RS232};

    for (size_t i = 0; i < sizeof(ids) / sizeof(ids[0]); i++) {
        channel_t *ch = app_channel_get(ids[i]);
        if (ch == nullptr)
            continue;
        (void)channel_send(ch, data, len);
    }
}

void app_ldi_etc_display(uint8_t row, const uint8_t *text, uint16_t len)
{
    if (text == nullptr || len == 0U || row > MTC_ROW_LINE_MAX)
        return;

    uint8_t frame[MTC_FRAME_MAX];
    uint16_t n;
    uint16_t frame_len;

    if (row == MTC_ROW_FULL) {
        n = _mtc_copy_text(&frame[2], text, len, MTC_TEXT_MAX_FULL);
        if (n == 0U)
            return;
        frame[0]      = MTC_FRAME_HEAD;
        frame[1]      = MTC_CMD_FULL_SCREEN;
        frame[2U + n] = MTC_FRAME_TAIL;
        frame_len     = (uint16_t)(n + 3U);
    } else {
        n = _mtc_copy_text(&frame[3], text, len, MTC_TEXT_MAX_LINE);
        if (n == 0U)
            return;
        frame[0]      = MTC_FRAME_HEAD;
        frame[1]      = MTC_CMD_ONE_LINE;
        frame[2]      = (uint8_t)(MTC_ASCII_ROW_BASE + row);
        frame[3U + n] = MTC_FRAME_TAIL;
        frame_len     = (uint16_t)(n + 4U);
    }

    _mtc_send(frame, frame_len);
}

void app_ldi_etc_clear(void)
{
    uint8_t frame[3] = {MTC_FRAME_HEAD, MTC_CMD_CLEAR, MTC_FRAME_TAIL};

    _mtc_send(frame, sizeof(frame));
}

void app_ldi_etc_lamp(uint8_t color)
{
    (void)color;
}

void app_ldi_etc_alarm(bool on)
{
    (void)on;
}

void app_ldi_etc_heartbeat(void)
{
}
