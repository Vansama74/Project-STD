/**
 * @file    app_light_sensor.h
 * @brief   环境光传感器 RTOS 任务 — 周期性读取 ADC 并自动调节显示亮度
 */

#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "cmsis_os2.h"
#include "dev_light_sensor.h"

extern osThreadId_t g_light_sensor_task_handle;

void app_light_sensor_init(void);
void app_light_sensor_task(void *argument);

/**
 * @brief  设置光敏自动调光的亮度范围（Application 层包装）
 * @param  min  最低亮度等级 (1~8)
 * @param  max  最高亮度等级 (1~8)
 */
void app_light_sensor_set_range(uint8_t min, uint8_t max);

/**
 * @brief  挂起/恢复自动调光任务（单状态，保持原 osThreadSuspend/Resume 语义）
 *
 * 各协议/厂测原直接调用 osThreadSuspend/Resume(g_light_sensor_task_handle)，
 * 工厂接口需要判断“当前是否手动”。统一走本包装维护挂起状态（不做嵌套计数，
 * 任一模块 resume 即恢复自动）；挂起状态为真或生效区间被钉成 min==max 时，
 * app_light_sensor_is_manual() 返回 true。
 */
void app_light_sensor_suspend(void);
void app_light_sensor_resume(void);
bool app_light_sensor_is_manual(void);

/**
 * @brief  查询光敏运行态（工厂接口 0x0A）
 *
 * @param auto_state 0=自动，1=手动（任务被挂起或区间 min==max）
 * @param min/max    当前生效区间（1~8）
 * @param level      当前亮度档（0~8；无显示时为 0）
 * @param adc        最近一次 ADC 均值（0~4000）
 */
void app_light_sensor_get_status(uint8_t *auto_state, uint8_t *min, uint8_t *max,
                                 uint8_t *level, uint16_t *adc);

/**
 * @brief  设置范围并持久化（工厂接口 0x10）
 *
 * 先写 W25 持久化记录，成功后才更新 RAM；保存失败时 RAM 保持原值。
 *
 * @return 0=成功；-1=参数非法；-2=保存失败
 */
int32_t app_light_sensor_set_range_persistent(uint8_t min, uint8_t max);
