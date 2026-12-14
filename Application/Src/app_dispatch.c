/**
 * @file    app_dispatch.c
 * @brief   协议调度框架实现（Application 层核心）
 *
 * 接收：物理接口 → 通道任务 → app_channel_dispatch() → ring buffer + g_ch_queue
 *       → frame_dispatch_task() → 协议探测 → frame_queue → 协议处理任务；
 * 发送：ch_ops 虚表分派（OCP）。全部调度状态收敛于 dispatch_ctx_t g_dispatch。
 * 多协议共享 RB / 绑定矩阵见 doc/05_协议模块多协议兼容优化/01_architecture.md。
 */

#include "app_dispatch.h"
#include "FreeRTOS.h"
#include "cmsis_os2.h"
#include "bit_utils.h"
#include "initcall.h"
#include "app_factory_test.h"
#include "pl_task_static.h"

/* ---- WAIT 头阻塞预算（any_wait 强制重同步阈值）----
 * 帧头已匹配但数据未到齐、且头部前缀在预算内**无任何前进** → 判「残帧卡头」，
 * 强制 skip 1 字节重同步（见 frame_dispatch_task）。取值 1000ms = 最长帧
 * （RLS 530B @9600bps ≈ 552ms）的 ~1.8× 余量；不可取 500ms（会打断合法长帧，
 * 依据见 doc/15 §9）。可用 -DFRAME_WAIT_BUDGET_MS=xxx 覆盖。 */
#ifndef FRAME_WAIT_BUDGET_MS
#define FRAME_WAIT_BUDGET_MS 1000U
#endif

/* ---- 通道通知投递重试预算 ----
 * ch_queue 投递失败（队列满）时先重试一次再计数丢弃（见 app_channel_dispatch）。
 * 队列 32 深、消费者为最高优先级独立任务，正常瞬时排空；20ms 足以覆盖一次任务
 * 切换 + 一轮探测。 */
#ifndef DISPATCH_NOTIFY_RETRY_MS
#define DISPATCH_NOTIFY_RETRY_MS 20U
#endif

/* ---- 分发任务空闲滴答（ms）----
 * WAIT 预算原本只在「被通知唤醒后」检查：总线空闲（残帧卡头后无新字节）时预算
 * 永不到期，残帧可无限期卡在 RB 头部，被后续无关字节（如周期心跳的 0x0D）补齐
 * 成一个「看似合法」的帧被误认领。空闲滴答给等待补上时间维度：超时且无通知时，
 * 对在册 RB 兑现同一预算判据（见 _wait_budget_poll）。
 * 100ms 远小于任何正常分块间隔，不干扰合法攒帧；可用 -D 覆盖。 */
#ifndef DISPATCH_IDLE_POLL_MS
#define DISPATCH_IDLE_POLL_MS 100U
#endif

/* 栈 + TCB 落 CCMRAM（启动期创建一次、永不退出；任务栈仅被 CPU 访问，不经 DMA） */
PL_TASK_STATIC_STORAGE(frame_dispatch, 256);

/* ---- g_ch_queue 静态分配 ---- */
static StaticQueue_t s_ch_queue_cb;
static channel_t *s_ch_queue_buf[MAX_CHANNELS];
static const osMessageQueueAttr_t s_ch_queue_attr = {
    .name    = "g_ch_queue",
    .cb_mem  = &s_ch_queue_cb,
    .cb_size = sizeof(s_ch_queue_cb),
    .mq_mem  = s_ch_queue_buf,
    .mq_size = sizeof(s_ch_queue_buf),
};

/* ---- 帧分发任务缓冲区 ---- */
static uint8_t _msg_dispatch_buf[sizeof(frame_msg_t) + FRAME_DATA_MAX_LEN];

/* ---- WAIT 头阻塞预算状态（**按物理 RB 分槽**，frame_dispatch_task 单消费者独占）----
 * 进度判据 = 头部前缀指纹，不是 avail 增长：残帧卡头时新数据仍会推高 avail，
 * 按 avail 重置预算会使强制重同步永不触发（该 RB 永久不消费，见 doc/15 §9）。
 * 按 RB 分槽：全局单状态会被「另一条 RB 的到达」不断重置，卡头 RB 永不到期。
 * 通知唤醒路径与空闲超时路径共用这三个数组（见 _wait_budget_poll）。 */
static bool     s_wait_active[RB_CNT_MAX];  /**< 各 RB 的 WAIT 预算激活 */
static uint32_t s_wait_tick[RB_CNT_MAX];    /**< 各 RB 的预算起点 tick */
static uint32_t s_wait_head_fp[RB_CNT_MAX]; /**< 各 RB 预算起点的头部前缀指纹 */

