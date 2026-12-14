/**
 * @file    app_dispatch.h
 * @brief   多协议多通道调度框架（Application 层核心）
 *
 * channel_t 使用虚表模式（ch_ops_t）实现 OCP：新增通道类型无需修改此文件。
 * 通道-协议映射由协议模块通过 app_proto_bind_channel 声明。
 * 协议模块通过 sw_app_initcall 自注册，框架零改动。
 *
 * RB：一物理通道一环缓（RJ45 / RS485 / RS232）；体由协议 TU 以 RB_PROVIDE_WEAK
 * 编译期提供，未编入则槽为 NULL。RS232_1（USART6）旁路语音 TX，禁止 bind。
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "cmsis_os2.h"
#include "ring_buffer.h"
#include "container_of.h"

/* ---- 常量 ---- */
#define MAX_CHANNELS       (32U)
#define FRAME_DATA_MAX_LEN (1044U)
/** 协议注册槽位数（位宽 = proto_mask_t 的 64 位）：
 *  `PROTO=ALL` 口径下 IAP/LDI/CQ/9 个地区协议的独立 mask 已用满 32 槽，
 *  新增协议会静默注册失败（`app_proto_register` 返回 0），故扩至 64；
 *  只加宽不改调度逻辑，槽位分配仍按「最低空闲位」递增（见 doc/19 §2.1）。 */
#define PROTO_MAX_COUNT    (64U)

/* ---- 物理通道 RB 槽（与 CH_ID 解耦；网口逻辑通道共享 RJ45 槽）---- */
typedef enum {
    RB_SLOT_RJ45  = 0, /**< ETH：IAP/TCP/UDP/MQTT/地区协议共享 */
    RB_SLOT_RS485 = 1, /**< USART1：地区协议链式 */
    RB_SLOT_RS232 = 2, /**< USART3：地区协议链式 */
    RB_SLOT_COUNT = 3,
} rb_slot_t;

#define RB_CNT_MAX ((uint8_t)RB_SLOT_COUNT)

#define RB_SIZE_RJ45  (1536U) /* ≥ IAP 最大帧 1044 + 余量；原 2304 瘦身 */
#define RB_SIZE_RS485 (768U)  /* 原 512 +256，覆盖 RLS 满屏位图 ≤530 */
#define RB_SIZE_RS232 (768U)  /* 与 RS485 对齐；青海最大帧 259 */

/* 协议 TU 的 RB_PROVIDE_WEAK 入口名（与 app_dispatch.c 一致） */
#define RB_PROVIDE_RJ45  rb_provide_rj45
#define RB_PROVIDE_RS485 rb_provide_rs485
#define RB_PROVIDE_RS232 rb_provide_rs232

/* ---- 通道标识 ---- */
typedef enum {
    CH_ID_RS485      = 0,
    CH_ID_RS232      = 1,
    CH_ID_TCP_SERVER = 2,
    CH_ID_TCP_CLIENT = 3,
    CH_ID_UDP        = 4,
    CH_ID_MQTT       = 5,
    CH_ID_RS232_1    = 6, /**< [仅语音 TX] USART6 — 禁止任何协议 bind_channel */
    CH_ID_UDP_CQ     = 7, /**< CQ 业务口 UDP（PROTO_CHONGQING 读 Sector1 net_cfg.udp_port 默认 20103；dev 构建固定 20103） */
    CH_ID_UDP_GZOL   = 8, /**< 贵州治超业务口 UDP（读 Sector1 net_cfg.port，与 TCP 业务口同号不同协议栈；
                               GZ_OL `0x40` 改端口即改此口；空/0 回退 9528，见 app_udp.c） */
    CH_ID_MAX        = 9,
} channel_id_t;

/* ---- 通道连接状态 ---- */
typedef enum {
    CH_STATE_DOWN = 0,
    CH_STATE_UP   = 1,
} ch_state_t;

/* ---- 帧探测结果 ---- */
typedef enum {
    PROTO_PROBE_READY,
    PROTO_PROBE_WAIT,
    PROTO_PROBE_FAKE,
    PROTO_PROBE_SKIP,
} proto_probe_sta_t;

/** 协议位掩码：每位 = 一个协议注册槽（2 的幂），0 = 无协议 */
typedef uint64_t proto_mask_t;

/* ---- 通道抽象（OCP 虚表） ---- */

typedef struct channel channel_t;

typedef struct ch_ops {
    int32_t (*send)(channel_t *ch, const uint8_t *data, uint16_t len);
} ch_ops_t;

typedef struct channel {
    uint8_t ch_id;
    uint8_t state; /* ch_state_t */
    const ch_ops_t *ops;
} channel_t;

/* ---- 调度框架类型 ---- */

typedef proto_probe_sta_t (*proto_probe_fn_t)(const channel_t *ch, const ring_buffer_t *rb, uint32_t *total_len, uint8_t *aux);

