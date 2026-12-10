/**
 * @file    dev_display.c
 * @brief   HUB75 显示设备 — 通用 scan_task 骨架 + ISR 回调
 *
 * 派生的模组类型（P16、P10、静态等）通过 dev_display_ops 注入差异。
 * scan_task 负责调度，不被任何其他任务抢占（osPriorityRealtime）。
 */

#include "dev_display.h"

#include <string.h>
#include "cmsis_os2.h"
#include "initcall.h"
#include "pl_tim.h"
#include "pl_dwt.h"
#include "pl_task_guard.h"
#include "pl_task_static.h"
#include "SEGGER_RTT.h" /* 临时根因诊断（定位后清理） */

/* ---- 任务静态存储（栈 + TCB 落 CCMRAM，见 pl_task_static.h）----
 * scan_task：Realtime 优先级、启动期创建一次、永不退出。静态化后不再占 ucHeap
 * （省 1144B），CCM 占 1124B；CCM 零等待单周期访问，对扫屏热路径更友好。 */
PL_TASK_STATIC_STORAGE(scan, 256);

/* ---- 扫描任务行同步信号（二值信号量，ISR 直投）----
 * 不能用事件组：CMSIS osEventFlagsSet 在 ISR 中走 xEventGroupSetBitsFromISR
 * → 经 FreeRTOS Timer 守护任务中转。TIM3 行同步 2kHz 的投递洪流会让守护
 * 任务常驻就绪（优先级 25）→ 饿死全部 Normal(24)/EthLink(16) 任务（网络、
 * LDI 全灭）。二值信号量的 osSemaphoreRelease 在 ISR 中
 * 走 xSemaphoreGiveFromISR，直接唤醒 scan_task，不经任何守护任务。 */
static osSemaphoreId_t s_scan_sem;
static osEventFlagsId_t s_sweep_evt; /* 帧边界事件：扫完最后一行后置位（动画节拍源） */
#define SWEEP_EVT_BIT (1U << 0)
static dev_display_t *s_active_display;
static uint8_t *s_frame_front;
static uint8_t *s_frame_back;
static volatile uint8_t *s_pending_frame;
static volatile uint8_t s_frame_ready;

/* 脏矩形：commit_frame_rect 记录的待消费矩形。
 * 仅在 osKernelLock 保护下访问；未消费前多次提交合并为包围盒。 */
static uint16_t s_pending_rect_x, s_pending_rect_y, s_pending_rect_w, s_pending_rect_h;
static bool s_pending_rect_valid;

/* TIM4 PWM 相位步进（0..7）：每行锁存时随计数器一并清零，
 * 保证每行显示窗口内的 OE 波形完全一致（否则行间亮度差会随纵向滚动显现为闪烁）。 */
static uint8_t s_pwm_cnt;

/* [临时] 快速全刷验证计数（定位后删除） */
volatile uint32_t g_disp_dbg_fast_cnt;
/* [临时] 计时探针（周期数 @168MHz，定位后删除） */
volatile uint32_t g_disp_dbg_scan_max; /* ops->scan 单行最大耗时 */
volatile uint32_t g_disp_dbg_fs_last;  /* 快速全刷最近一次总耗时 */
volatile uint32_t g_disp_dbg_fs_max;   /* 快速全刷最大耗时 */

/* [临时] 行锁存环形探针（定位后删除）：每次锁存记录行号 + 与上次锁存的
 * 周期差。J-Link 后台直读，观察过渡帧的行显示窗口分布（暗行/亮行根因）。 */
#define LATCH_PROBE_N (24U)
typedef struct {
    volatile uint32_t delta; /* 与上次锁存的周期差（168MHz 周期 = 5.95ns） */
    volatile uint8_t row;
} latch_probe_ent_t;
static volatile latch_probe_ent_t g_latch_probe[LATCH_PROBE_N];
static volatile uint32_t g_latch_probe_idx;
static volatile uint32_t g_latch_prev_cyc;
/* [临时] prepare 最近耗时（周期） */
volatile uint32_t g_disp_dbg_prep_last;