/* ================================================================
 *  环形缓冲区池 — 一物理通道一 RB，体由协议 TU RB_PROVIDE_WEAK 提供
 *
 *  未编入任何 provide → weak 函数指针为 0 → acquire 返回 nullptr。
 *  编入 ≥1 协议 provide → 保留一个 getter（内含 SRAM static 缓冲）。
 * ================================================================ */

extern ring_buffer_t *RB_PROVIDE_RJ45(void) __attribute__((weak));
extern ring_buffer_t *RB_PROVIDE_RS485(void) __attribute__((weak));
extern ring_buffer_t *RB_PROVIDE_RS232(void) __attribute__((weak));

typedef ring_buffer_t *(*rb_provide_fn_t)(void);

static const rb_provide_fn_t g_rb_provide[RB_CNT_MAX] = {
    [RB_SLOT_RJ45]  = RB_PROVIDE_RJ45,
    [RB_SLOT_RS485] = RB_PROVIDE_RS485,
    [RB_SLOT_RS232] = RB_PROVIDE_RS232,
};

static const char *const names[RB_CNT_MAX] = {
    [RB_SLOT_RJ45]  = "rb_rj45",
    [RB_SLOT_RS485] = "rb_rs485",
    [RB_SLOT_RS232] = "rb_rs232",
};

/* 契约：`g_rb_provide` / `names` 两条表须逐槽对齐 `rb_slot_t`（长度 = RB_CNT_MAX、
 * 下标 = 槽号），槽号须连续 0/1/2，容量须为产品口径 1536 / 768 / 768——改错会
 * 错槽取体（acquire 返回错缓冲）或越界读表。见
 * doc/05_协议模块多协议兼容优化/01_architecture.md §2.1（一物理通道一 RB）。 */

/* ================================================================
 *  调度上下文 — 全部运行时的唯一状态聚合
 *
 *  新增调度相关字段只需在此结构体中增加即可，
 *  所有调度函数统一通过 g_dispatch 访问。
 * ================================================================ */

dispatch_ctx_t g_dispatch;           /**< 全局调度上下文 */
osThreadId_t g_dispatch_task_handle; /**< 帧分发任务句柄（外部用于 Suspend/Resume） */
volatile uint32_t g_dispatch_drop_count; /**< 推入协议队列失败（背压超时）丢帧数 */

/* ================================================================
 *  工具函数
 * ================================================================ */

/**
 * @brief 协议掩码 → 数组索引
 *
 * 通过 bit_ctz64 计算尾零位数，将 bitmask 映射为 0~63 的索引。
 *
 * @param mask  协议掩码（必须是 2 的幂或 0）
 * @return      对应的数组索引，mask=0 返回 0xFF
 */
uint8_t proto_index(proto_mask_t mask)
{
    if (mask == 0) return 0xff;
    return bit_ctz64(mask);
}

/* ================================================================
 *  协议注册 — 协议模块通过 sw_app_initcall 自注册
 *
 *  各协议模块的 init 函数中调用以下函数完成注册：
 *    1. app_proto_acquire_buf()  — 获取环形缓冲区
 *    2. app_proto_register()     — 注册探测函数 + 缓冲区，自动分配掩码并返回
 *    3. app_proto_bind_channel() — 声明该协议走哪些通道
 *    4. osThreadNew()            — 创建协议处理任务
 * ================================================================ */

/**
 * @brief 注册协议探测函数和环形缓冲区，自动分配掩码
 * @param probe  帧探测函数指针
 * @param rb     环形缓冲区指针
 * @return       自动分配的协议掩码（2 的幂），0 = 槽位已满
 */
proto_mask_t app_proto_register(proto_probe_fn_t probe, ring_buffer_t *rb)
{
    if (rb == nullptr)
        return 0;

    /* 找第一个空闲位（64 槽位图；最低空闲位由 bit_ctz64 定位） */
    proto_mask_t free_bits = ~g_dispatch.registered_mask;
    if (free_bits == 0) return 0; /* 64 槽全满 */

    uint8_t idx       = bit_ctz64(free_bits);
    proto_mask_t mask = (proto_mask_t)((proto_mask_t)1U << idx);

    g_dispatch.proto_rb[idx]    = rb;
    g_dispatch.proto_probe[idx] = probe;
    g_dispatch.registered_mask |= mask;

    return mask;
}

