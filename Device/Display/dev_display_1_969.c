/**
 * @file    dev_display_1_969.c
 * @brief   1-969 (1-1031兼容)模组派生类型 — 1/8扫描、2 通道、R/G/B 分离
 *
 * 实现 dev_display_ops: prepare (pixel_map→hub75_buff) + scan (BSRR 查表输出)
 * g_bsrr 查表放在 CCMRAM 中，避免 Flash 读取和分支。
 */

#include "dev_display.h"

#include <string.h>
#include "initcall.h"

/* ================================================================
 *  1-969 模组参数·
 * ================================================================ */
#define MODULE_CODE                "1000000969\n1000001031"

#define _1_969_MODULE_ROWS         (3U)  /* 每行模块数 */
#define _1_969_MODULE_COLS         (4U)  /* 每列模块数 */
#define _1_969_MODULE_PIXEL_ROW    (64U) /* 单模块每行的像素个数 */
#define _1_969_MODULE_PIXEL_COL    (32U) /* 单模块每列的像素个数 */
#define _1_969_CHANNELS_PER_MODULE (2U)  /* 每模块通道数（R1G1B1 + R2G2B2） */
#define _1_969_SCAN_LINES          (8U)  /* 1/8 扫描 */

/* ---- 派生参数（由模组参数计算，勿手动修改） ---- */
#define _1_969_SCREEN_ROWS    (_1_969_MODULE_ROWS * _1_969_MODULE_PIXEL_ROW) // 屏幕每行的像素个数
#define _1_969_SCREEN_COLS    (_1_969_MODULE_COLS * _1_969_MODULE_PIXEL_COL) // 屏幕每列的像素个数
#define _1_969_BUFFER_SIZE    (_1_969_SCREEN_ROWS * _1_969_SCREEN_COLS)
#define _1_969_TOTAL_CHANNELS (_1_969_MODULE_COLS * _1_969_CHANNELS_PER_MODULE)
#define _1_969_CHANNEL_PIXELS (_1_969_MODULE_PIXEL_ROW * _1_969_MODULE_PIXEL_COL * _1_969_MODULE_ROWS / _1_969_CHANNELS_PER_MODULE)
#define _1_969_SCAN_LINE_PX   (_1_969_CHANNEL_PIXELS / _1_969_SCAN_LINES)

/* ================================================================
 *  hub75_buff 布局
 *
 * HUB75 协议以"组"为单位移位输出，每组 16 字节对应 4×4 像素块。
 * 屏幕 16×16 像素 → 4×4 组，每组覆盖 4 行 × 4 列。
 *
 * 每个组 16 字节 = 4 行 × 4 列，每组内布局：
 *   偏移  row%4  col: 0   1   2   3
 *   ───── ─────  ───────────────────
 *    0..3    0       6   4   2   0   ← 行镜像 (3 - col)
 *    4..7    1       7   5   3   1   ← 行镜像 + 偏移 1
 *    8..11   2       8  10  12  14   ← 行正序 + 偏移 9
 *   12..15   3       9  11  13  15   ← 行正序 + 偏移 8
 *
 * 每组 2 字节一组（对应 R/G/B 三色），每组内 4 行的偏移规律
 * 由 HUB75 驱动芯片的数据输入格式决定。
 * ================================================================ */

#define GROUP_PIXEL_W 4  /* 每组覆盖的列数 */
#define GROUP_PIXEL_H 4  /* 每组覆盖的行数 */
#define GROUP_SIZE    16 /* 每组的字节数 = GROUP_PIXEL_W × GROUP_PIXEL_H */

/* 组内行偏移的基准值 */
#define GROUP_ROW0_OFFSET  0 /* row%4 == 0: 双字节对偏移 0 */
#define GROUP_ROW1_OFFSET  1 /* row%4 == 1: 双字节对偏移 1 */
#define GROUP_ROW2_OFFSET  9 /* row%4 == 2: 双字节对偏移 9 */
#define GROUP_ROW3_OFFSET  8 /* row%4 == 3: 双字节对偏移 8 */

