/**
 * @file    app_frame_scroll.c
 * @brief   整帧显存像素平移滚动实现 — 扫描帧边界节拍 + memmove 平移
 *
 * 契约一览见 app_frame_scroll.h 文件头；本文件实现 ①③④⑤⑥。
 */

#include "app_frame_scroll.h"

#include <string.h>
#include "cmsis_os2.h"
#include "dev_display.h"
#include "app_scroll.h"
#include "pl_task_guard.h"

/* ---- 速度域与节拍 ---- */
#define FRAME_SCROLL_SPEED_MAX    (500U) /* 速度上限：受扫描帧节拍内多步推进兜底 */
#define FRAME_SCROLL_STEP_MIN_MS  (2U)   /* 步进间隔下限（契约③防御） */
#define FRAME_SCROLL_IDLE_POLL_MS (20U)  /* 空闲轮询（无事件对象，低频无开销） */

/* ---- 滚动状态（调用方任务写 × 滚动任务读，经 s_mutex 串行）---- */
static volatile bool s_active;
static volatile frame_scroll_dir_t s_dir;
static volatile uint16_t s_step_ms;  /* 请求速度换算的步进间隔（ms） */
static volatile uint16_t s_sweep_ms; /* 面板一帧扫描周期（ms） */
static osMutexId_t s_mutex;          /* 状态互斥（惰性创建） */
static osThreadId_t s_task;          /* 滚动任务（惰性创建，动态栈走 ucHeap） */

static void _frame_scroll_task(void *argument);

/* ---- 状态锁（引擎未创建时无锁直通：仅 start 前调用路径，无并发）---- */
static inline void _lock(void)
{
    if (s_mutex)
        osMutexAcquire(s_mutex, osWaitForever);
}

static inline void _unlock(void)
{
    if (s_mutex)
        osMutexRelease(s_mutex);
}

/* ---- 引擎惰性创建（首个 start 时；零链接成本）---- */
static bool _ensure_engine(void)
{
    if (s_task != nullptr)
        return true;

    s_mutex = osMutexNew(nullptr);
    if (s_mutex == nullptr)
        return false;

    const osThreadAttr_t attr = {
        .name       = "frame_scroll",
        .priority   = osPriorityNormal,
        .stack_size = 1024U,
    };
    s_task = pl_task_create_checked(osThreadNew(_frame_scroll_task, nullptr, &attr), "frame_scroll");
    return s_task != nullptr;
}

/* ---- 回绕行暂存（已由 v_phase 相位映射取代，纵向不再搬显存）---- */

/* ---- 未对齐 32 位字拷贝（Cortex-M4 支持非对齐 LDR/STR）----
 * 库 memmove 为逐字节实现（实测 24KB ≈ 1.7ms），在 osKernelLock 内执行会
 * 卡住 scan_task 并把当前行拉长（行间亮带/顿挫）。字拷贝把开销降到 ~1/4。 */
typedef uint32_t __attribute__((may_alias, aligned(1))) fs_u32_t;

static inline void _copy_fwd(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    while (n >= 4U) {
        *(fs_u32_t *)(void *)dst = *(const fs_u32_t *)(const void *)src;
        dst += 4;
        src += 4;
        n -= 4U;
    }
    while (n > 0U) {
        *dst++ = *src++;
        n--;
    }
}

static inline void _copy_bwd(uint8_t *dst, const uint8_t *src, uint32_t n)
{
    while (n >= 4U) {
        n -= 4U;
        *(fs_u32_t *)(void *)(dst + n) = *(const fs_u32_t *)(const void *)(src + n);
    }
    while (n > 0U) {
        n--;
        dst[n] = src[n];
    }
}

/* ---- 单步平移 1px，越界像素从对侧回绕（契约①：循环滚动）----
 * 横向：显存内字拷贝平移（osKernelLock 内，开销已优化）；
 * 纵向：只改 v_phase 相位（prepare 按相位读源行），不搬显存、不持内核锁。 */
/* ---- 通行灯叠加层（右下角 32×32，与 tra1 渲染位置一致）----
 * 滚动画面照常平移（含第四行文本），叠加层由 prepare 在显示位置合成：
 * 内容覆盖滚动画面、本身不随滚动移动。启动时快照当前区域内容，
 * 滚动中由 tra1 经 app_frame_scroll_overlay_update 刷新。 */