/**
 * @brief 给协议注册工厂接口协议 ID
 * @param probe  协议探测函数（同一模块的所有 mask 共用同一个 probe）
 * @param id     协议 ID（0x01~0x1F，0 = 未映射）
 *
 * 工厂接口 0x0E 用 proto_id[] 生成协议适配列表；按 probe 匹配所有已注册槽位，
 * 因此多通道注册的模块只需在 init 末尾调用一次。
 */
void app_proto_set_id(proto_probe_fn_t probe, uint8_t id)
{
    if (probe == nullptr)
        return;
    for (uint8_t i = 0; i < PROTO_MAX_COUNT; i++) {
        proto_mask_t m = (proto_mask_t)((proto_mask_t)1U << i);
        if ((g_dispatch.registered_mask & m) && g_dispatch.proto_probe[i] == probe)
            g_dispatch.proto_id[i] = id;
    }
}

/**
 * @brief 设置协议的帧消息队列
 * @param mask   协议掩码
 * @param queue  队列句柄（osMessageQueueId_t，存储为 void *）
 *
 * 协议处理任务创建队列后调用，框架据此将完整帧推入对应队列。
 */
void app_proto_set_frame_queue(proto_mask_t mask, osMessageQueueId_t queue)
{
    uint8_t idx = proto_index(mask);
    if (idx >= PROTO_MAX_COUNT) return;
    g_dispatch.frame_queue[idx] = queue;
}

/**
 * @brief 绑定协议到通道（声明该协议监听哪些通道的数据）
 * @param mask   协议掩码
 * @param ch_id  通道标识（CH_ID_RS485 等）
 *
 * 内部为 OR 累积——多个协议可绑定同一通道，同一协议也可绑定多个通道。
 * ch_proto_map 初始全零，全部由协议模块通过此函数声明。
 *
 * ⚠ 调用时机契约（被 `app_boot.c` 的通道启动门控依赖）：
 * **必须在 `sw_app_initcall` 注册的 init 内调用**（即 `sw_board_init()` 阶段、
 * 早于 `app_boot.c` 的通道启动）——未绑定的通道不会启动。新增协议时保持此前提。
 */
void app_proto_bind_channel(proto_mask_t mask, channel_id_t ch_id)
{
    g_dispatch.ch_proto_map[ch_id] |= mask;
}

/**
 * @brief 查询某通道是否已有协议绑定（只读；越界返回 false）
 *
 * 供 app_boot.c 的通道启动编排使用：绑定关系全部由协议模块在 sw_board_init()
 * （sw_app_initcall）中声明，早于通道启动；未绑定的通道启动后无人消费数据，
 * 不启动可同时省下 netconn / DMA RX。
 */
bool app_dispatch_channel_has_proto(channel_id_t ch_id)
{
    if ((uint32_t)ch_id >= (uint32_t)CH_ID_MAX)
        return false;
    return g_dispatch.ch_proto_map[ch_id] != 0U;
}

/**
 * @brief 从缓冲区池获取环形缓冲区
 * @param id    rb_slot_t（RB_SLOT_RJ45 / RS485 / RS232）
 * @param size  期望容量（不得超过该槽实际 size；无体时返回 nullptr）
 * @return      环形缓冲区指针，失败返回 nullptr
 *
 * 判空顺序：id 越界 → buf_pool 缓存早返回 → provide==NULL/rb==NULL → size>rb->size → rb_init。
 */
ring_buffer_t *app_proto_acquire_buf(uint8_t id, uint16_t size)
{
    if (id >= RB_CNT_MAX)
        return nullptr;

    if (g_dispatch.buf_pool[id] != nullptr)
        return g_dispatch.buf_pool[id];

    rb_provide_fn_t provide = g_rb_provide[id];
    if (provide == nullptr)
        return nullptr;

    ring_buffer_t *rb = provide();
    if (rb == nullptr)
        return nullptr;

    if (size > rb->size)
        return nullptr;

    rb_init(rb, names[id]);
    g_dispatch.buf_pool[id] = rb;
    return rb;
}

/* ================================================================
 *  调度系统初始化 — sw_app_initcall(3)，同层按符号名字母序先于协议注册
 *
 *  创建 ch_queue → 创建 frame_dispatch_task → 返回。
 * ================================================================ */

void app_dispatch_init(void)
{
    g_dispatch.ch_queue = osMessageQueueNew(MAX_CHANNELS, sizeof(channel_t *), &s_ch_queue_attr);

    /* 帧分发任务：遍历 ring buffer，调用各协议的探测函数 */
    const osThreadAttr_t frame_dispatch_task_attr = {
        .name       = "frame_dispatch_task",
        .priority   = osPriorityNormal,
        PL_TASK_STATIC_ATTR(frame_dispatch, 256),
    };
    g_dispatch_task_handle = osThreadNew(frame_dispatch_task, nullptr, &frame_dispatch_task_attr);
}
sw_app_initcall(app_dispatch_init);