#define GROUP_COLS_PER_ROW (_1_969_MODULE_ROWS * GROUP_PIXEL_W) /* 每行模块的水平组数 */

/* ---- BSRR 预计算查表 ----
 * 每通道每颜色预合并为端口组：单端口通道 1 次写、跨端口通道 2 次写，
 * scan 热路径从「每像素每通道 3 次写」降为 1~2 次（单行约 0.28ms，
 * 快速全刷的 8 行背靠背移位从 4.3ms 压缩到 2.2ms）。 */
typedef struct {
    uint32_t v0;
    GPIO_TypeDef *p0;
    uint32_t v1; /* 跨端口通道第二组；单端口通道为 0（p1=p0，写 0 无害） */
    GPIO_TypeDef *p1;
} _1_969_bsrr_t;

[[gnu::section(".ccmram")]] static _1_969_bsrr_t g_bsrr[_1_969_TOTAL_CHANNELS][8];

/* 通道分组（索引 0 基）：单端口 = R/G/B 同 GPIO 端口 */
static const uint8_t s_single_ch[] = {0U, 3U, 4U, 5U, 6U, 7U}; /* ch1,4,5,6,7,8 */
static const uint8_t s_split_ch[]  = {1U, 2U};                 /* ch2(G+B), ch3(B+E) */
#define SINGLE_CH_CNT (sizeof(s_single_ch) / sizeof(s_single_ch[0]))
#define SPLIT_CH_CNT  (sizeof(s_split_ch) / sizeof(s_split_ch[0]))

/** @brief 把一个 R/G/B 分量的开关值合并进通道颜色条目（按端口分组）。 */
static void _bsrr_merge(_1_969_bsrr_t *e, GPIO_TypeDef *port, uint32_t pin, bool on)
{
    uint32_t word = on ? pin : (pin << 16);
    if (e->p0 == NULL || e->p0 == port) {
        if (e->p0 == NULL)
            e->p0 = port;
        e->v0 |= word;
    } else if (e->p1 == NULL || e->p1 == port) {
        if (e->p1 == NULL)
            e->p1 = port;
        e->v1 |= word;
    }
}

/* ---- 1-969 实例 ---- */
typedef struct {
    dev_display_t me;
} dev_display_1_969_t;

[[gnu::section(".ccmram")]] static uint8_t _1_969_pixel_map[_1_969_BUFFER_SIZE];
[[gnu::section(".ccmram")]] static uint8_t _1_969_hub75_buff[_1_969_BUFFER_SIZE];
[[gnu::section(".ccmram")]] static uint16_t _1_969_row_dst[_1_969_SCREEN_COLS];

static dev_display_1_969_t g_1_969 = {
    .me = {
        .ops                 = nullptr, /* 由 dev_display_1_969_init 设置 */
        .module_rows         = _1_969_MODULE_PIXEL_ROW,
        .module_cols         = _1_969_MODULE_PIXEL_COL,
        .channels_per_module = _1_969_CHANNELS_PER_MODULE,
        .modules_per_row     = _1_969_MODULE_ROWS,
        .modules_per_col     = _1_969_MODULE_COLS,
        .scan_lines          = _1_969_SCAN_LINES,
        .screen_rows         = _1_969_SCREEN_ROWS,
        .screen_cols         = _1_969_SCREEN_COLS,
        .total_channels      = _1_969_TOTAL_CHANNELS,
        .channel_pixels      = _1_969_CHANNEL_PIXELS,
        .scan_line_pixels    = _1_969_SCAN_LINE_PX,
        .buffer_size         = _1_969_BUFFER_SIZE,
        .pixel_map           = _1_969_pixel_map,
        .hub75_buff          = _1_969_hub75_buff,
        .module_code         = MODULE_CODE,
        .light_level         = DEV_DISPLAY_BRIGHTNESS_MAX,
    },
};

dev_display_t *dev_display_1_969_get(void)
{
    return &g_1_969.me;
}

/* ================================================================
 *  prepare: pixel_map → hub75_buff 像素重排
 *
 *  pixel_map[] 按行优先存储（y * screen_rows + x），
 *  hub75_buff[] 按"组"组织以匹配 HUB75 移位寄存器输入时序。
 *  此函数将像素值从逻辑坐标映射到硬件输出缓冲。
 * ================================================================ */