#define LANE_PIN_SIZE (32U)
static uint8_t s_lane_pin[LANE_PIN_SIZE * LANE_PIN_SIZE];
static bool s_lane_pin_active;
static bool s_lane_pin_touched; /* 叠加层是否已被 tra1 更新过：已更新则 start 不再快照 */
static uint16_t s_lane_x, s_lane_y;

/* ---- 相位烘焙暂存（一行宽，覆盖各模组最大屏宽）---- */
#define FRAME_SCROLL_ROW_MAX (256U)
static uint8_t s_bake_row[FRAME_SCROLL_ROW_MAX];

/* ---- 行区间倒序（相位烘焙用，就地旋转的标准三步倒序）---- */
static void _rows_reverse(uint8_t *pm, uint16_t w, uint16_t from, uint16_t to)
{
    while (from < to) {
        to--;
        _copy_fwd(s_bake_row, &pm[(uint32_t)from * w], w);
        _copy_fwd(&pm[(uint32_t)from * w], &pm[(uint32_t)to * w], w);
        _copy_fwd(&pm[(uint32_t)to * w], s_bake_row, w);
        from++;
    }
}

/**
 * @brief  滚动会话归一化：把残留纵向相位烤进显存，显示回到恒等映射。
 * @note   停在哪算哪语义保持：烘焙后静止画面与冻结的滚动画面逐像素一致；
 *         随后任何静态渲染（text1/full/tra1/LDI）都在干净坐标空间进行，
 *         不会被上一会话的相位偏移错位（历史 bug：full 后 tra1 出现在第二行）。
 *         调用方（stop/start）持 osKernelLock 防滚动任务中途步进。
 */
static void _scroll_normalize(dev_display_t *d)
{
    if (d == NULL)
        return;

    osKernelLock();

    /* 相位烘焙：新[y] = 旧[(y+P)%H] = 行数组左旋 P（三步倒序实现） */
    if (d->v_phase != 0U && d->screen_rows <= FRAME_SCROLL_ROW_MAX) {
        const uint16_t p = d->v_phase;
        const uint16_t h = d->screen_cols;
        const uint16_t w = d->screen_rows;
        _rows_reverse(d->pixel_map, w, 0, h);
        _rows_reverse(d->pixel_map, w, 0, p);
        _rows_reverse(d->pixel_map, w, p, h);
    }
    d->v_phase = 0U;

    /* 叠加层写回显存：滚动中被 tra1 更新的通行灯回到静态画面 */
    if (s_lane_pin_active && d->screen_rows >= LANE_PIN_SIZE && d->screen_cols >= LANE_PIN_SIZE) {
        for (uint16_t y = 0; y < LANE_PIN_SIZE; y++)
            _copy_fwd(&d->pixel_map[((uint32_t)s_lane_y + y) * d->screen_rows + s_lane_x],
                      &s_lane_pin[y * LANE_PIN_SIZE], LANE_PIN_SIZE);
    }

    d->ov_buf = NULL; /* 锁内清叠加指针：prepare 不会看到半清状态（单帧闪烁根除） */

    osKernelUnlock();
}

static void _step(void)
{
    dev_display_t *d = dev_display_get();
    if (!d || d->screen_rows == 0U || d->screen_cols == 0U)
        return;

    uint8_t *pm      = d->pixel_map;
    const uint16_t w = d->screen_rows; /* 宽 = 每行像素数（坐标约定见 dev_display.h） */
    const uint16_t h = d->screen_cols; /* 高 = 行数 */
    const frame_scroll_dir_t dir = s_dir;

    if (dir == FRAME_SCROLL_DIR_UP || dir == FRAME_SCROLL_DIR_DOWN) {
        /* 纵向：相位映射（显示行 y 读逻辑行 y+v_phase）。
         * 上移=相位+1；下移=相位-1，模 h 回绕。 */
        if (dir == FRAME_SCROLL_DIR_UP) {
            d->v_phase = (d->v_phase + 1U >= (uint32_t)h) ? 0U : (uint16_t)(d->v_phase + 1U);
        } else {
            d->v_phase = (d->v_phase == 0U) ? (uint16_t)(h - 1U) : (uint16_t)(d->v_phase - 1U);
        }
        dev_display_commit_frame(d); /* 全屏语义：整帧内容已变 */
    } else {
        /* 横向：契约①，memmove 整体持 osKernelLock（scan_task prepare 锁外读 pixel_map）；
         * commit 解锁后单独调（osKernelLock 不可重入）。
         * 通行灯叠加层由 prepare 合成（本处无需处理，画面整体平移即可）。 */
        osKernelLock();
        switch (dir) {
            case FRAME_SCROLL_DIR_LEFT: /* 左移：左缘移出的像素从右缘进入 */
                for (uint16_t y = 0; y < h; y++) {
                    uint8_t *row = pm + (uint32_t)y * w;
                    const uint8_t first = row[0];
                    _copy_fwd(row, row + 1, w - 1U);
                    row[w - 1U] = first;
                }
                break;
            case FRAME_SCROLL_DIR_RIGHT: /* 右移：右缘移出的像素从左缘进入 */
                for (uint16_t y = 0; y < h; y++) {
                    uint8_t *row = pm + (uint32_t)y * w;
                    const uint8_t last = row[w - 1U];
                    _copy_bwd(row + 1, row, w - 1U);
                    row[0] = last;
                }
                break;
            default:
                break;
        }
        osKernelUnlock();

        dev_display_commit_frame(d); /* 全屏语义：整帧内容已变 */
    }
}