/* ================================================================
 *  frame_dispatch_task — 帧分发引擎（核心调度循环）
 *
 *  ch_queue 通知 → 按 ch_id 取协议掩码 → 逐协议 probe → READY/SKIP 消费整帧
 *  推入协议队列；无消费时按 WAIT/FAKE 语义等待或 skip 1 字节重同步。
 *  关键设计：一轮通知可连续解析多帧；共享 RB 的协议按指针去重；
 *  持锁跨整轮探测+读取（消除 TOCTOU 窗口）。
 * ================================================================ */

/**
 * @brief  环形缓冲区头部前缀指纹（WAIT 预算进度判据；调用者须已持 rb 锁）。
 *
 * 前 min(4, avail) 字节 + 参与字节数打包为 32 位指纹。判据意义：avail 增长
 *（数据变多）但头部不变时指纹不变——这正是区分「正常攒帧」与「残帧卡头」的关键。
 * @param  rb 环形缓冲区（持锁调用）；@param  avail 当前可读字节数。
 * @return 头部前缀指纹（avail==0 → 0）。
 */
static uint32_t _rb_head_fp(const ring_buffer_t *rb, uint16_t avail)
{
    uint8_t head[4];
    const uint16_t n = (avail < (uint16_t)sizeof(head)) ? avail : (uint16_t)sizeof(head);
    if (n == 0U)
        return 0U;
    rb_peek(rb, 0U, head, n, nullptr);

    uint32_t fp = (uint32_t)n;
    for (uint16_t i = 0U; i < n; i++)
        fp = (fp << 8) | head[i];
    return fp;
}

/**
 * @brief  环形缓冲区 → 缓冲池槽号（`RB_SLOT_*`；WAIT 预算分槽用；调用者持 rb 锁）。
 * @note   槽表由 `app_proto_acquire_buf` 填充，而本函数只在 `g_dispatch.proto_rb[]`
 *         中的 RB 上调用 → 必命中；未命中兜底归槽 0（不越界，理论不可达）。
 */
static uint8_t _rb_slot_of(const ring_buffer_t *rb)
{
    for (uint8_t s = 0U; s < RB_CNT_MAX; s++)
        if (g_dispatch.buf_pool[s] == rb)
            return s;
    return 0U;
}

/**
 * @brief  WAIT 头阻塞预算检查（通知唤醒与空闲超时两条路径共用同一判据）。
 *
 * 判据 = 头部前缀指纹：指纹不变（头部无前进）且距预算起点超过
 * FRAME_WAIT_BUDGET_MS → 判「残帧卡头」，强制 skip 1 字节重同步；
 * 首次等待 / 头部已前进 → 重置本 RB 的预算起点。
 *
 * @param slot   RB 槽号（`RB_SLOT_*`，预算状态按槽独立）。
 * @param rb     环形缓冲区（**调用者须已持 rb 锁**；nullptr / 空缓冲直接返回 0）。
 * @param avail  当前可读字节数（调用者已取，避免重复 rb_avail）。
 * @return 强制重同步消费的字节数（0 = 未触发；1 = 已 skip 1 字节）。
 */
static uint16_t _wait_budget_poll(uint8_t slot, ring_buffer_t *rb, uint16_t avail)
{
    if (rb == nullptr || avail == 0U || slot >= RB_CNT_MAX)
        return 0U;

    const uint32_t now = osKernelGetTickCount();
    const uint32_t fp  = _rb_head_fp(rb, avail);
    if (!s_wait_active[slot] || fp != s_wait_head_fp[slot]) {
        /* 首次等待 / 头部已前进 → 重置本 RB 的预算起点 */
        s_wait_active[slot]  = true;
        s_wait_tick[slot]    = now;
        s_wait_head_fp[slot] = fp;
        return 0U;
    }
    if ((now - s_wait_tick[slot]) > pdMS_TO_TICKS(FRAME_WAIT_BUDGET_MS)) {
        /* 预算到期：头部前缀在预算时间内无任何前进 → 判残帧卡头，强制重同步 */
        s_wait_active[slot] = false;
        return rb_skip(rb, 1, nullptr);
    }
    return 0U;
}

