/**
 * @file    app_frame_scroll.h
 * @brief   整帧显存像素平移滚动模块（Application 层，尺寸无关；文字走字用 app_scroll）
 * 契约：① 横向 memmove 平移必须整体持 osKernelLock，commit 在解锁后调；纵向用 v_phase
 * 相位映射不搬显存；越界像素从对侧回绕；② 方向枚举 0..3 是协议映射基线，改序同步调用点；
 * ③ 速度等级 1..5，横向/纵向独立映射 px/s（纵向整体慢于横向），量化到整数帧/像素；
 * ④ stop 幂等、不清行不提交，停在哪算哪；⑤ start 内先停全部走字（单向互斥）；
 * ⑥ 无显示驱动构建 start 直接返回 false。⑦ 通行灯为叠加层（右下角 32×32）：
 * 滚动画面照常平移（含第四行文本），prepare 在显示位置合成叠加内容（不随滚动移动），
 * tra1 经 app_frame_scroll_overlay_update 刷新。
 * 纵向相位映射与叠加合成依赖模组 prepare 实现（当前 1-969）。
 */

#pragma once

#include <stdint.h>
#include <stdbool.h>

/* ---- 滚动方向（协议解析器各自映射协议字节 → 本枚举）---- */
typedef enum {
    FRAME_SCROLL_DIR_LEFT  = 0, /* 画面向左平移 */
    FRAME_SCROLL_DIR_RIGHT = 1, /* 画面向右平移 */
    FRAME_SCROLL_DIR_UP    = 2, /* 画面向上平移 */
    FRAME_SCROLL_DIR_DOWN  = 3, /* 画面向下平移 */
} frame_scroll_dir_t;

/* ---- 滚动速度等级（协议解析器推荐入口）----
 * 1=最慢 … 5=最快。横向/纵向的等级映射独立：同一等级编号下横向快于纵向
 * （1/8 扫面板纵向移动梳齿观感更敏感），映射表见 app_frame_scroll.c。 */
typedef enum {
    FRAME_SCROLL_LEVEL_1 = 1,
    FRAME_SCROLL_LEVEL_2,
    FRAME_SCROLL_LEVEL_3,
    FRAME_SCROLL_LEVEL_4,
    FRAME_SCROLL_LEVEL_5,
} frame_scroll_level_t;

#define FRAME_SCROLL_LEVEL_MIN ((frame_scroll_level_t)1)
#define FRAME_SCROLL_LEVEL_MAX ((frame_scroll_level_t)5)

/**
 * @brief  按速度等级启动整帧滚动（协议解析器推荐入口）
 * @param  dir    滚动方向（越界枚举拒绝）
 * @param  level  速度等级 1..5（越界拒绝）
 * @return true=已启动；false=参数非法 / 无显示驱动 / 引擎创建失败
 */
bool app_frame_scroll_start_level(frame_scroll_dir_t dir, frame_scroll_level_t level);

/**
 * @brief  启动整帧滚动：滚「当前显存画面」，方向/速度覆盖式生效（无需先 stop）
 * @param  dir         滚动方向（越界枚举拒绝）
 * @param  speed_px_s  速度 1..500 px/s（越限钳位；0 拒绝；步进按 2ms 节拍量化）
 * @return true=已启动；false=参数非法 / 无显示驱动 / 引擎创建失败
 * @note   调用前先停全部走字槽位（契约⑤）
 */
bool app_frame_scroll_start(frame_scroll_dir_t dir, uint16_t speed_px_s);

/**
 * @brief  停止滚动（幂等）：冻结画面，不清行、不提交
 */
void app_frame_scroll_stop(void);

/** @brief 滚动是否进行中 */
bool app_frame_scroll_is_active(void);

/**
 * @brief  刷新通行灯叠加层内容（滚动中由 tra1 渲染后调用）
 * @param  px      32×32 区域首像素指针（行主序，行间间隔 stride 字节）
 * @param  stride  行间字节间隔（= 屏宽）
 */
void app_frame_scroll_overlay_update(const uint8_t *px, uint16_t stride);
