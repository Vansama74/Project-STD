/**
 * @file    app_ldi_int_cfg.h
 * @brief   LDI 配置持久化：内部 Flash Sector 11 单库槽式追加日志
 *
 * 契约（改错静默致现场故障）：
 * ① Sector 11（0x080E0000~0x080FFFFF，128KB）主应用独占，镜像不得侵入；
 * ② 记录 = magic + version + seq + 配置 + CRC32，总长须 ≤ 槽 256B；
 * ③ 保存 = 追加写第一个全 0xFF 空槽；512 槽写满时擦整扇区后写槽 0 并回读校验。
 *    **擦除 Sector 11 的 1~2s 期间掉电，库内记录全部丢失**：身份字段
 *    （lane/cert/host）由 Sector1 身份镜像救援，网络四项以 Sector1 为真源；
 *    modules 的 index/param/vendor 由 Sector1 空闲区 0x200 的第二副本
 *    （app_board_net_cfg_ldi_modules_*，magic+CRC）救援，主记录落库成功后同步、
 *    同值跳过（稳态 0 次擦写）。Sector1 副本本身被 Bootloader/Recovery 整扇区
 *    重建清空时仍会丢失，需平台重新下发；
 * ④ 本模块只认魔数 0x4C444943；W25 上的旧格式记录（0x0D001B00）只由迁移垫片
 *    （app_ldi_w25_migrate）识别；W25 不参与本模块的保存与扫描。
 * 详见 doc/07_LDI与IAP配置解耦/02_decoupling_solutions.md §18
 */

#pragma once

#include <stddef.h>
#include <stdint.h>

#include "app_ldi_cfg.h"

/* ---- 内部 Sector 11：128KB / 256B = 512 槽，顺序追加 ---- */
#define APP_LDI_INT_CFG_ADDR (0x080E0000U)                       /**< 记录区基址（= FLASH 区尾） */
#define APP_LDI_INT_CFG_SIZE (128U * 1024U)                      /**< 独占扇区容量 */
#define APP_LDI_INT_CFG_SLOT_SIZE (256U)                         /**< 单槽字节数，擦除态全 0xFF */
#define APP_LDI_INT_CFG_SLOT_COUNT (APP_LDI_INT_CFG_SIZE / APP_LDI_INT_CFG_SLOT_SIZE) /**< 512 槽 */

#define APP_LDI_INT_CFG_MAGIC (0x4C444943U) /**< 本模块记录魔数：不与旧格式（0x0D001B00）复用 */
#define APP_LDI_INT_CFG_VERSION (2U)        /**< v2：记录带 seq 递增序号；v1 只读兼容 */

/**
 * 库内记录（v2）：magic + version + seq + 完整 LDI 配置 + CRC32
 *
 * 总长按 sizeof 计（11 模块 × 13B ⇒ 196B，含对齐 padding），必须 ≤ 槽 256B；
 * CRC32 覆盖 [0, offsetof(crc32))（192B，整字）。结构体里同时保留网络四项，
 * 作为 Sector1 的恢复镜像（真源仍是 Sector1）。
 * seq 单调递增（每次保存 = 库内现存最大 seq + 1），装载时取 seq 最大者。
 */
typedef struct {
    uint32_t magic;               /**< APP_LDI_INT_CFG_MAGIC；0xFFFFFFFF = 未写入 */
    uint32_t version;             /**< APP_LDI_INT_CFG_VERSION；不匹配按无效记录跳过 */
    uint32_t seq;                 /**< 递增序号：库内排序，最大者即最新记录 */
    app_flash_ldi_cfg_info_t cfg; /**< 0AH/0BH 下发的完整 LDI 配置 */
    uint32_t crc32;               /**< CRC32 覆盖 magic..cfg（不含自身） */
} app_ldi_int_cfg_record_t;

/**
 * v1 记录（旧布局，无 seq 字段）：仅装载识别用（视为 seq=0），禁止写入。
 * 保留定义是为了台架/早期设备的旧记录不被本固件判废。
 */
typedef struct {
    uint32_t magic;
    uint32_t version;
    app_flash_ldi_cfg_info_t cfg;
    uint32_t crc32;
} app_ldi_int_cfg_record_v1_t;

/* 契约 ②：记录长度 ≤ 槽 256B（v2 现 196B），且记录长度与 crc32 偏移均 4 字节对齐——
 * 越限/错位会静默写坏相邻槽或让 CRC 校验恒失败；不变量清单见
 * doc/07_LDI与IAP配置解耦/02_decoupling_solutions.md §18.1 */

/**
 * @brief 从内部 Sector 11 单库装载 LDI 配置
 * @param out 输出配置，函数恒写满 sizeof(*out) 字节（无有效记录时清零）
 * @return true = 找到有效记录；false = 无有效记录（未配置，调用方按出厂口径处理）
 * @note 扫描全部 512 槽，取 seq 最大且 magic/version/CRC 合法者；v1 记录（无 seq）
 *       按 seq=0 参与比较。半写槽被 CRC 挡下、自动回退上一槽。上电调用一次。
 */
bool app_ldi_int_cfg_load(app_flash_ldi_cfg_info_t *out);

/**
 * @brief 追加保存 LDI 配置（Sector 11 单库）
 * @param in 待保存配置（完整 app_flash_ldi_cfg_info_t，含网络镜像字段）
 * @return 0 成功（已回读校验）；-1 参数非法或已有保存进行中；-2 擦除失败；
 *         -3 编程失败或回读 CRC 不符
 * @note 新记录 seq = 库内现存最大 seq + 1，追加到第一个全 0xFF 空槽，不擦扇区；
 *       512 槽写满则擦整扇区（1~2s 总线停顿）→ 写槽 0 → 回读校验。擦除窗口内
 *       掉电丢失库内全部记录（契约 ③）。固件不自动重试，由 0AH/0BH 上位机重发兜底。
 */
int32_t app_ldi_int_cfg_save(const app_flash_ldi_cfg_info_t *in);
