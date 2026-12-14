/**
 * @file    app_iap_cmd.c
 * @brief   IAP 协议命令处理（8 条命令：测试、IP、固件、升级、恢复、重启）
 */

#include "app_iap_cmd.h"

#include <string.h>

#include "app_boot.h"
#include "app_dispatch.h"
#include "app_light_sensor.h"
#include "app_render.h"
#include "app_tcp_server.h"
#include "app_uart_baud.h"
#include "app_udp.h"
#include "app_board_net_cfg.h"
#include "dev_display.h"
#include "dev_key.h"
#include "pl_crc.h"
#include "pl_iwdg.h"
#include "pl_net.h"
#include "pl_rtc.h"
#include "pl_sys.h"

#define U8_LEN(x)  ((x) * sizeof(uint32_t))
#define U32_LEN(y) ((y) / sizeof(uint32_t))

/* 工厂接口版本 / 能力（与协议文档 §5.10 一致） */
#define FACTORY_PROTO_VERSION (0x00010000U)
#define FACTORY_MAX_PAYLOAD   (256U)
#define FACTORY_PROTO_ID_MAX  (32U)

/* 编译期可选镜像模块标记：各 bridge .c 提供 strong 1，未编入时用本 weak 0 */
__attribute__((weak)) const volatile uint8_t app_ldi_etc_bridge_present = 0U;
__attribute__((weak)) const volatile uint8_t app_ldi_mtc_bridge_present = 0U;
__attribute__((weak)) const volatile uint8_t app_ldi_ol_bridge_present = 0U;