static inline void _latch_probe_note(uint8_t row)
{
    uint32_t c = pl_dwt_get_cycles();
    uint32_t i = g_latch_probe_idx % LATCH_PROBE_N;
    g_latch_probe[i].delta = c - g_latch_prev_cyc;
    g_latch_probe[i].row   = row;
    g_latch_prev_cyc       = c;
    g_latch_probe_idx++;
}

/* [临时] 每行 OE 点亮时间累计（20µs 粒度，TIM4 ISR 内统计）：
 * 真实亮度分布的直接度量（行窗口 × OE 占空）。J-Link 清零后
 * 滚动一段时间再读，即得各行亮度比。定位后删除。 */
volatile uint32_t g_row_on[8];
volatile uint8_t g_cur_row;

/* [临时] 行 7 补偿灭屏倒数（TIM4 ISR 计数，0=未武装）：在 prepare
 * 进行到 455µs 时灭屏，截断行 7 的旧内容显示（尾部 = scan 时长，
 * 两段合计 ≈ 700µs，消除每步 +10% 的行 7 亮脉冲）。定位后删除。 */
static volatile uint8_t s_blank_ticks;

/* ---- 实例注册（由派生模组的 hw_dev_initcall 调用）---- */
void dev_display_register(dev_display_t *dev) { s_active_display = dev; }

dev_display_t *dev_display_get(void) { return s_active_display; }

/* ---- 「整机无显示驱动」构建的调用侧守卫（运行时判空，无编译期开关）----
 *
 * 显示模组驱动未编入的构建（Device/Display 下不编 dev_display_*.c）里
 * s_active_display 恒为 nullptr：显存/查表/扫描任务全都不存在。
 * 凡「必须显示才能完成」的入口先经本函数判空 → 安全跳过或降级。
 * （`what` = 调用点标签，本函数不打印、不告警，仅保留供调试器观察。） */
bool dev_display_guard(const char *what)
{
    (void)what;
    return (s_active_display != nullptr);
}

void dev_display_commit_frame(dev_display_t *dev)
{
    if (!dev)
        return;

    osKernelLock();
    s_pending_frame      = dev->pixel_map;
    s_frame_ready        = 1U;
    s_pending_rect_valid = false; /* 全屏语义：矩形失效 → prepare 全量重排 */
    osKernelUnlock();
}

void dev_display_commit_frame_rect(dev_display_t *dev, uint16_t x, uint16_t y, uint16_t w, uint16_t h)
{
    if (!dev || w == 0 || h == 0)
        return;

    /* 矩形钳位到屏幕（screen_rows=宽 / screen_cols=高）；整体越界 → 不可见，不提交 */
    if (x >= dev->screen_rows || y >= dev->screen_cols)
        return;
    if ((uint32_t)x + w > dev->screen_rows)
        w = (uint16_t)(dev->screen_rows - x);
    if ((uint32_t)y + h > dev->screen_cols)
        h = (uint16_t)(dev->screen_cols - y);
    if (w == 0 || h == 0)
        return;

    osKernelLock();
    if (s_frame_ready != 0U && !s_pending_rect_valid) {
        /* 已有未消费的全屏提交：保持全屏语义（全量 prepare 覆盖一切，新矩形无增量） */
    } else if (s_frame_ready != 0U) {
        /* 与未消费的脏矩形合并为包围盒：连续多槽提交只消费最后一帧，
         * 不合并会丢掉中间清行的 prepare（残影）。 */
        uint32_t x2  = (uint32_t)s_pending_rect_x + s_pending_rect_w;
        uint32_t y2  = (uint32_t)s_pending_rect_y + s_pending_rect_h;
        uint32_t nx2 = (uint32_t)x + w;
        uint32_t ny2 = (uint32_t)y + h;
        uint16_t nx  = (s_pending_rect_x < x) ? s_pending_rect_x : x;
        uint16_t ny  = (s_pending_rect_y < y) ? s_pending_rect_y : y;
        s_pending_rect_x = nx;
        s_pending_rect_y = ny;
        s_pending_rect_w = (uint16_t)(((x2 > nx2) ? x2 : nx2) - nx);
        s_pending_rect_h = (uint16_t)(((y2 > ny2) ? y2 : ny2) - ny);
    } else {
        s_pending_rect_x = x;
        s_pending_rect_y = y;
        s_pending_rect_w = w;
        s_pending_rect_h = h;
        s_pending_rect_valid = true;
    }
    s_pending_frame = dev->pixel_map;
    s_frame_ready   = 1U;
    osKernelUnlock();
}