/**
 * @brief  空闲超时的残帧清理：对在册 RB 兑现 WAIT 预算（仅无通知时调用）。
 *
 * osMessageQueueGet 空闲超时（DISPATCH_IDLE_POLL_MS）时执行；有通知的正常路径
 * 不经过此处，正常分块攒帧行为不变。判据与通知路径完全同源（_wait_budget_poll）：
 * 头部前缀在 FRAME_WAIT_BUDGET_MS 内无前进才 skip 1 字节，正常帧不受影响；
 * 卡头残帧因此不必等下一次总线活动（如周期心跳字节）就能被破坏/丢弃。
 */
static void _dispatch_idle_reap(void)
{
    for (uint8_t s = 0U; s < RB_CNT_MAX; s++) {
        ring_buffer_t *rb = g_dispatch.buf_pool[s];
        if (rb == nullptr)
            continue;
        rb_lock(rb);
        (void)_wait_budget_poll(s, rb, rb_avail(rb, nullptr));
        rb_unlock(rb);
    }
}

void frame_dispatch_task(void *argument)
{
    (void)argument;
    channel_t *ch; /**< 来源通道指针（从 ch_queue 取出） */
    frame_msg_t *msg   = (frame_msg_t *)_msg_dispatch_buf;
    uint32_t frame_len = 0; /**< 探测到的完整帧长度 */
    uint8_t aux        = 0; /**< 辅助信息（如命令码） */

    for (;;) {
        /* 阻塞等待通道通知（任一通道收到数据时唤醒）；空闲超时 → 兑现 WAIT 预算
         *（超时分支只在无通知时执行，有通知的正常路径不受影响）。 */
        if (osMessageQueueGet(g_dispatch.ch_queue, &ch, NULL,
                              pdMS_TO_TICKS(DISPATCH_IDLE_POLL_MS)) != osOK) {
            _dispatch_idle_reap();
            continue;
        }

        /* 通道回验：通知携带的指针必须仍注册在案，否则丢弃该通知。
         * 防御连接任务退出后栈上通道实例悬垂（配合通道静态化根治）：
         * 已注销（get 返回 NULL 或其它实例）的脏通知不进调度，
         * 也避免用野 ch_id 越界索引 ch_proto_map。 */
        if (ch == nullptr || app_channel_get(ch->ch_id) != ch)
            continue;

        /* 根据通道 ID 查表获得该通道承载的协议掩码 */
        proto_mask_t proto = g_dispatch.ch_proto_map[ch->ch_id];

        /* ---- 无协议承载：数据到达但没有任何协议注册并绑定到该通道
         * （ch_proto_map=0：构建期把协议目录排除掉 / 新通道漏 bind / 绑定失败）。
         * 这种情况下无法探测任何帧，字节留在 RB 里被丢弃 → 直接跳过整轮探测。 */
        if (proto == 0U) {
            continue;
        }

        /* 外循环：遍历已注册协议位（64 位位图） */
        proto_mask_t outer_iter = g_dispatch.registered_mask;
        while (outer_iter) {
            uint8_t i = bit_ctz64(outer_iter);
            outer_iter &= outer_iter - 1;
            proto_mask_t mask = ((proto_mask_t)1U << i);
            ring_buffer_t *rb = g_dispatch.proto_rb[i];

            /* 跳过：通道不承载此协议 / 空缓冲区 */
            if ((proto & mask) == 0) continue;
            if (rb == nullptr) continue;

            /* 跳过已处理过的缓冲区（仅限同一通道上的协议） */
            bool dup = false;
            for (uint8_t k = 0; k < i; k++)
                if ((proto & ((proto_mask_t)1U << k)) && g_dispatch.proto_rb[k] == rb) {
                    dup = true;
                    break;
                }
            if (dup) continue;

            /* 持锁跨「探测 + 读取」单帧，消除 TOCTOU；帧投递在锁外
             * （见本轮循环末尾），锁内不做任何可能阻塞的队列操作。 */
            rb_lock(rb);
            uint16_t avail = rb_avail(rb, nullptr);

            /* 内循环：从同一缓冲区中连续提取多帧。
             * 防御性迭代上限：单轮通知最多解析 64 帧，超出则强制丢 1 字节
             * 重同步后退出，杜绝任何异常路径（如 SKIP 0 字节）死循环。 */
            uint8_t inner_guard = 0;
            while (avail > 0) {
                if (++inner_guard > 64U) {
                    avail -= rb_skip(rb, 1, nullptr);
                    break;
                }

                bool any_wait    = false; /* 有协议：帧头可能匹配但数据不足 */
                bool any_fake    = false; /* 有协议：明确不是我的帧 */
                bool any_overrun = false; /* 有协议：frame_len 越界不可信 */
                bool any_parsed  = false; /* 有协议：READY 读走或 SKIP 跳过 */
                osMessageQueueId_t ready_q = NULL; /* 已读出的完整帧待投递目标队列 */

                /* 按协议优先级顺序探测已注册协议 */
                proto_mask_t inner_iter = g_dispatch.registered_mask;
                while (inner_iter) {
                    uint8_t j = bit_ctz64(inner_iter);
                    inner_iter &= inner_iter - 1;
                    proto_mask_t inner_mask = ((proto_mask_t)1U << j);

                    if ((proto & inner_mask) == 0) continue;
                    if (g_dispatch.proto_rb[j] != rb) continue;
                    if (g_dispatch.proto_probe[j] == nullptr) continue;

                    /* 调用探测函数（调用者持锁，探测内部传 nullptr 跳过锁） */
                    proto_probe_sta_t state = g_dispatch.proto_probe[j](ch, rb, &frame_len, &aux);

                    if (state == PROTO_PROBE_READY) {
                        /* 越界钳制：frame_len > 静态缓冲上限（1044B）时不可信，
                         * 不消费该帧；本轮不置 any_parsed，交给外层决策按
                         * 重同步 skip 1 字节处理，防止 rb_read 写穿缓冲。 */
                        if (frame_len > FRAME_DATA_MAX_LEN) {
                            any_overrun = true;
                            break;
                        }

                        /* 帧头已匹配但数据未到齐：置 any_wait 等新字节，
                         * 不再置 any_parsed —— 旧代码此处置位而 avail 不变，
                         * 内层 while 空转活锁。 */
                        if (avail < frame_len) {
                            any_wait = true;
                            break;
                        }

                        /* 完整帧就绪：从缓冲区读出 → 推入协议处理队列。
                         * 帧归属按字节级来源标记（rb_head_owner）判定，而不是通知通道：
                         * 多逻辑通道共享同一 RB 时，通知携带的 ch 可能对应别的通道的字节，
                         * 曾导致 TCP 下发的 1BH 应答从 UDP 出口发出（N-B2-1）。 */
                        uint8_t    src_id = rb_head_owner(rb, nullptr);
                        channel_t *src_ch = app_channel_get((channel_id_t)src_id);

                        uint16_t actual = rb_read(rb, msg->data, frame_len, nullptr);
                        avail           = rb_avail(rb, nullptr);

                        if (actual == frame_len) {
                            msg->data_len = frame_len;
                            msg->ch       = (src_ch != nullptr) ? src_ch : ch;
                            /* 帧已完整拷贝进 msg（rb_read 在上方）；投递动作
                             * 留到出 RB 锁之后执行（见本轮循环末尾）。队列满
                             * 时允许阻塞最多 10ms 背压，但绝不能持 RB 锁阻塞
                             * ——否则该 RB 对应通道任务的 app_channel_dispatch
                             * 会被卡住，断线/重连窗口内形成长尾。 */
                            ready_q = g_dispatch.frame_queue[j];
                        } else {
                            /* 异常：读出字节数不匹配，丢弃已读部分 */
                            rb_skip(rb, actual, nullptr);
                            avail = rb_avail(rb, nullptr);
                        }
                        any_parsed = true;
                        break; /* 成功解析一帧，回到 while 继续下一帧 */

                    } else if (state == PROTO_PROBE_SKIP) {
                        /* 帧结构合法但不属于本设备，跳过整帧。
                         * frame_len 越界同样不可信 → 交外层重同步处理。 */
                        if (frame_len > FRAME_DATA_MAX_LEN) {
                            any_overrun = true;
                            break;
                        }
                        /* 数据未到齐 → 置 any_wait 等新字节（防空转） */
                        if (avail < frame_len) {
                            any_wait = true;
                            break;
                        }
                        avail -= rb_skip(rb, frame_len, nullptr);
                        any_parsed = true;
                        break; /* SKIP 与 READY 一样终止本轮链路 */

                    } else if (state == PROTO_PROBE_WAIT) {
                        /* 数据不足，协议等待更多字节 —— 继续探测下一个协议 */
                        any_wait = true;

                    } else if (state == PROTO_PROBE_FAKE) {
                        /* 明确不是本协议 —— 继续探测下一个协议 */
                        any_fake = true;
                    }
                }

                /* 本 RB 的 WAIT 预算槽号（按 RB 独立计时，见文件头预算状态注释） */
                const uint8_t wait_slot = _rb_slot_of(rb);

                /* 无协议成功解析时的决策：
                 *   any_wait    → 禁 skip，等更多字节（带 FRAME_WAIT_BUDGET_MS 防挂死）
                 *   any_overrun / any_fake → skip 1 字节重同步
                 *   其它        → 空缓冲区异常保护（防死循环） */
                if (!any_parsed) {
                    if (any_wait) {
                        /* 帧头已匹配、数据未到齐 → 等更多字节；带时间预算防
                         * 「残帧卡头后永不到齐」的挂死（预算语义/取值依据见
                         * 文件头 FRAME_WAIT_BUDGET_MS 注释，判据实现见
                         * _wait_budget_poll——与空闲超时路径同源）。 */
                        avail -= _wait_budget_poll(wait_slot, rb, avail);
                        break; /* 等待更多数据到达 */
                    } else if (any_fake || any_overrun) {
                        s_wait_active[wait_slot] = false; /* 有字节被消费，重置预算 */
                        /* 垃圾洪泛加速重同步：所有协议都判
                         * FAKE 时逐字节 skip（1B/轮）会把 CPU 打满——风暴实测
                         * 2000 帧/s × 512B 垃圾 ≈ 百万次探测/秒，饿死 tcpip
                         * （ping/TCP 全超时）。各协议帧头首字节均为 0xFF，
                         * 直接跳到下一个 0xFF 安全且快得多。 */
                        /* 逐字节 peek（无栈缓冲）：通道任务栈仅 1KB，
                         * 64B 局部数组有溢出风险（HardFault→IWDG 复位）。 */
                        uint16_t pn = (avail > 64U) ? 64U : (uint16_t)avail;
                        uint16_t k  = 0U;
                        while (k < pn) {
                            uint8_t b = 0U;
                            if (!rb_peekc(rb, k, &b, nullptr)) {
                                break;
                            }
                            if (b == 0xFFU) {
                                break;
                            }
                            k++;
                        }
                        avail -= rb_skip(rb, (k > 0U) ? k : 1U, nullptr);
                    } else {
                        break; /* 无协议绑定或探测函数全空，防死循环 */
                    }
                } else {
                    s_wait_active[wait_slot] = false; /* 有帧被消费，重置预算 */
                }

                /* 完整帧投递移到 RB 锁外：msg 已由上方 rb_read 拷贝完整帧，
                 * put 在锁内阻塞（≤10ms 背压）会卡住同一 RB 的通道写入。
                 * 投递完成后重新取锁并刷新 avail，继续处理本 RB 的下一帧。 */
                if (ready_q != NULL) {
                    rb_unlock(rb);
                    if (osMessageQueuePut(ready_q, msg, 0, pdMS_TO_TICKS(10)) != osOK)
                        g_dispatch_drop_count++;
                    rb_lock(rb);
                    avail = rb_avail(rb, nullptr);
                }
            }
            rb_unlock(rb);
        }
    }
}