static void cmd_Test_00(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_ReportIp_01(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_ForceModifyIP_02(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_ReportFirmwareStatus_03(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_PrepareUpgrade_04(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_SendUpgradePackage_05(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_EnterRecoveryMode_06(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_Restart_07(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryVersion_08(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryUptime_09(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryLight_0A(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryDisplay_0B(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryHardware_0C(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryNetwork_0D(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryProtocols_0E(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryUpgrade_0F(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryLightSet_10(channel_t *ch, iap_frame_t *IAP_Data);
static void cmd_FactoryCapability_11(channel_t *ch, iap_frame_t *IAP_Data);

/* ================================================================
 *  命令表（按 cmd 编号索引）
 * ================================================================ */
const iap_cmd_handler_fn_t g_iap_cmd_table[IAP_CMD_COUNT] = {
    cmd_Test_00,
    cmd_ReportIp_01,
    cmd_ForceModifyIP_02,
    cmd_ReportFirmwareStatus_03,
    cmd_PrepareUpgrade_04,
    cmd_SendUpgradePackage_05,
    cmd_EnterRecoveryMode_06,
    cmd_Restart_07,
    cmd_FactoryVersion_08,
    cmd_FactoryUptime_09,
    cmd_FactoryLight_0A,
    cmd_FactoryDisplay_0B,
    cmd_FactoryHardware_0C,
    cmd_FactoryNetwork_0D,
    cmd_FactoryProtocols_0E,
    cmd_FactoryUpgrade_0F,
    cmd_FactoryLightSet_10,
    cmd_FactoryCapability_11,
};

/* 与 app_iap_cmd.h 的 IAP_CMD_COUNT 保持同步，防增删命令时查表越界 */

/** @brief 构造 IAP 响应帧并发送 */
/* ================================================================
 *  命令实现
 * ================================================================ */
static void cmd_SendReData(channel_t *ch, uint32_t ReSeq, uint32_t ReCmd, uint32_t ReLen, uint32_t *ReData)
{
    static uint32_t ReBuff[FRAME_MAX_LEN] = {0};

    iap_frame_t *pIAP_ReTmp = (iap_frame_t *)&(ReBuff);
    pIAP_ReTmp->head        = 0x5A5A5A5A;
    pIAP_ReTmp->seq         = ReSeq;
    pIAP_ReTmp->cmd         = ReCmd;
    pIAP_ReTmp->len         = ReLen;

    if (ReLen != 0)
        memcpy(pIAP_ReTmp->data_crc, ReData, U8_LEN(ReLen));

    pIAP_ReTmp->data_crc[ReLen] = pl_crc32_calc(pl_crc_get_handle(), (uint8_t *)pIAP_ReTmp, sizeof(iap_frame_t) + U8_LEN(ReLen));

    /* cmd01/cmd02 reply via broadcast */
    if (ReCmd == rtn_cmd01 || ReCmd == rtn_cmd02) {
        udp_channel_t *udp = container_of(ch, udp_channel_t, me);
        memset(udp->src_ip, 0xFF, 4); /* 255.255.255.255 广播 */
    }

    channel_send(ch, (uint8_t *)pIAP_ReTmp, sizeof(iap_frame_t) + U8_LEN(ReLen) + sizeof(uint32_t));
}

/** @brief 未实现工厂命令的状态应答（len=1，首 word 状态码） */
void iap_send_status(channel_t *ch, iap_frame_t *frame, uint32_t rsp_cmd, uint32_t status)
{
    cmd_SendReData(ch, frame->seq, rsp_cmd, 1, &status);
}

/* ---- Command handlers (0x00 ~ 0x07) ---- */

/** @brief 0x00: Test (no-op) */
static void cmd_Test_00(channel_t *ch, iap_frame_t *IAP_Data)
{
    (void)ch;
    (void)IAP_Data;
}

/** @brief 0x01: Report current IP config */
static void cmd_ReportIp_01(channel_t *ch, iap_frame_t *IAP_Data)
{
    app_board_sys_info_t config_info;
    app_board_net_cfg_read(&config_info);

    uint32_t ReData[4] = {0};
    ReData[0]          = config_info.net_cfg.ip[0] << 24 | config_info.net_cfg.ip[1] << 16 | config_info.net_cfg.ip[2] << 8 | config_info.net_cfg.ip[3];
    ReData[1]          = config_info.net_cfg.mask[0] << 24 | config_info.net_cfg.mask[1] << 16 | config_info.net_cfg.mask[2] << 8 | config_info.net_cfg.mask[3];
    ReData[2]          = config_info.net_cfg.gw[0] << 24 | config_info.net_cfg.gw[1] << 16 | config_info.net_cfg.gw[2] << 8 | config_info.net_cfg.gw[3];
    ReData[3]          = config_info.net_cfg.port;

    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd01, U32_LEN(sizeof(ReData)), ReData);
}

/**
 * @brief 4B02 载荷合法性：ip 为 A/B/C 类单播且主机位非全 0/全 1，mask 非 0 且连续，
 *        port 在 1~65535；gw 不校验（允许 0 表示无网关）。
 */
static bool cmd02_net_cfg_ok(uint32_t ip, uint32_t mask, uint32_t port)
{
    uint32_t inv = ~mask;
    uint8_t a    = (uint8_t)(ip >> 24);

    if (mask == 0U || (inv & (inv + 1U)) != 0U)
        return false; /* 掩码为 0 或不连续 */
    if (a == 0U || a == 127U || a >= 224U)
        return false; /* 0.x / 回环 / 组播 / 保留 */
    if (inv > 1U && ((ip & inv) == 0U || (ip & inv) == inv))
        return false; /* 网络号或广播地址（/31、/32 不判） */
    if (port == 0U || port > 0xFFFFU || port == 10011U)
        return false; /* 10011 = LDI/IAP 发现口，禁止写入业务口 */
    return true;
}

/** @brief 0x02: Force modify IP and write to Flash */
static void cmd_ForceModifyIP_02(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t TmpData[4] = {0};

    /* len 必须恰为 4 word（ip/mask/gw/port）：len 不足时 data_crc[] 前几个 word 是帧 CRC
     * 与缓冲残留，曾被当作 IP 写进 Sector1（台架实测 len=0 → IP=帧 CRC、其余为 0，
     * Recovery 随后以该配置启动失联）。长度或取值不合法一律不写 Flash，回 1（失败）。 */
    if (IAP_Data->len != 4U) {
        uint32_t result = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd02, 1, &result);
        return;
    }
    memcpy(TmpData, IAP_Data->data_crc, sizeof(TmpData));
    if (!cmd02_net_cfg_ok(TmpData[0], TmpData[1], TmpData[3])) {
        uint32_t result = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd02, 1, &result);
        return;
    }

    app_board_net_cfg_t net_info = {0};
    net_info.ip[0]       = (uint8_t)(TmpData[0] >> 24);
    net_info.ip[1]       = (uint8_t)(TmpData[0] >> 16);
    net_info.ip[2]       = (uint8_t)(TmpData[0] >> 8);
    net_info.ip[3]       = (uint8_t)(TmpData[0]);
    net_info.mask[0]     = (uint8_t)(TmpData[1] >> 24);
    net_info.mask[1]     = (uint8_t)(TmpData[1] >> 16);
    net_info.mask[2]     = (uint8_t)(TmpData[1] >> 8);
    net_info.mask[3]     = (uint8_t)(TmpData[1]);
    net_info.gw[0]       = (uint8_t)(TmpData[2] >> 24);
    net_info.gw[1]       = (uint8_t)(TmpData[2] >> 16);
    net_info.gw[2]       = (uint8_t)(TmpData[2] >> 8);
    net_info.gw[3]       = (uint8_t)(TmpData[2]);
    net_info.port        = TmpData[3];

    /* 写入路径（见 app_board_net_cfg_update）：空/损坏扇区完整初始化，升级中间态仅放行
     * net_cfg 更新（update_sta/app_info 保留），net_cfg 同值跳过擦写。所有改 IP 接口
     * （LDI 0AH / IAP 4B02 / Recovery IAP）统一
     * **重启生效**——此处仅持久化到 Sector1，不即时改 netif；上电由 Bootloader /
     * Recovery MX_LWIP_Init / 主固件 ldi_ctx_init 从 Sector1 读取生效。
     *
     * 应答帧附 1 word 结果码（协议文档未定义，参照 4B04「准备升级」应答 0/1 先例）：
     * 0x00000000 成功（含同值跳过）、0x00000001 失败（擦写错误）。
     * 兼容性约束：老上位机按「B402 无载荷」解析会多读一个 word，混合部署需联调
     * 验证（见 doc/07 §10）。 */
    /* 4B02 写 TCP 业务口（包内 port），udp_port 保留现值
     * （get 失败用出厂默认 20103）。 */
    app_board_net_cfg_t cur_cfg;
    uint32_t udp_port = (app_board_net_cfg_get(&cur_cfg) == 0) ? cur_cfg.udp_port : 20103U;
    int32_t ret = app_board_net_cfg_update(net_info.ip, net_info.mask, net_info.gw, net_info.port,
                                           udp_port);
    uint32_t result = ret < 0 ? 1 : 0;
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd02, 1, &result);
}

/** @brief 0x03: Report firmware version, size, CRC32, update status */
static void cmd_ReportFirmwareStatus_03(channel_t *ch, iap_frame_t *IAP_Data)
{
    app_board_sys_info_t config_info;
    app_board_net_cfg_read(&config_info);

    uint32_t ReData[11] = {0};
    ReData[0]           = config_info.app_info.size;
    ReData[1]           = config_info.app_info.crc32;
    /* version 是 ASCII 字符串：按上位机 word 显示约定（大端字节序）逐 word 构造，
     * 与 0x01 的 IP 构造同构；不能 memcpy（否则上位机按 4 字节一组反转显示） */
    const char *ver = config_info.app_info.version;
    for (uint32_t i = 0; i < sizeof(config_info.app_info.version) / sizeof(uint32_t); i++) {
        ReData[2 + i] = (uint32_t)(uint8_t)ver[4 * i] << 24 |
                        (uint32_t)(uint8_t)ver[4 * i + 1] << 16 |
                        (uint32_t)(uint8_t)ver[4 * i + 2] << 8 |
                        (uint32_t)(uint8_t)ver[4 * i + 3];
    }
    ReData[10] = config_info.update_sta;

    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd03, U32_LEN(sizeof(ReData)), ReData);
}

/** @brief 0x04: Prepare for firmware upgrade (main app responsibility) */
static void cmd_PrepareUpgrade_04(channel_t *ch, iap_frame_t *IAP_Data)
{
    /* 主固件不执行擦除；回 1 word 结果 1（不在 Recovery），
     * 让上位机立即显示擦除失败，而不是按空应答等到 20 秒超时。 */
    uint32_t result = 1;
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd04, 1, &result);
}

/** @brief 0x05: Send upgrade package (main app responsibility) */
static void cmd_SendUpgradePackage_05(channel_t *ch, iap_frame_t *IAP_Data)
{
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd05, 0, NULL);
}

/** @brief 0x06: Enter recovery mode (set flag in RTC backup register then reboot) */
static void cmd_EnterRecoveryMode_06(channel_t *ch, iap_frame_t *IAP_Data)
{
    pl_rtc_bkup_write(pl_rtc_get_handle(), 0 /* RTC 备份寄存器 0 */, FLAG_FORCE_UPDATE);
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd06, 0, NULL);
}

/** @brief 0x07: Soft reset */
static void cmd_Restart_07(channel_t *ch, iap_frame_t *IAP_Data)
{
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd07, 0, NULL);
    pl_iwdg_refresh(pl_iwdg_get_handle());
    /* 给 LwIP 发送线程完成 0xB407 的时间，避免立即复位导致上位机收不到应答 */
    osDelay(100);
    pl_system_reset();
}

/* ================================================================
 *  工厂接口命令 0x08~0x11（IAP 超集；仅主固件）
 * ================================================================ */

/** @brief 32B ASCII 字符串打包为 8 word（每 word 4 字符，首字符高字节） */
static void _pack_str32(uint32_t out[8], const char *src)
{
    uint8_t buf[32] = {0};
    if (src != nullptr) {
        size_t n = strlen(src);
        if (n > sizeof(buf))
            n = sizeof(buf);
        memcpy(buf, src, n);
    }
    for (uint8_t i = 0; i < 8; i++) {
        out[i] = ((uint32_t)buf[4 * i] << 24) | ((uint32_t)buf[4 * i + 1] << 16) |
                 ((uint32_t)buf[4 * i + 2] << 8) | (uint32_t)buf[4 * i + 3];
    }
}

/** @brief IP 四字节打包为 word（高字节在前，如 192.168.114.200 -> 0xC0A872C8） */
static uint32_t _pack_ipv4(const uint8_t ip[4])
{
    return ((uint32_t)ip[0] << 24) | ((uint32_t)ip[1] << 16) |
           ((uint32_t)ip[2] << 8) | (uint32_t)ip[3];
}

/** @brief 某协议 mask 绑定的通道位图（bit 号 = CH_ID） */
static uint16_t _channel_mask_for(proto_mask_t proto)
{
    uint16_t ch_mask = 0;
    for (uint8_t ch = 0; ch < (uint8_t)CH_ID_MAX; ch++) {
        if ((g_dispatch.ch_proto_map[ch] & proto) != 0U)
            ch_mask |= (uint16_t)(1U << ch);
    }
    return ch_mask;
}

typedef struct {
    uint8_t id;
    uint16_t ch_mask;
} factory_proto_entry_t;

static void _proto_entry_add(factory_proto_entry_t *e, uint8_t *n, uint8_t id, uint16_t ch_mask)
{
    for (uint8_t i = 0; i < *n; i++) {
        if (e[i].id == id) {
            e[i].ch_mask |= ch_mask;
            return;
        }
    }
    if (*n < FACTORY_PROTO_ID_MAX) {
        e[*n].id      = id;
        e[*n].ch_mask = ch_mask;
        (*n)++;
    }
}

/** @brief 0x08 固件版本查询：PROGRAM_CODE[32] */
static void cmd_FactoryVersion_08(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[9] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd08, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    _pack_str32(&rsp[1], PROGRAM_CODE);
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd08, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x09 运行时间查询：本次上电秒数 */
static void cmd_FactoryUptime_09(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[2] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd09, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    rsp[1] = (uint32_t)(osKernelGetTickCount() / 1000U);
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd09, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x0A 光敏状态查询 */
static void cmd_FactoryLight_0A(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[5] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0a, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    uint8_t auto_sta = 0, min = 0, max = 0, level = 0;
    uint16_t adc     = 0;
    app_light_sensor_get_status(&auto_sta, &min, &max, &level, &adc);
    rsp[1] = auto_sta;
    rsp[2] = ((uint32_t)min << 8) | (uint32_t)max;
    rsp[3] = level;
    rsp[4] = adc;
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0a, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x0B 显示模组与屏体查询 */
static void cmd_FactoryDisplay_0B(channel_t *ch, iap_frame_t *IAP_Data)
{
    dev_display_t *d = dev_display_get();
    uint32_t rsp[12] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0b, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    _pack_str32(&rsp[1], (d != nullptr && d->module_code != nullptr) ? d->module_code : "");
    if (d != nullptr) {
        rsp[9]  = d->screen_rows;
        rsp[10] = d->screen_cols;
        rsp[11] = d->driver_id;
    }
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0b, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x0C 硬件配置查询 */
static void cmd_FactoryHardware_0C(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[6] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0c, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    uint32_t baud = app_uart_baud_get();
    rsp[1]        = dev_key_get_state(DEV_KEY_DIP1) ? 1U : 0U;
    rsp[2]          = dev_key_get_state(DEV_KEY_DIP2) ? 1U : 0U;
    rsp[3]          = baud;
    rsp[4]          = baud;
    rsp[5]          = (uint32_t)app_render_chip_current();
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0c, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x0D 网络配置与生效值查询 */
static void cmd_FactoryNetwork_0D(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[10] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0d, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    app_board_net_cfg_t cfg;
    memset(&cfg, 0, sizeof(cfg));
    int32_t got = app_board_net_cfg_get(&cfg);

    uint8_t eip[4] = {0}, emask[4] = {0}, egw[4] = {0};
    pl_net_get_ip(eip, emask, egw);

    if (got == 0) {
        rsp[1] = _pack_ipv4(cfg.ip);
        rsp[2] = _pack_ipv4(cfg.mask);
        rsp[3] = _pack_ipv4(cfg.gw);
        rsp[4] = cfg.port;
        rsp[5] = cfg.udp_port;
    }
    rsp[6] = _pack_ipv4(eip);
    rsp[7] = _pack_ipv4(emask);
    rsp[8] = _pack_ipv4(egw);

    bool pending = false;
    if (got == 0) {
        pending = memcmp(cfg.ip, eip, sizeof(eip)) != 0 ||
                  memcmp(cfg.mask, emask, sizeof(emask)) != 0 ||
                  memcmp(cfg.gw, egw, sizeof(egw)) != 0 ||
                  cfg.port != app_tcp_server_get_port();
        /* 仅当 CQ UDP 通道实际绑定/启动时才比较 udp_port，避免非 CQ 口径误报 */
        if (app_dispatch_channel_has_proto(CH_ID_UDP_CQ))
            pending = pending || cfg.udp_port != app_udp_cq_get_port();
    }
    rsp[9] = pending ? 1U : 0U;

    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0d, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x0E 协议适配查询：PROGRAM_CODE 映射后的协议列表 */
static void cmd_FactoryProtocols_0E(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[2 + FACTORY_PROTO_ID_MAX] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0e, 2, rsp);
        return;
    }

    factory_proto_entry_t entries[FACTORY_PROTO_ID_MAX];
    uint8_t n = 0;

    proto_mask_t reg = g_dispatch.registered_mask;
    for (uint8_t i = 0; i < PROTO_MAX_COUNT; i++) {
        proto_mask_t bit = (proto_mask_t)((proto_mask_t)1U << i);
        if ((reg & bit) == 0U)
            continue;
        uint8_t id = g_dispatch.proto_id[i];
        if (id == 0U)
            continue;
        _proto_entry_add(entries, &n, id, _channel_mask_for(bit));
    }
    if (app_ldi_etc_bridge_present != 0U)
        _proto_entry_add(entries, &n, 0x03U, 0x0003U); /* RS485 + RS232 */
    if (app_ldi_mtc_bridge_present != 0U)
        _proto_entry_add(entries, &n, 0x04U, 0x0003U); /* RS485 + RS232 */
    if (app_ldi_ol_bridge_present != 0U)
        _proto_entry_add(entries, &n, 0x05U, 0x0003U); /* RS485 + RS232 */

    /* 按协议 ID 升序 */
    for (uint8_t i = 1; i < n; i++) {
        factory_proto_entry_t key = entries[i];
        int16_t j                 = (int16_t)i - 1;
        while (j >= 0 && entries[j].id > key.id) {
            entries[j + 1] = entries[j];
            j--;
        }
        entries[j + 1] = key;
    }

    rsp[1] = n;
    for (uint8_t i = 0; i < n; i++) {
        rsp[2 + i] = ((uint32_t)entries[i].id << 24) | ((uint32_t)entries[i].ch_mask << 8);
    }
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0e, (uint32_t)(2U + n), rsp);
}

/** @brief 0x0F 固件升级扩展状态查询 */
static void cmd_FactoryUpgrade_0F(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[16] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0f, U32_LEN(sizeof(rsp)), rsp);
        return;
    }

    app_board_sys_info_t info;
    memset(&info, 0, sizeof(info));
    app_board_net_cfg_read(&info);

    if (info.magic == APP_BOARD_NET_CFG_MAGIC) {
        rsp[1] = info.app_info.size;
        rsp[2] = info.app_info.crc32;
        _pack_str32(&rsp[3], info.app_info.version);
        rsp[11] = info.update_sta;

        uint32_t last = 0;
        if (info.app_info.size != 0U) {
            if (info.update_sta == APP_BOARD_UPDATING)
                last = 3;
            else if (info.update_sta == APP_BOARD_FAILED)
                last = 2;
            else
                last = 1;
        }
        rsp[15] = last;
    }
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd0f, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x10 光敏范围设置 */
static void cmd_FactoryLightSet_10(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t status = 0;
    if (IAP_Data->len != 2U) {
        status = 1;
    } else {
        uint32_t a = IAP_Data->data_crc[0];
        uint32_t b = IAP_Data->data_crc[1];
        if ((a & ~0xFFU) != 0U || (b & ~0xFFU) != 0U || a < 1U || a > 8U || b < 1U || b > 8U ||
            a > b) {
            status = 1;
        } else {
            int32_t r = app_light_sensor_set_range_persistent((uint8_t)a, (uint8_t)b);
            status    = (r == 0) ? 0U : ((r == -1) ? 1U : 2U);
        }
    }

    uint32_t rsp[3]  = {0};
    uint8_t auto_sta = 0, min = 0, max = 0;
    app_light_sensor_get_status(&auto_sta, &min, &max, nullptr, nullptr);
    rsp[0] = status;
    rsp[1] = min;
    rsp[2] = max;
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd10, U32_LEN(sizeof(rsp)), rsp);
}

/** @brief 0x11 能力/协议版本查询 */
static void cmd_FactoryCapability_11(channel_t *ch, iap_frame_t *IAP_Data)
{
    uint32_t rsp[4] = {0};
    if (IAP_Data->len != 0U) {
        rsp[0] = 1;
        cmd_SendReData(ch, IAP_Data->seq, rtn_cmd11, U32_LEN(sizeof(rsp)), rsp);
        return;
    }
    rsp[1] = FACTORY_PROTO_VERSION;
    rsp[2] = 0x0003FFFFU; /* bit0~bit17：IAP 0x00~0x07 + 工厂 0x08~0x11 */
    rsp[3] = FACTORY_MAX_PAYLOAD;
    cmd_SendReData(ch, IAP_Data->seq, rtn_cmd11, U32_LEN(sizeof(rsp)), rsp);
}