/* ---- TIM 周期回调（前向声明，实现在文件末尾）---- */
static void _on_tim3_period(void);
static void _on_tim4_period(void);

/* ---- 硬件初始化（所有模组通用）---- */
void dev_display_init(void)
{
    pl_hub75_init();
    pl_tim_register_period_cb(PL_TIM3, _on_tim3_period);
    pl_tim_register_period_cb(PL_TIM4, _on_tim4_period);
}
hw_dev_initcall(dev_display_init);

/* ---- 扫描任务骨架 ---- */
static void scan_task(void *arg)
{
    dev_display_t *dev = (dev_display_t *)arg;
    static uint8_t scan_line;
    pl_tim_handle_t tim4 = pl_tim_get_handle(PL_TIM4);

    pl_tim_start_it(pl_tim_get_handle(PL_TIM3));
    pl_tim_start_it(pl_tim_get_handle(PL_TIM4));

    s_frame_front = dev->pixel_map;
    s_frame_back  = dev->pixel_map;

    for (;;) {
        osSemaphoreAcquire(s_scan_sem, osWaitForever);

        /* 模组专用扫描输出 */
        {
            uint32_t t0 = pl_dwt_get_cycles(); /* [临时] 诊断 */
            dev->ops->scan(dev, scan_line);
            uint32_t cyc = pl_dwt_get_cycles() - t0;
            if (cyc > g_disp_dbg_scan_max)
                g_disp_dbg_scan_max = cyc;
        }

        /* OE/LAT 原子窗口（所有模组通用）。
         * 锁存后复位 TIM4 计数器与 PWM 步进相位：每行显示窗口内的 OE 波形
         * 完全一致，消除行间亮度差（纵向滚动时会显现为闪烁）。 */
        osKernelLock();
        pl_tim_irq_disable(TIM4_IRQn);
        pl_hub75_oe_set(true);
        if (dev->ops->set_row) {
            g_cur_row = scan_line; /* [临时] 探针 */
            dev->ops->set_row(scan_line);
        }
        pl_hub75_latch_pulse();
        pl_tim_reset_counter(tim4);
        s_pwm_cnt = 0U;
        pl_tim_irq_enable(TIM4_IRQn);
        osKernelUnlock();
        _latch_probe_note(scan_line); /* [临时] 探针 */

        scan_line = (scan_line + 1) % dev->scan_lines;

        /* 一帧扫描结束 → 在下一帧行 0 到来前的空闲窗口消费并重排待显示帧。
         * 不推迟行 0、不延长末行显示：若在行 0 之前重排，末行会额外点亮一个
         * prepare 时长，滚动/高频刷新时表现为周期性亮度脉冲（闪烁）；半帧位置
         * 重排则会让本次扫描前后半帧不同步（撕裂）。 */
        if (scan_line == 0U) {
            osKernelLock();
            bool frame_ready = s_frame_ready != 0U;
            bool rect_valid  = false;
            uint16_t rect_x = 0, rect_y = 0, rect_w = 0, rect_h = 0;
            if (frame_ready) {
                s_frame_front = (uint8_t *)s_pending_frame;
                s_frame_back  = dev->hub75_buff;
                /* ④a：把待消费脏矩形取出（锁内），随后经 dev 字段传给 prepare */
                rect_valid       = s_pending_rect_valid;
                rect_x           = s_pending_rect_x;
                rect_y           = s_pending_rect_y;
                rect_w           = s_pending_rect_w;
                rect_h           = s_pending_rect_h;
                s_pending_rect_valid = false;
                s_frame_ready    = 0U;
            }
            osKernelUnlock();

            if (frame_ready) {
                dev->dirty = false;
                /* prepare 签名不变，脏矩形经 dev 字段传递（仅 scan_task 写，
                 * prepare 在 scan_task 上下文读取，无并发）；返回后复位 */
                dev->dirty_rect_valid = rect_valid;
                dev->dirty_rect_x     = rect_x;
                dev->dirty_rect_y     = rect_y;
                dev->dirty_rect_w     = rect_w;
                dev->dirty_rect_h     = rect_h;
                /* [临时] 行 7 补偿武装：行 7 旧内容显示截止于 prepare 起点后
                 * 455µs（455 = 700 − scan 尾部 ≈245µs），由 TIM4 ISR 计数到点
                 * 灭屏；快刷开始前未触发则清除（prepare < 455µs 的脏矩形提交
                 * 不需要补偿，一次性的轻微偏差不可感知）。 */
                {
                    uint32_t prep_us = (g_disp_dbg_prep_last + 84U) / 168U; /* 上次实测 */
                    s_blank_ticks = (prep_us >= 455U) ? (uint8_t)((455U + 10U) / 20U) : 0U;
                }
                {
                    uint32_t p0 = pl_dwt_get_cycles(); /* [临时] 诊断 */
                    if (dev->ops->prepare)
                        dev->ops->prepare(dev);
                    g_disp_dbg_prep_last = pl_dwt_get_cycles() - p0;
                }
                dev->dirty_rect_valid = false;

                /* 快速全刷：8 个扫描行背靠背移位+锁存，全程 OE 熄灭。
                 * 1/8 扫面板的行组渐进锁存会让新帧在 6.4ms 内逐行切换，
                 * 垂直滚动时每个字呈现「拉长又缩回」的循环；快速全刷把
                 * 切换窗口压缩到自身时长，再以全局灭屏把它整个藏起来——
                 * 眼睛看不到任何中间态（无 1px 剪切）。 */
                g_disp_dbg_fast_cnt++; /* [临时] 验证计数（定位后删除） */
                {
                    uint32_t fs0 = pl_dwt_get_cycles(); /* [临时] 诊断 */
                    osKernelLock();
                    pl_tim_irq_disable(TIM4_IRQn);
                    s_blank_ticks = 0U; /* [临时] 未触发的补偿倒数随快刷开始作废 */
                    pl_hub75_oe_set(true);
                    for (uint8_t l = 0; l < dev->scan_lines; l++) {
                        dev->ops->scan(dev, l);
                        if (dev->ops->set_row) {
                            g_cur_row = l; /* [临时] 探针 */
                            dev->ops->set_row(l);
                        }
                        pl_hub75_latch_pulse();
                        _latch_probe_note(l); /* [临时] 探针 */
                    }
                    osKernelUnlock();
                    uint32_t fsc = pl_dwt_get_cycles() - fs0;
                    g_disp_dbg_fs_last = fsc;
                    if (fsc > g_disp_dbg_fs_max)
                        g_disp_dbg_fs_max = fsc;
                }
                /* 相位重对齐（灭屏保持到新鲜行节拍）：
                 * 边界处理占用了行 7 的显示窗口，若立即消费合并的陈旧
                 * 行节拍锁存行 0，行 0 的窗口只剩约半个行周期（顶部暗行，
                 * 位置固定、不随滚动内容移动）。排空陈旧节拍、等新鲜节拍
                 * 后立即完成行 0 的扫描+锁存：窗口恢复满 700µs。 */
                (void)osSemaphoreAcquire(s_scan_sem, 0U);
                (void)osSemaphoreAcquire(s_scan_sem, osWaitForever);
                pl_tim_reset_counter(tim4);
                s_pwm_cnt = 0U;
                pl_hub75_oe_set(false); /* 解灭屏：行 7 显示新内容直至行 0 锁存（= scan 时长，补偿尾部） */
                pl_tim_irq_enable(TIM4_IRQn);
                dev->ops->scan(dev, 0);
                osKernelLock();
                pl_tim_irq_disable(TIM4_IRQn);
                pl_hub75_oe_set(true);
                if (dev->ops->set_row) {
                    g_cur_row = 0; /* [临时] 探针 */
                    dev->ops->set_row(0);
                }
                pl_hub75_latch_pulse();
                pl_tim_reset_counter(tim4);
                s_pwm_cnt = 0U;
                pl_tim_irq_enable(TIM4_IRQn);
                osKernelUnlock();
                _latch_probe_note(0); /* [临时] 探针 */
                scan_line = 1; /* 行 0 已锁存，主循环从行 1 继续 */
            }

            /* 帧边界事件：帧重排完成后才置位，等待方在下一帧起点才开始改源 */
            if (s_sweep_evt)
                osEventFlagsSet(s_sweep_evt, SWEEP_EVT_BIT);
        }
    }
}