/* ---- 滚动任务：节拍源 = 面板扫描帧边界 ----
 * 不用 RTOS 超时当节拍器：scan_task 为 Realtime 且占满行间 CPU，超时唤醒
 * 会被随机推迟，步进节奏抖动（实测 24px/s 时表现为一卡一顿）。帧边界事件
 * 由 scan_task 在整帧重排完成后置位，节拍与面板刷新严格同步。
 * 帧内按 Bresenham 累加：平均速度 = 请求值，步进时刻为整数帧。 */
static void _frame_scroll_task(void *argument)
{
    (void)argument;
    uint32_t acc_ms = 0U;

    for (;;) {
        if (!s_active) {
            osDelay(FRAME_SCROLL_IDLE_POLL_MS);
            acc_ms = 0U;
            continue;
        }

        if (!dev_display_wait_sweep(FRAME_SCROLL_IDLE_POLL_MS))
            continue; /* 无显示/超时：防御继续 */
        if (!s_active)
            continue;

        const uint16_t step_ms  = s_step_ms;
        const uint16_t sweep_ms = s_sweep_ms;
        acc_ms += sweep_ms;
        while (acc_ms >= step_ms) { /* 高速时一帧内可推进多步（≤500px/s） */
            acc_ms -= step_ms;
            if (!s_active)
                break;
            _step();
        }
    }
}

/* ================================================================
 *  公开 API
 * ================================================================ */