static void _1_969_prepare(dev_display_t *dev)
{
    const uint16_t screen_rows = dev->screen_rows;
    const uint16_t screen_cols = dev->screen_cols;
    const uint8_t *pixel_map   = dev->pixel_map;
    uint8_t *hub75_buff        = dev->hub75_buff;

    /* 脏矩形行子集：prepare 按逻辑行整行拷贝，有效脏矩形
     * → 只重排矩形覆盖的 y 行范围；矩形无效 → 全量路径（保守回退）。 */
    uint16_t row_begin = 0;
    uint16_t row_end   = screen_cols;
    if (dev->dirty_rect_valid) {
        if (dev->dirty_rect_h == 0)
            return; /* 空矩形：无行变化，无需重排 */
        row_begin = dev->dirty_rect_y;
        if (row_begin >= screen_cols)
            return; /* 矩形整体在屏外（防御，提交侧已钳位） */
        uint32_t end = (uint32_t)row_begin + dev->dirty_rect_h;
        row_end      = (end > screen_cols) ? screen_cols : (uint16_t)end;
    }

    for (uint16_t row = row_begin; row < row_end; row++) {
        /* 垂直滚动相位映射：显示行 row 读逻辑行 (row+v_phase)%screen_cols。
         * 整帧纵向滚动不搬显存，只改相位（内容向上平移 v_phase 行）。
         * 叠加层：row 落在 (ov_y, ov_y+ov_h) 且 ov_buf 有效时，
         * 列 [ov_x, ov_x+ov_w) 读叠加缓冲（通行灯固定显示，覆盖滚动画面）。 */
        uint16_t src_row = row + dev->v_phase;
        if (src_row >= screen_cols)
            src_row = (uint16_t)(src_row - screen_cols);
        const uint8_t *src = pixel_map + (uint16_t)(src_row * screen_rows);
        uint8_t *dst = hub75_buff + _1_969_row_dst[row];

        uint16_t split = screen_rows; /* 叠加列起点；无叠加=整行 */
        const uint8_t *ovbuf = (const uint8_t *)dev->ov_buf; /* 本地副本，volatile 只对指针本身 */
        if (ovbuf != NULL && row >= dev->ov_y && row < (uint16_t)(dev->ov_y + dev->ov_h))
            split = dev->ov_x;

        /* 8 字节展开：整帧重排必须塞进一帧的行间空闲窗口（否则末行每帧多亮，
         * 纵向滚动时呈现为固定亮带/顿挫）。展开后循环开销约为逐字节的 1/4。 */
        uint16_t col = 0;
        for (; (uint32_t)col + 8U <= split; col += 8U) {
            dst[0]  = src[0];
            dst[2]  = src[1];
            dst[4]  = src[2];
            dst[6]  = src[3];
            dst[8]  = src[4];
            dst[10] = src[5];
            dst[12] = src[6];
            dst[14] = src[7];
            src += 8;
            dst += 16;
        }
        for (; col < split; col++) {
            *dst = *src++;
            dst += 2U;
        }

        /* 叠加列段：读叠加缓冲（连续行存） */
        if (split < screen_rows) {
            const uint8_t *ov = &ovbuf[((uint32_t)row - dev->ov_y) * dev->ov_w];
            for (uint16_t k = 0; k < dev->ov_w; k++) {
                *dst = ov[k];
                dst += 2U;
            }
        }
    }
}

/* ================================================================
 *  scan: 逐像素输出 — BSRR 查表 + CLK 脉冲
 *
 *  hub75_buff[] 存储的是颜色索引 (0~7)，扫描时查 g_bsrr
 *  得到该通道、该颜色的 R/G/B 三组 {port, BSRR_val}，直接 flush 输出。
 * ================================================================ */