bool dev_display_wait_sweep(uint32_t timeout_ms)
{
    if (s_sweep_evt == NULL)
        return false;
    uint32_t ticks = (timeout_ms == 0U) ? osWaitForever : timeout_ms;
    uint32_t flags = osEventFlagsWait(s_sweep_evt, SWEEP_EVT_BIT, osFlagsWaitAny, ticks);
    return (flags & SWEEP_EVT_BIT) != 0U;
}

/* ---- 软件初始化（创建事件 + 扫描任务）---- */
void dev_display_start(void)
{
    s_scan_sem = osSemaphoreNew(1, 0, NULL);
    s_sweep_evt = osEventFlagsNew(NULL);
    pl_dwt_init(); /* [临时] 诊断计时基准 */
    if (s_scan_sem == NULL) {
        /* 信号量创建失败：scan_task 会在 osSemaphoreAcquire 上自旋并饿死
         * 低优先级任务（喂狗门控会兜底复位）。此处直接放弃显示扫描，
         * 让协议/网络继续运行。 */
        SEGGER_RTT_printf(0, "[disp] sem_new FAIL\n");
        return;
    }

    dev_display_t *dev = s_active_display;

    /* 无显示驱动链接的构建：无扫描对象 → 不创建 scan_task、
     * 不启动 TIM3（行同步）/ TIM4（PWM 调光），整机其余功能（协议 / 网络 / IO）照常。
     * TIM3/TIM4 的启动唯一入口就是本任务体内的 pl_tim_start_it，不建任务即不启动。 */
    if (!dev_display_guard("scan_task"))
        return;

    dev->dirty = true;

    const osThreadAttr_t attr = {
        .name       = "scan_task",
        .priority   = osPriorityRealtime,
        PL_TASK_STATIC_ATTR(scan, 256),
    };
    pl_task_create_checked(osThreadNew(scan_task, dev, &attr), "scan_task");
}
sw_dev_initcall(dev_display_start);

