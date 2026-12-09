/**
 * @file    app_light_sensor.c
 * @brief   环境光传感器 RTOS 任务 — 自注册 initcall，1s 周期自动调光
 */

#include "app_light_sensor.h"
#include "cmsis_os2.h"
#include "initcall.h"
#include "dev_display.h"
#include "pl_task_guard.h"

/* 任务栈动态分配：CCM 已被 1-260 大屏显存占满，详见 doc/06_SRAM内部分数据迁移/04_current_memory_occupancy.md */

static light_sensor_dev_t s_sensor_dev;
osThreadId_t g_light_sensor_task_handle;

void app_light_sensor_task(void *argument)
{
    (void)argument;
    for (;;) {
        dev_light_sensor_auto_adjust(&s_sensor_dev);
        osDelay(1000);
    }
}

void app_light_sensor_set_range(uint8_t min, uint8_t max)
{
    dev_light_sensor_set_range(&s_sensor_dev, min, max);
}

void app_light_sensor_init(void)
{
    dev_light_sensor_init(&s_sensor_dev, dev_display_get());
    dev_light_sensor_set_range(&s_sensor_dev, LIGHT_SENSOR_MIN_LEVEL, LIGHT_SENSOR_MAX_LEVEL);

    const osThreadAttr_t attr = {
        .name       = "light_sensor_task",
        .priority   = osPriorityLow,
        .stack_size = 128U * sizeof(uint32_t),
    };
    g_light_sensor_task_handle =
        pl_task_create_checked(osThreadNew(app_light_sensor_task, NULL, &attr), "light_sensor_task");
}
sw_app_initcall(app_light_sensor_init);