static inline void _1_969_scan(dev_display_t *dev, uint8_t line)
{
    const uint16_t scan_line_pixels = dev->scan_line_pixels;
    const uint16_t channel_pixels   = dev->channel_pixels;
    const _1_969_bsrr_t (*bsrr)[8]  = g_bsrr;
    const uint8_t *base             = dev->hub75_buff + (uint16_t)line * scan_line_pixels;

    for (uint16_t pixel = 0; pixel < scan_line_pixels; pixel++, base++) {
        const uint8_t *cp = base;
        /* 单端口通道：每通道 1 次 BSRR 写 */
        for (uint8_t i = 0; i < SINGLE_CH_CNT; i++) {
            const _1_969_bsrr_t *e = &bsrr[s_single_ch[i]][cp[(uint16_t)channel_pixels * s_single_ch[i]]];
            e->p0->BSRR = e->v0;
        }
        /* 跨端口通道：每通道 2 次 BSRR 写（数据脚在 CLK 前全部就绪，顺序无关） */
        for (uint8_t i = 0; i < SPLIT_CH_CNT; i++) {
            const _1_969_bsrr_t *e = &bsrr[s_split_ch[i]][cp[(uint16_t)channel_pixels * s_split_ch[i]]];
            e->p0->BSRR = e->v0;
            e->p1->BSRR = e->v1;
        }
        pl_hub75_clock_pulse();
    }
}

/* ---- set_row: RUC7258E 译码器型行驱动 ---- */
static void _1_969_set_row(uint8_t row)
{
    pl_hub75_Decoder_set_row(row);
}

/* ---- ops 虚表 ---- */
static const dev_display_ops_t _1_969_ops = {
    .prepare = _1_969_prepare,
    .scan    = _1_969_scan,
    .set_row = _1_969_set_row,
};

/* ================================================================
 *  dev_display_1_969_init: 预计算 BSRR 查表 + 绑定 ops
 *
 *  g_bsrr[ch][c] 存储通道 ch 在颜色 c (0~7) 时的 R/G/B 引脚输出值。
 *  颜色 c 的 bit0→R, bit1→G, bit2→B:
 *    - R 亮: (c & 1) != 0 → BSRR 置位（高电平）
 *    - R 灭: (c & 1) == 0 → BSRR 复位（低电平）
 *    - G 亮: (c & 2) != 0,  B 亮: (c & 4) != 0
 *
 *  预计算避免扫描热路径中的分支判断。
 * ================================================================ */

void dev_display_1_969_init(void)
{
    g_1_969.me.ops = &_1_969_ops;
    dev_display_register(&g_1_969.me);

    for (uint16_t row = 0; row < _1_969_SCREEN_COLS; row++) {
        const uint16_t group_index = (uint16_t)((row >> 4) * 8U + (row & 7U));
        const uint16_t row_base = (uint16_t)(group_index * _1_969_SCAN_LINE_PX);
        const uint8_t row_offset = (uint8_t)(((row >> 3) & 1U) ? 0U : 1U);
        _1_969_row_dst[row] = (uint16_t)(row_base + row_offset);
    }

    for (uint8_t ch = 0; ch < g_1_969.me.total_channels; ch++) {
        GPIO_TypeDef *rp = g_hub75_pin_r[ch].port;
        const uint32_t rpin = g_hub75_pin_r[ch].pin;
        GPIO_TypeDef *gp = g_hub75_pin_g[ch].port;
        const uint32_t gpin = g_hub75_pin_g[ch].pin;
        GPIO_TypeDef *bp = g_hub75_pin_b[ch].port;
        const uint32_t bpin = g_hub75_pin_b[ch].pin;

        for (uint8_t color = 0; color < 8; color++) {
            _1_969_bsrr_t *e = &g_bsrr[ch][color];
            e->p0 = NULL;
            e->v0 = 0U;
            e->p1 = NULL;
            e->v1 = 0U;
            _bsrr_merge(e, rp, rpin, (color & 1U) != 0U);
            _bsrr_merge(e, gp, gpin, (color & 2U) != 0U);
            _bsrr_merge(e, bp, bpin, (color & 4U) != 0U);
            if (e->p1 == NULL)
                e->p1 = e->p0; /* 单端口通道：次组写 0 无害 */
        }
    }
}
hw_dev_initcall(dev_display_1_969_init);