/* ---- 通用像素操作 ---- */
void dev_display_set_pixel(dev_display_t *dev, uint16_t x, uint16_t y, display_color_t color)
{
    if (!dev)
        return; /* 无显示驱动构建：显存不存在，写操作安全丢弃 */
    if (x < dev->screen_rows && y < dev->screen_cols) {
        dev->pixel_map[y * dev->screen_rows + x] = (uint8_t)color;
        dev->dirty                               = true;
    }
}

void dev_display_set_brightness(dev_display_t *dev, uint8_t level)
{
    if (!dev)
        return; /* 无显示驱动构建：无亮度对象，安全丢弃 */
    if (level > DEV_DISPLAY_BRIGHTNESS_MAX) level = DEV_DISPLAY_BRIGHTNESS_MAX;
    dev->light_level = level;
}

void dev_display_fill(dev_display_t *dev, uint16_t x, uint16_t y, uint16_t w, uint16_t h, display_color_t color)
{
    if (!dev)
        return; /* 无显示驱动构建：无显存可填，安全丢弃 */
    /* 起点越界：整区域不可见，直接丢弃。
     * 必须先判起点再截断——否则 screen_rows - x / screen_cols - y 无符号下溢成巨值，
     * memset/行循环写穿 pixel_map（CCMRAM）导致 HardFault。 */
    if (x >= dev->screen_rows || y >= dev->screen_cols)
        return;
    /* 截断判断用 32 位运算：右对齐下溢 cur_x≈0xFFF0 时，x+w 的 uint16 加法回绕成
     * 小值会绕过判界，故用 (uint32_t)x + w 相加后识别越界并截断 */
    if ((uint32_t)x + w > dev->screen_rows) w = dev->screen_rows - x;
    if ((uint32_t)y + h > dev->screen_cols) h = dev->screen_cols - y;

    for (uint16_t row = 0; row < h; row++)
        memset(&dev->pixel_map[(y + row) * dev->screen_rows + x], (uint8_t)color, w);
    dev->dirty = true;
}