/* ================================================================
 *  channel_send — 通道发送（OCP：虚表分派）
 *
 *  协议处理任务调用此函数回复数据，通过 ch_ops 虚表分派到
 *  具体通道的 send 实现。新增通道类型无需修改此函数。
 *
 *  安全守卫: ch->ops == nullptr 表示通道已销毁，拒绝发送（返回 -1）。
 *            TCP/UDP 连接任务退出前会置 ops = nullptr。
 *  通道回验: ch 必须仍注册在案（app_channel_get 返回同一指针），
 *            防御连接任务退出后栈上通道实例悬垂（配合通道静态化根治）；
 *            ch_id 越界时 app_channel_get 返回 NULL 即不通过。
 * ================================================================ */

int32_t channel_send(channel_t *ch, uint8_t *data, uint16_t len)
{
    if (ch == nullptr)
        return -1;
    /* ops 只读一次到本地：teardown 在另一线程把 ch->ops 置 NULL，重复
     * 解引用 ch->ops 存在「检查通过后被置空」的窗口。ops 指向静态只读
     * 虚表（tcp_ch_ops / udp_ch_ops 等），捕获非空后调用是安全的；
     * 连接对象（conn）的失效窗口由各 send 实现内部（tx 锁内判空）兜底。 */
    const ch_ops_t *ops = ch->ops;
    if (ops == nullptr || ops->send == nullptr)
        return -1;
    if (app_channel_get(ch->ch_id) != ch)
        return -1;
    return ops->send(ch, data, len);
}

