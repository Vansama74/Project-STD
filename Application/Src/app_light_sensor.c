/**
 * @file    app_light_sensor.c
 * @brief   环境光传感器 RTOS 任务 — 自注册 initcall，1s 周期自动调光
 */

#include "app_light_sensor.h"

#include <stddef.h>
#include <string.h>

#include "cmsis_os2.h"
#include "initcall.h"
#include "dev_display.h"
#include "dev_storage.h"
#include "dev_w25qxx.h"
#include "crc_utils.h"
#include "pl_task_guard.h"
#include "pl_task_static.h"

/* ---- 任务静态存储（栈 + TCB 落 CCMRAM，见 pl_task_static.h）----
 * light_sensor_task：启动期创建一次、永不退出；静态化后不再占 ucHeap
 * （省 632B = 栈 512 + TCB 112 块），CCM 占 612B。 */
PL_TASK_STATIC_STORAGE(light_sensor, 128);

static light_sensor_dev_t s_sensor_dev;
osThreadId_t g_light_sensor_task_handle;

/* ---- 自动调光挂起状态（保持原 osThreadSuspend/Resume 语义：
 * 重复挂起仍保持挂起，任一模块恢复自动即恢复；不做嵌套计数） ---- */
static volatile bool s_suspended;

/* ---- 工厂设置持久化：W25 尾部独立 4KB 扇区 ----
 * 布局：magic + version + min + max + crc32 = 12B；扇区位置 = capacity - 16384。
 * 与 app_render（capacity-8192）、YN_OL（capacity-12288）、旧 LDI 迁移
 * （capacity-4096）各占独立扇区，不冲突。 */
#define LIGHT_CFG_SECTOR_OFFSET (16384U)
#define LIGHT_CFG_MAGIC         (0x4643544CU) /* "FCTL" */
#define LIGHT_CFG_VERSION       (1U)

typedef struct {
    uint32_t magic;
    uint16_t version;
    uint8_t min;
    uint8_t max;
    uint32_t crc32;
} light_cfg_rec_t;

static bool _light_cfg_addr(dev_storage_t **st, uint32_t *addr)
{
    dev_storage_t *d = dev_w25qxx_get();
    if (d == nullptr)
        return false;
    uint32_t cap = dev_storage_capacity(d);
    if (cap <= LIGHT_CFG_SECTOR_OFFSET)
        return false;
    *st   = d;
    *addr = cap - LIGHT_CFG_SECTOR_OFFSET;
    return true;
}

static bool _light_cfg_load(uint8_t *min, uint8_t *max)
{
    dev_storage_t *st  = nullptr;
    uint32_t addr      = 0;
    if (!_light_cfg_addr(&st, &addr))
        return false;

    light_cfg_rec_t r;
    if (dev_storage_read(st, addr, (uint8_t *)&r, sizeof(r)) < 0)
        return false;
    if (r.magic != LIGHT_CFG_MAGIC || r.version != LIGHT_CFG_VERSION ||
        r.min < 1U || r.min > DEV_DISPLAY_BRIGHTNESS_MAX ||
        r.max < 1U || r.max > DEV_DISPLAY_BRIGHTNESS_MAX || r.min > r.max)
        return false;
    if (r.crc32 != crc32_calc((const uint8_t *)&r, offsetof(light_cfg_rec_t, crc32)))
        return false;

    *min = r.min;
    *max = r.max;
    return true;
}

static bool _light_cfg_save(uint8_t min, uint8_t max)
{
    dev_storage_t *st  = nullptr;
    uint32_t addr      = 0;
    if (!_light_cfg_addr(&st, &addr))
        return false;

    light_cfg_rec_t r = {
        .magic   = LIGHT_CFG_MAGIC,
        .version = LIGHT_CFG_VERSION,
        .min     = min,
        .max     = max,
        .crc32   = 0,
    };
    r.crc32 = crc32_calc((const uint8_t *)&r, offsetof(light_cfg_rec_t, crc32));

    if (dev_storage_erase(st, addr, 4096) < 0)
        return false;
    if (dev_storage_write(st, addr, (const uint8_t *)&r, sizeof(r)) < 0)
        return false;

    light_cfg_rec_t v;
    if (dev_storage_read(st, addr, (uint8_t *)&v, sizeof(v)) < 0)
        return false;
    return memcmp(&r, &v, sizeof(r)) == 0;
}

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

void app_light_sensor_suspend(void)
{
    if (g_light_sensor_task_handle == nullptr || s_suspended)
        return;
    s_suspended = true;
    osThreadSuspend(g_light_sensor_task_handle);
}

void app_light_sensor_resume(void)
{
    if (!s_suspended)
        return;
    s_suspended = false;
    if (g_light_sensor_task_handle != nullptr)
        osThreadResume(g_light_sensor_task_handle);
}

bool app_light_sensor_is_manual(void)
{
    /* 手动 = 自动任务被挂起，或生效区间被钉成单档（如青海 0x3C） */
    return s_suspended || s_sensor_dev.min_level == s_sensor_dev.max_level;
}

void app_light_sensor_get_status(uint8_t *auto_state, uint8_t *min, uint8_t *max,
                                 uint8_t *level, uint16_t *adc)
{
    dev_display_t *d = dev_display_get();
    if (auto_state != nullptr)
        *auto_state = app_light_sensor_is_manual() ? 1U : 0U;
    if (min != nullptr)
        *min = s_sensor_dev.min_level;
    if (max != nullptr)
        *max = s_sensor_dev.max_level;
    if (level != nullptr)
        *level = (d != nullptr) ? d->light_level : 0U;
    if (adc != nullptr)
        *adc = s_sensor_dev.last_raw;
}

int32_t app_light_sensor_set_range_persistent(uint8_t min, uint8_t max)
{
    if (min < 1U || min > DEV_DISPLAY_BRIGHTNESS_MAX ||
        max < 1U || max > DEV_DISPLAY_BRIGHTNESS_MAX || min > max)
        return -1;
    if (!_light_cfg_save(min, max))
        return -2;
    dev_light_sensor_set_range(&s_sensor_dev, min, max);
    return 0;
}

void app_light_sensor_init(void)
{
    dev_light_sensor_init(&s_sensor_dev, dev_display_get());

    uint8_t min = LIGHT_SENSOR_MIN_LEVEL;
    uint8_t max = LIGHT_SENSOR_MAX_LEVEL;
    (void)_light_cfg_load(&min, &max); /* 无有效记录时用出厂宏 */
    dev_light_sensor_set_range(&s_sensor_dev, min, max);

    const osThreadAttr_t attr = {
        .name       = "light_sensor_task",
        .priority   = osPriorityLow,
        PL_TASK_STATIC_ATTR(light_sensor, 128),
    };
    g_light_sensor_task_handle =
        pl_task_create_checked(osThreadNew(app_light_sensor_task, NULL, &attr), "light_sensor_task");
}
sw_app_initcall(app_light_sensor_init);