void dev_display_draw_bitmap(dev_display_t *dev, uint16_t x, uint16_t y, uint16_t w, uint16_t h, const uint8_t *bitmap, display_color_t color)
{
    if (!dev)
        return; /* 无显示驱动构建：无显存可写，安全丢弃 */
    /* 起点越界早退（与 fill 对齐）：x+w / y+h 为 uint16 加法，
     * 起点已回绕出屏时 32 位判界也无法救回，直接丢弃整区域 */
    if (x >= dev->screen_rows || y >= dev->screen_cols)
        return;

    /* 越界裁剪绘制：位图矩形与屏幕取交集，只画可见部分——
     * 字形框（字号 × 字号）高于可用屏高时画出其可见部分，而不是整块丢弃
     * （贵州治超 0x20 在单模组 32×16 台架需 24/32 点阵露出上半部分；224×64 整机
     * 字形全在屏内，走等价快路径、现有表现零变化）。完全无交集（w/h=0）不落笔。
     *
     * 位图布局 MSB-first 行打包：第 row 行占 row_bytes=(w+7)/8 字节，
     * bit(col) = bitmap[row*row_bytes + col/8] & (0x80 >> (col%8))。
     * 起点 x/y 为无符号且 ≥0 → 裁剪只可能发生在右/下边界，行首与行内 bit 偏移
     * 恒从 0 起，位序不会错位（无需跳行首/行尾残位）。
     * vis_w==w 且 vis_h==h（完全在屏内，常见路径）时本循环与旧快路径逐像素等价
     * （同源地址、同目的地址、同位序，指针寻址无额外开销）。 */
    uint16_t vis_w = ((uint32_t)x + w <= dev->screen_rows) ? w : (uint16_t)(dev->screen_rows - x);
    uint16_t vis_h = ((uint32_t)y + h <= dev->screen_cols) ? h : (uint16_t)(dev->screen_cols - y);
    if (vis_w == 0U || vis_h == 0U)
        return;

    uint16_t row_bytes = (w + 7) / 8;
    for (uint16_t row = 0; row < vis_h; row++) {
        const uint8_t *src = &bitmap[(uint32_t)row * row_bytes]; /* 被裁掉的底部行不再读取 */
        /* 索引中间值用 uint32 防 (y+row)*rows 的 uint16 回绕；交集保证终值在 pixel_map 内 */
        uint8_t *dst = &dev->pixel_map[(uint32_t)(y + row) * dev->screen_rows + x];
        for (uint16_t col = 0; col < vis_w; col++) {
            if (src[col / 8] & (0x80 >> (col % 8)))
                dst[col] = (uint8_t)color;
        }
    }
    dev->dirty = true;
}

/* ---- TIM 周期回调（通过 pl_tim_register_period_cb 注册到 Platform 层）---- */

static void _on_tim3_period(void)
{
    /* ISR 直投（xSemaphoreGiveFromISR）：未消费时释放失败为正常语义
     * （行同步信号合并），不构成错误。 */
    if (s_scan_sem != NULL) {
        (void)osSemaphoreRelease(s_scan_sem);
    }
}

static void _on_tim4_period(void)
{
    dev_display_t *dev = dev_display_get();

    /* 无显示驱动构建：TIM4 未被启动（dev_display_start 提前返回）本 ISR 不会触发；
     * 判空属纵深防御 —— 若将来有其它路径启动 TIM4，也不会解引用空指针。 */
    if (dev == nullptr)
        return;

    if (s_blank_ticks != 0U) { /* [临时] 行 7 补偿灭屏倒数 */
        if (--s_blank_ticks == 0U)
            pl_hub75_oe_set(true);
    } else {
        pl_hub75_oe_set(s_pwm_cnt >= dev->light_level);
    }
    if (s_pwm_cnt < dev->light_level)
        g_row_on[g_cur_row & 7U]++; /* [临时] 每行点亮时间累计 */
    s_pwm_cnt = (s_pwm_cnt + 1) & 7;
}