/* ================================================================
 *  app_channel_dispatch — 通道接收分发
 *
 *  所有通道任务的接收路径统一入口：
 *    1. 根据 ch->ch_id 查 ch_proto_map 获得协议掩码
 *    2. 遍历所有协议，将数据写入对应的 ring buffer
 *    3. 共享同一 RB 的多个协议通过 seen[] 指针去重，避免重复写入
 *    4. 向 ch_queue 发送通道指针通知帧分发任务
 *
 *  注意：通道任务不要直接操作 ring buffer 或 mutex。
 * ================================================================ */

void app_channel_dispatch(const channel_t *ch, const uint8_t *data, uint16_t len)
{
    /* 防御性断言：调度系统必须已初始化（同层字母序 app_dispatch_init 先于协议） */
    if (g_dispatch.ch_queue == nullptr) return;

    /* 根据通道 ID 查表获得协议掩码 */
    proto_mask_t proto = g_dispatch.ch_proto_map[ch->ch_id];

    /* 已写入的 RB 去重表：表长取缓冲池槽数（本函数写入的 RB 全部来自
     * `app_proto_acquire_buf`，池内最多 RB_CNT_MAX 个不同指针，故该长度必然够用）。
     * **不要**按 PROTO_MAX_COUNT 开表——调用方是 1KB 栈的通道任务，64 指针会把本函数
     * 栈帧从 ~140B 抬到 ~268B。 */
    ring_buffer_t *seen[RB_CNT_MAX] = {nullptr};
    uint8_t seen_cnt = 0;

    /* 遍历已注册协议位（64 位位图），将数据写入匹配的环形缓冲区 */
    proto_mask_t write_iter = g_dispatch.registered_mask;
    while (write_iter) {
        uint8_t i = bit_ctz64(write_iter);
        write_iter &= write_iter - 1;
        proto_mask_t mask = ((proto_mask_t)1U << i);
        if ((proto & mask) == 0) continue;

        ring_buffer_t *rb = g_dispatch.proto_rb[i];
        if (rb == nullptr) continue;

        /* RB 指针去重：多个协议共享同一缓冲区时只写一次 */
        bool dup = false;
        for (uint8_t k = 0; k < seen_cnt; k++)
            if (seen[k] == rb) {
                dup = true;
                break;
            }
        if (dup) continue;

        rb_write_from(rb, data, len, rb->mutex, ch->ch_id);
        if (seen_cnt < RB_CNT_MAX)
            seen[seen_cnt++] = rb; /* 上界防御：理论不可达（池内不同 RB 数 ≤ 槽数） */
    }

    // 关闭工厂模式
    app_factory_mode_interrupt();

    /* 通知帧分发任务：传入通道指针的地址（不是通道结构体的地址）
     * 队列每项大小为 sizeof(channel_t *)，拷贝的是指针值本身。
     * 帧分发任务通过 osMessageQueueGet(&ch, ...) 读出指针。
     *
     * 队列满时先重试（DISPATCH_NOTIFY_RETRY_MS）再放弃：通知被静默丢弃时数据
     * 虽已在 RB 里，但没有事件唤醒 frame_dispatch_task，要等下一条通知到达才被顺带处理
     *（表现为「发了命令无反应，重发一次才解析」）。重试窗口不持任何锁，无死锁路径。 */
    if (osMessageQueuePut(g_dispatch.ch_queue, &ch, 0, 0) != osOK) {
        (void)osMessageQueuePut(g_dispatch.ch_queue, &ch, 0, pdMS_TO_TICKS(DISPATCH_NOTIFY_RETRY_MS));
    }
}