bool app_frame_scroll_start(frame_scroll_dir_t dir, uint16_t speed_px_s)
{
    if (dir > FRAME_SCROLL_DIR_DOWN)
        return false;
    if (speed_px_s == 0U)
        return false;
    if (speed_px_s > FRAME_SCROLL_SPEED_MAX)
        speed_px_s = FRAME_SCROLL_SPEED_MAX;
    dev_display_t *d = dev_display_get();
    if (!d)
        return false; /* 契约⑥ */
    if (!_ensure_engine())
        return false;

    app_scroll_stop_all(); /* 契约⑤：与走字单向互斥 */

    _scroll_normalize(d); /* 上一会话残留相位烤进显存，新内容渲染在干净坐标空间 */

    /* 通行灯叠加层：右下角 32×32（与 tra1 渲染位置一致）；屏小于 32 不启用。
     * 仅在从未被 tra1 更新过时做首次快照（否则滚动启动会覆盖掉 tra1 已写入的
     * 红叉/绿箭——文本行渲染会把显存该区域填黑，快照会把黑写进叠加层）。
     * 几何字段在锁内接线：prepare 不会读到新旧几何混搭。 */
    osKernelLock();
    if (d->screen_rows >= LANE_PIN_SIZE && d->screen_cols >= LANE_PIN_SIZE) {
        s_lane_x = (uint16_t)(d->screen_rows - LANE_PIN_SIZE);
        s_lane_y = (uint16_t)(d->screen_cols - LANE_PIN_SIZE);
        s_lane_pin_active = true;
        if (!s_lane_pin_touched) {
            for (uint16_t y = 0; y < LANE_PIN_SIZE; y++)
                _copy_fwd(&s_lane_pin[y * LANE_PIN_SIZE],
                          &d->pixel_map[((uint32_t)s_lane_y + y) * d->screen_rows + s_lane_x],
                          LANE_PIN_SIZE);
        }
        d->ov_buf = s_lane_pin;
        d->ov_x   = s_lane_x;
        d->ov_y   = s_lane_y;
        d->ov_w   = LANE_PIN_SIZE;
        d->ov_h   = LANE_PIN_SIZE;

        /* 叠加层覆盖区显存清零：该区域的显示完全由叠加层负责（prepare 合成）。
         * 不清的话，静态渲染留在显存里的通行灯会随滚动画面平移出去，
         * 形成「一个滚动的灯 + 一个固定的灯」（历史 bug）。 */
        for (uint16_t y = 0; y < LANE_PIN_SIZE; y++)
            memset(&d->pixel_map[((uint32_t)s_lane_y + y) * d->screen_rows + s_lane_x],
                   COLOR_BLACK, LANE_PIN_SIZE);
    } else {
        s_lane_pin_active = false;
        d->ov_buf = NULL;
    }
    osKernelUnlock();

    /* 速度量化为「整数帧/像素」：步进间隔 = N × 一帧扫描周期（N≥1，四舍五入）。
     * 提交只在帧边界生效，非整数帧的间隔会让实际步进在相邻两档间交替
     * （24px/s → 3/4 帧交替），量化后每步节奏严格恒定，速度按量化值执行。 */
    uint32_t sweep_ms = ((uint32_t)d->scan_lines * DEV_DISPLAY_LINE_PERIOD_US) / 1000U;
    if (sweep_ms == 0U)
        sweep_ms = 1U;
    uint32_t raw_ms = 1000U / speed_px_s;
    uint32_t frames = (raw_ms + sweep_ms / 2U) / sweep_ms;
    if (frames == 0U)
        frames = 1U;
    uint32_t step_ms = frames * sweep_ms;
    if (step_ms < FRAME_SCROLL_STEP_MIN_MS)
        step_ms = FRAME_SCROLL_STEP_MIN_MS;

    _lock();
    s_dir      = dir;
    s_step_ms  = (uint16_t)step_ms;
    s_sweep_ms = (uint16_t)sweep_ms;
    s_active   = true;
    _unlock();
    return true;
}

void app_frame_scroll_stop(void)
{
    _lock();
    s_active = false;
    _unlock();

    _scroll_normalize(dev_display_get()); /* 相位烘焙 + 叠加层写回 + 锁内清叠加指针 */
    /* 在途单步可能多移 1px：停在哪算哪语义允许 */
}

/**
 * @brief  刷新通行灯叠加层内容（滚动中由 tra1 渲染后调用，固定显示不受滚动影响）。
 * @param  px      32×32 区域首像素指针（行主序，行间间隔 stride 字节）
 * @param  stride  行间字节间隔（= 屏宽）
 */
void app_frame_scroll_overlay_update(const uint8_t *px, uint16_t stride)
{
    if (!s_lane_pin_active || px == NULL)
        return;
    _lock();
    for (uint16_t y = 0; y < LANE_PIN_SIZE; y++)
        _copy_fwd(&s_lane_pin[y * LANE_PIN_SIZE], &px[(uint32_t)y * stride], LANE_PIN_SIZE);
    s_lane_pin_touched = true;
    _unlock();
}

bool app_frame_scroll_is_active(void)
{
    return s_active;
}

/* ---- 速度等级 → px/s 映射（1..5，横向/纵向独立）----
 * 取值对齐整数帧（179Hz 扫帧 5.6ms：N 帧/像素 = 1000/(N×5.6) px/s）。
 * 纵向按观感独立规划（慢速档的 1px 步进抖动更明显，整体快于旧版）；
 * 同一等级编号下两轴的实际像素速度不要求相等。 */
static const uint16_t s_level_h_speed[5] = {26U, 39U, 52U, 78U, 156U}; /* 7/5/3/2/1 帧/像素 */
static const uint16_t s_level_v_speed[5] = {30U, 36U, 45U, 60U, 89U};  /* 6/5/4/3/2 帧/像素 */

bool app_frame_scroll_start_level(frame_scroll_dir_t dir, frame_scroll_level_t level)
{
    if (level < FRAME_SCROLL_LEVEL_MIN || level > FRAME_SCROLL_LEVEL_MAX)
        return false;
    const bool vert = (dir == FRAME_SCROLL_DIR_UP || dir == FRAME_SCROLL_DIR_DOWN);
    const uint16_t px_s = vert ? s_level_v_speed[level - 1] : s_level_h_speed[level - 1];
    return app_frame_scroll_start(dir, px_s);
}
