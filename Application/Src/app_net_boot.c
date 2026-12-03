/**
 * @file    app_net_boot.c
 * @brief   网络配置启动应用（横切职责中立模块，两口径共用）
 *
 * 职责：「把 Sector1 net_cfg 应用到 netif + TCP Server 口」统一收拢于此，
 * 与 LDI / CQ 协议模块解耦：
 *  - ldi_ctx_init（sw_board_init 内）只负责 Sector1/W25 自愈与 LDI 设备配置
 *    装载，不再调用 pl_net_set_ip / app_tcp_server_set_port；
 *  - TCP Server 口两口径统一应用 net_cfg.port：TCP Server/Client 通道由
 *    app_boot.c 无条件启动（无口径裁剪），故端口应用也不得按 PROTO_CHONGQING
 *    裁剪——否则混编构建中 TCP 口恒为编译期默认 9528，与 LDI 12H / IAP 0x01
 *    上报的 Sector1 net_cfg.port 矛盾；
 *  - CQ UDP 业务口由 _udp_cq_read_port 直接读 Sector1 net_cfg.udp_port
 *    （CQ setip 只改 udp_port，TCP 口 port 不受污染）。
 *
 * accept_write（两口径统一）：Sector1 空/损坏/非法（IP 全 0 或 port 不在
 * 1~65535）→ 写本构建默认记录落盘并应用：
 *  - PROTO_CHONGQING：192.168.1.5 / 255.255.255.0 / 192.168.1.1 / port 9528 /
 *    udp_port 20103；
 *  - 其余（dev/LDI）：192.168.114.200 / 255.255.255.0 / 192.168.114.1 / port 9528 /
 *    udp_port 20103。
 *
 * 顺序约束：ldi_module_init（含 ldi_ctx_init 的 W25 镜像自愈与 Sector1 回写）
 * 先于本调用执行；本函数由 app_boot.c init_task 在
 * app_board_net_cfg_fw_version_update 之后调用——fw_version_update 对空/损坏
 * 扇区初始化时 net_cfg 置 0，本函数随后判无效写默认（accept_write）。
 */
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "app_board_net_cfg.h"
#include "app_tcp_server.h"
#include "cmsis_os.h"
#include "pl_net.h"

/**
 * @brief 投递 netif 配置并校验生效
 *
 * pl_net_set_ip 通过 tcpip_callback 异步实施；上电阶段 tcpip 线程刚起来，
 * 投递失败/延迟都会让 netif 停在 netif_add 默认值，而 12H 已经按 Sector1
 * 上报——这是“配置记录 ≠ 生效值”的另一条来源。这里最多等 200ms，未生效再投一次。
 */
static void apply_and_verify(const uint8_t ip[4], const uint8_t mask[4], const uint8_t gw[4])
{
    for (int attempt = 0; attempt < 2; attempt++) {
        pl_net_set_ip(ip, mask, gw);
        for (int i = 0; i < 20; i++) {
            if (pl_net_ip_matches(ip, mask, gw))
                return;
            osDelay(5);
        }
    }
}

void app_net_boot_apply(void)
{
    app_board_net_cfg_t cfg;
    bool valid = (app_board_net_cfg_get(&cfg) == 0) &&
                 (cfg.ip[0] | cfg.ip[1] | cfg.ip[2] | cfg.ip[3]) != 0 &&
                 cfg.port > 0 && cfg.port <= 65535;

    if (!valid) {
        /* Sector1 记录在启动时被判非法 → accept_write 会用本构建默认**整体覆盖**
         * net_cfg（含 port）——这是「0x40 改的端口看似没生效」的成因之一：例如上位机
         * 0x40 帧把 IP 字段写成 0.0.0.0（magic/CRC 有效但 IP 全 0），本分支会把 IP 与
         * port 一起改回默认；IP 全 0 / port=0 即触发（doc/14 §13.5）。 */
        /* accept_write：Sector1 空/损坏/非法 → 写本构建默认记录落盘并应用。
         * port（TCP 业务口）两口径默认均 9528；udp_port（CQ UDP 业务口）默认 20103
         * ——两字段完整落盘保持记录自洽。 */
#ifdef PROTO_CHONGQING
        static const uint8_t d_ip[4]   = {192, 168, 1, 5};
        static const uint8_t d_mask[4] = {255, 255, 255, 0};
        static const uint8_t d_gw[4]   = {192, 168, 1, 1};
#else
        static const uint8_t d_ip[4]   = {192, 168, 114, 200};
        static const uint8_t d_mask[4] = {255, 255, 255, 0};
        static const uint8_t d_gw[4]   = {192, 168, 114, 1};
#endif
        const uint32_t d_port     = 9528;  /* TCP 业务口默认（两口径统一） */
        const uint32_t d_udp_port = 20103; /* CQ UDP 业务口默认 */
        (void)app_board_net_cfg_update(d_ip, d_mask, d_gw, d_port, d_udp_port);
        apply_and_verify(d_ip, d_mask, d_gw);
        app_tcp_server_set_port((uint16_t)d_port);
        return;
    }

    /* Sector1 有效：应用 netif + TCP Server 口（TCP 口恒与 LDI 12H / IAP 0x01
     * 上报的 net_cfg.port 一致；CQ UDP 业务口由 _udp_cq_read_port 读 cfg.udp_port，
     * 与本处无涉） */
    apply_and_verify(cfg.ip, cfg.mask, cfg.gw);
    app_tcp_server_set_port((uint16_t)cfg.port);
}