typedef struct {
    channel_t *ch;
    uint16_t data_len;
    uint8_t data[]; /* 柔性数组, sizeof(frame_msg_t)=8 */
} frame_msg_t;

typedef struct {
    void (*init)(void);
} proto_module_entry_t;

typedef struct {
    proto_mask_t registered_mask;
    ring_buffer_t *proto_rb[PROTO_MAX_COUNT];
    proto_probe_fn_t proto_probe[PROTO_MAX_COUNT];
    uint8_t proto_id[PROTO_MAX_COUNT]; /* 工厂接口协议 ID（0 = 未映射） */
    osMessageQueueId_t frame_queue[PROTO_MAX_COUNT];
    ring_buffer_t *buf_pool[RB_CNT_MAX];
    osMessageQueueId_t ch_queue;
    proto_mask_t ch_proto_map[CH_ID_MAX];
    channel_t *channels[CH_ID_MAX];
} dispatch_ctx_t;

extern dispatch_ctx_t g_dispatch;
extern osThreadId_t g_dispatch_task_handle;
/** 分发丢帧计数：帧已从 RB 读出，但推入协议队列在 10ms 背压窗口内仍失败
 *  （协议处理任务卡死/队列长期满）。供调试器读取定位，不做打印。 */
extern volatile uint32_t g_dispatch_drop_count;

/* ---- 调度 API ---- */
uint8_t proto_index(proto_mask_t mask);
proto_mask_t app_proto_register(proto_probe_fn_t probe, ring_buffer_t *rb);

/**
 * @brief 给协议注册工厂接口协议 ID（0x01~0x1F）
 *
 * 按 probe 函数匹配所有已注册槽位；同一模块多通道注册只调用一次即可。
 * 工厂接口 0x0E 依此生成协议适配列表；ID 定义见协议文档 §6.2。
 */
void app_proto_set_id(proto_probe_fn_t probe, uint8_t id);

void app_proto_set_frame_queue(proto_mask_t mask, osMessageQueueId_t queue);
void app_proto_bind_channel(proto_mask_t mask, channel_id_t ch_id);
ring_buffer_t *app_proto_acquire_buf(uint8_t id, uint16_t size);
void frame_dispatch_task(void *argument);

/**
 * @brief 查询某通道是否已有协议绑定（只读）
 *
 * 协议绑定全部发生在 `sw_board_init()` 的 sw_app_initcall 阶段（协议模块 init），
 * 早于 app_boot.c 的通道启动调用点。未绑定的通道启动后收到的数据无人消费
 * （app_channel_dispatch → ch_proto_map==0 时静默丢弃），启动编排据此跳过。
 *
 * @param  ch_id 通道标识；越界返回 false
 * @return true = 该通道至少有一个协议绑定；false = 无绑定或 ch_id 非法
 */
bool app_dispatch_channel_has_proto(channel_id_t ch_id);

void app_channel_dispatch(const channel_t *ch, const uint8_t *data, uint16_t len);
void app_channel_register(channel_id_t ch_id, channel_t *ch);
channel_t *app_channel_get(channel_id_t ch_id);
/** @brief 通道注册代次：每次 register（含 deinit 传 nullptr 清空）递增，
 *  用于会话锚点识别「同一静态实例被复用重连」（实例地址不变、代次已变） */
uint32_t app_channel_link_gen(channel_id_t ch_id);

/**
 * @brief  经通道发送数据（协议应答出口）。
 * @param  ch    来源通道（必须仍注册在案）。
 * @param  data  发送缓冲。
 * @param  len   字节数。
 * @return 实际发送字节数；<0 失败（通道不可用 / 缓冲非法）。
 *
 * @warning **缓冲必须 ETH DMA 可达，且必须持久到发送完成**。
 *          网口通道是零拷贝（`udp_ch_send` → `netbuf_ref` 只登记指针，
 *          `pl_eth` 直接把 `payload` 地址写进 DMA 描述符）。因此：
 *          - 禁止传函数栈数组（协议任务栈在 CCMRAM，ETH DMA 不可访问，
 *            会触发 FBES 致命总线错误把网口打死，青海事故同款）；
 *          - 用静态数组 / 协议上下文里的持久缓冲（`g_ldi.tx_buf`、
 *            `pIAP_ReTmp` 等现状即如此）。
 *          `app_udp.c` 的 `udp_payload_dma_reachable()` 会在入口拦下 CCM 缓冲
 *          并累加 `g_udp_ccm_reject_cnt`，但那只兜底、不能替代正确写法。
 *          串口通道不受此限（`pl_uart` 同步拷贝进 DMA 缓冲）。
 */
int32_t channel_send(channel_t *ch, uint8_t *data, uint16_t len);
void app_dispatch_init(void);