/* ================================================================
 *  通道注册表 — 通道 init/deinit 时维护，Application 层按 ID 查询
 *
 *  app_channel_register(ch_id, ch)：通道 init 时注册，deinit 时传 nullptr 清空
 *  app_channel_get(ch_id)：返回已注册的 channel_t *（可能为 nullptr）
 *
 *  Device 层调用 register（通知模式，与 app_channel_dispatch 一致），
 *  Application 层调用 get（查询抽象指针，不触碰 Device 层全局变量）。
 * ================================================================ */

/* 通道注册代次：每次 register（含 deinit 传 nullptr 清空）都递增。
 * 会话锚点靠它识别「同一静态实例被复用重连」——实例地址不变，代次必变。 */
static uint32_t s_link_gen[CH_ID_MAX];

void app_channel_register(channel_id_t ch_id, channel_t *ch)
{
    if (ch_id < CH_ID_MAX) {
        g_dispatch.channels[ch_id] = ch;
        s_link_gen[ch_id]++;
    }
}

channel_t *app_channel_get(channel_id_t ch_id)
{
    if (ch_id < CH_ID_MAX)
        return g_dispatch.channels[ch_id];
    return nullptr;
}

uint32_t app_channel_link_gen(channel_id_t ch_id)
{
    if (ch_id < CH_ID_MAX)
        return s_link_gen[ch_id];
    return 0;
}
